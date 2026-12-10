/*
 * libOMX_Core.z.so for HarmonyOS on the Galaxy S8+ (dream2lte, Exynos 8895, mainline Linux): hardware video decoding
 * on the MFC (s5p-mfc, stateful V4L2 M2M decoder at /dev/video0).
 *
 * codec_host (Huawei codec HDI 3.0, OMX IL passthrough) dlopens /vendor/lib64/libOMX_Core.z.so and uses
 * OMX_Init/Deinit/ComponentNameEnum/GetHandle/FreeHandle/GetRolesOfComponent. Huawei's core drives the Kirin VPU;
 * this one keeps its component names (the capability list in codec_host still names them) and decodes on the MFC:
 *   OMX.hisi.video.decoder.avc   video_decoder.avc
 *   OMX.hisi.video.decoder.hevc  video_decoder.hevc
 * The client is HCodec in av_codec_service: OpenHarmony's OMX extensions from codec_omx_ext.h (buffer types, buffer
 * handle usage, CodecVideoPortFormat with display pixel formats).
 *
 * Buffers:
 *  - input (CODEC_BUFFER_TYPE_AVSHARE_MEM_FD): OMX_AllocateBuffer; codec_host copies each access unit into pBuffer,
 *    this component copies it into an MFC OUTPUT buffer (MMAP);
 *  - output: CODEC_BUFFER_TYPE_HANDLE (surface mode, pBuffer is the BufferHandle*, replaced on each FillThisBuffer)
 *    or AVSHARE_MEM_FD (buffer mode, OMX_AllocateBuffer). Decoded NV12M frames (MMAP CAPTURE buffers) are copied in
 *    as plain NV12 (luma, then interleaved chroma at stride * height).
 *
 * MFC flow (mainline s5p-mfc): the SPS/PPS are queued alone, STREAMON(OUTPUT), then G_FMT(CAPTURE) succeeds once the
 * header is parsed (no initial SOURCE_CHANGE); one access unit per OUTPUT buffer; V4L2_DEC_CMD_STOP for EOS
 * (CAPTURE buffer with V4L2_BUF_FLAG_LAST). Flush and Executing->Idle close the instance; the next input reopens it
 * and the cached SPS/PPS are queued first.
 *
 * One worker thread per component runs commands and the decode loop; callbacks are made without the lock held.
 * OMX IL 1.1.2 headers (Khronos, MIT), codec_omx_ext.h (OpenHarmony, Apache-2.0). License: Apache-2.0.
 */
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>

#include <OMX_Component.h>
#include <OMX_Core.h>
#include <OMX_Video.h>
#include "codec_omx_ext.h"
#include "buffer_handle.h"

extern "C" int HiLogPrint(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...);

#define LOGI(fmt, ...) HiLogPrint(3, 4, 0xD002B70, "MfcOmx", "%{public}s: " fmt, __func__, ##__VA_ARGS__)
#define LOGW(fmt, ...) HiLogPrint(3, 5, 0xD002B70, "MfcOmx", "%{public}s: " fmt, __func__, ##__VA_ARGS__)
#define LOGE(fmt, ...) HiLogPrint(3, 6, 0xD002B70, "MfcOmx", "%{public}s: " fmt, __func__, ##__VA_ARGS__)

namespace {

constexpr const char *MFC_DEV = "/dev/video0";
constexpr OMX_U32 IN_PORT = 0;
constexpr OMX_U32 OUT_PORT = 1;
constexpr OMX_U32 IN_BUF_COUNT = 6;
constexpr OMX_U32 IN_BUF_SIZE = 2 * 1024 * 1024;
constexpr OMX_U32 OUT_BUF_COUNT = 6;
constexpr OMX_U32 OUT_BUF_MIN = 4;
constexpr unsigned V4L2_OUT_COUNT = 6;
constexpr unsigned V4L2_CAP_EXTRA = 2; /* CMA: every 1080p NV12M buffer is 3 MB */
constexpr unsigned V4L2_CAP_MAX = 32;
constexpr int32_t PIXEL_FMT_NV12 = 24; /* GRAPHIC_PIXEL_FMT_YCBCR_420_SP */
constexpr uint64_t OUT_USAGE = 0x1 | 0x2 | 0x8; /* HBM_USE_CPU_READ | HBM_USE_CPU_WRITE | HBM_USE_MEM_DMA */

struct CompInfo {
    const char *name;
    const char *role;
    OMX_VIDEO_CODINGTYPE coding;
    uint32_t v4l2Fmt;
    bool hevc;
};
const CompInfo COMPONENTS[] = {
    { "OMX.hisi.video.decoder.avc", "video_decoder.avc", OMX_VIDEO_CodingAVC, V4L2_PIX_FMT_H264, false },
    { "OMX.hisi.video.decoder.hevc", "video_decoder.hevc", static_cast<OMX_VIDEO_CODINGTYPE>(CODEC_OMX_VIDEO_CodingHEVC),
      V4L2_PIX_FMT_HEVC, true },
};

template <typename T> void InitStruct(T &s)
{
    memset(&s, 0, sizeof(s));
    s.nSize = sizeof(s);
    s.nVersion.s.nVersionMajor = 1;
    s.nVersion.s.nVersionMinor = 1;
    s.nVersion.s.nRevision = 2;
}

/* ---- Annex-B helpers ---- */
size_t NextNal(const uint8_t *d, size_t n, size_t pos)
{
    for (size_t i = pos + 3; i + 3 <= n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (i + 3 < n && d[i + 2] == 0 && d[i + 3] == 1))) {
            return i;
        }
    }
    return n;
}

bool NalIsVcl(const uint8_t *d, size_t n, size_t pos, bool hevc)
{
    size_t i = pos;
    while (i < n && d[i] == 0) {
        i++;
    }
    i++; /* the 01 of the start code */
    if (i >= n) {
        return false;
    }
    if (hevc) {
        return ((d[i] >> 1) & 0x3f) < 32;
    }
    unsigned t = d[i] & 0x1f;
    return t >= 1 && t <= 5;
}

/* length of the leading non-VCL NAL units (SPS/PPS/VPS/SEI/AUD) */
size_t HeaderLen(const uint8_t *d, size_t n, bool hevc)
{
    size_t pos = 0;
    if (n < 4 || !(d[0] == 0 && d[1] == 0 && (d[2] == 1 || (d[2] == 0 && d[3] == 1)))) {
        return 0; /* not Annex-B */
    }
    while (pos < n) {
        if (NalIsVcl(d, n, pos, hevc)) {
            return pos;
        }
        pos = NextNal(d, n, pos);
    }
    return n;
}

/* ---- the MFC instance ---- */
struct Plane {
    uint8_t *p = nullptr;
    size_t len = 0;
};

struct Frame {
    unsigned index;
    int64_t pts;
    bool last;
    bool empty;
};

class Mfc {
public:
    ~Mfc()
    {
        Close();
    }
    bool IsOpen() const
    {
        return fd_ >= 0;
    }
    bool Streaming() const
    {
        return capOn_;
    }
    int Fd() const
    {
        return fd_;
    }

    bool Open(const CompInfo &ci, uint32_t inSize)
    {
        fd_ = open(MFC_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) {
            LOGE("open %{public}s failed: %{public}d", MFC_DEV, errno);
            return false;
        }
        v4l2_format f = {};
        f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        f.fmt.pix_mp.pixelformat = ci.v4l2Fmt;
        f.fmt.pix_mp.num_planes = 1;
        f.fmt.pix_mp.plane_fmt[0].sizeimage = std::max(inSize, IN_BUF_SIZE);
        if (Ioctl(VIDIOC_S_FMT, &f) != 0) {
            LOGE("S_FMT OUTPUT failed: %{public}d", errno);
            Close();
            return false;
        }
        v4l2_format cf = {};
        cf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        cf.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
        (void)Ioctl(VIDIOC_S_FMT, &cf);
        v4l2_requestbuffers rb = {};
        rb.count = V4L2_OUT_COUNT;
        rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        rb.memory = V4L2_MEMORY_MMAP;
        if (Ioctl(VIDIOC_REQBUFS, &rb) != 0 || rb.count == 0) {
            LOGE("REQBUFS OUTPUT failed: %{public}d", errno);
            Close();
            return false;
        }
        out_.resize(rb.count);
        outFree_.clear();
        for (unsigned i = 0; i < rb.count; i++) {
            v4l2_plane pl = {};
            v4l2_buffer b = {};
            b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            b.m.planes = &pl;
            b.length = 1;
            if (Ioctl(VIDIOC_QUERYBUF, &b) != 0) {
                LOGE("QUERYBUF OUTPUT failed: %{public}d", errno);
                Close();
                return false;
            }
            void *m = mmap(nullptr, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, pl.m.mem_offset);
            if (m == MAP_FAILED) {
                LOGE("mmap OUTPUT failed: %{public}d", errno);
                Close();
                return false;
            }
            out_[i].p = static_cast<uint8_t *>(m);
            out_[i].len = pl.length;
            outFree_.push_back(i);
        }
        v4l2_event_subscription sub = {};
        sub.type = V4L2_EVENT_SOURCE_CHANGE;
        (void)Ioctl(VIDIOC_SUBSCRIBE_EVENT, &sub);
        sub.type = V4L2_EVENT_EOS;
        (void)Ioctl(VIDIOC_SUBSCRIBE_EVENT, &sub);
        hevc_ = ci.hevc;
        LOGI("MFC open for %{public}s, %{public}u input buffers of %{public}zu bytes", ci.name, rb.count, out_[0].len);
        return true;
    }

    void Close()
    {
        if (fd_ < 0) {
            return;
        }
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        (void)Ioctl(VIDIOC_STREAMOFF, &t);
        t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        (void)Ioctl(VIDIOC_STREAMOFF, &t);
        UnmapCapture();
        for (auto &p : out_) {
            if (p.p != nullptr) {
                munmap(p.p, p.len);
            }
        }
        out_.clear();
        outFree_.clear();
        close(fd_);
        fd_ = -1;
        outOn_ = false;
        capOn_ = false;
        stopSent_ = false;
    }

    bool HasFreeInput() const
    {
        return !outFree_.empty();
    }

    /* queue one buffer of compressed data (one access unit, or the header alone) */
    bool QueueInput(const uint8_t *d, size_t len, int64_t pts)
    {
        if (outFree_.empty()) {
            return false;
        }
        unsigned idx = outFree_.front();
        if (len > out_[idx].len) {
            LOGE("access unit of %{public}zu bytes > MFC buffer %{public}zu, truncated", len, out_[idx].len);
            len = out_[idx].len;
        }
        memcpy(out_[idx].p, d, len);
        v4l2_plane pl = {};
        v4l2_buffer b = {};
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = idx;
        b.m.planes = &pl;
        b.length = 1;
        pl.bytesused = static_cast<uint32_t>(len);
        int64_t p = pts < 0 ? 0 : pts;
        b.timestamp.tv_sec = static_cast<time_t>(p / 1000000);
        b.timestamp.tv_usec = static_cast<suseconds_t>(p % 1000000);
        if (Ioctl(VIDIOC_QBUF, &b) != 0) {
            LOGE("QBUF OUTPUT failed: %{public}d", errno);
            return false;
        }
        outFree_.pop_front();
        if (!outOn_) {
            int t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            if (Ioctl(VIDIOC_STREAMON, &t) != 0) {
                LOGE("STREAMON OUTPUT failed: %{public}d", errno);
                return false;
            }
            outOn_ = true;
        }
        return true;
    }

    /* after the header went in: wait until the MFC parsed it, then set up CAPTURE. false on timeout/error */
    bool StartCapture()
    {
        for (int i = 0; i < 200; i++) {
            v4l2_format g = {};
            g.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            if (Ioctl(VIDIOC_G_FMT, &g) == 0 && g.fmt.pix_mp.width != 0) {
                return SetupCapture(g);
            }
            usleep(5000);
        }
        LOGE("MFC did not parse the stream header within 1 s");
        return false;
    }

    void Stop()
    {
        if (stopSent_ || !outOn_) {
            return;
        }
        v4l2_decoder_cmd dc = {};
        dc.cmd = V4L2_DEC_CMD_STOP;
        if (Ioctl(VIDIOC_DECODER_CMD, &dc) != 0) {
            LOGW("DECODER_CMD STOP failed: %{public}d", errno);
        }
        stopSent_ = true;
    }

    /* reclaim used input buffers */
    void DequeueInputs()
    {
        for (;;) {
            v4l2_plane pl = {};
            v4l2_buffer b = {};
            b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
            b.memory = V4L2_MEMORY_MMAP;
            b.m.planes = &pl;
            b.length = 1;
            if (Ioctl(VIDIOC_DQBUF, &b) != 0) {
                return;
            }
            outFree_.push_back(b.index);
        }
    }

    /* a decoded frame (or the empty LAST buffer); false if none */
    bool DequeueFrame(Frame &fr)
    {
        if (!capOn_) {
            return false;
        }
        v4l2_plane pl[2] = {};
        v4l2_buffer b = {};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.m.planes = pl;
        b.length = 2;
        if (Ioctl(VIDIOC_DQBUF, &b) != 0) {
            return false;
        }
        fr.index = b.index;
        fr.pts = static_cast<int64_t>(b.timestamp.tv_sec) * 1000000 + b.timestamp.tv_usec;
        fr.last = (b.flags & V4L2_BUF_FLAG_LAST) != 0;
        fr.empty = pl[0].bytesused == 0;
        return true;
    }

    void RequeueFrame(unsigned index)
    {
        v4l2_plane pl[2] = {};
        v4l2_buffer b = {};
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = index;
        b.m.planes = pl;
        b.length = 2;
        if (Ioctl(VIDIOC_QBUF, &b) != 0) {
            LOGE("QBUF CAPTURE %{public}u failed: %{public}d", index, errno);
        }
    }

    /* true if a resolution change event came */
    bool CheckEvents()
    {
        bool changed = false;
        v4l2_event ev = {};
        while (Ioctl(VIDIOC_DQEVENT, &ev) == 0) {
            if (ev.type == V4L2_EVENT_SOURCE_CHANGE) {
                changed = true;
            }
        }
        return changed;
    }

    /* resolution change: drop the old CAPTURE buffers and set up new ones */
    bool RestartCapture()
    {
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        (void)Ioctl(VIDIOC_STREAMOFF, &t);
        UnmapCapture();
        capOn_ = false;
        return StartCapture();
    }

    const Plane &CapPlane(unsigned index, int plane) const
    {
        return cap_[index][plane];
    }

    uint32_t codedW = 0, codedH = 0, bpl0 = 0, bpl1 = 0;
    uint32_t visLeft = 0, visTop = 0, visW = 0, visH = 0;

private:
    int Ioctl(unsigned long req, void *arg)
    {
        int r;
        do {
            r = ioctl(fd_, req, arg);
        } while (r < 0 && errno == EINTR);
        return r;
    }

    /* The MFC fills its crop registers when it displays a frame: right after the header G_SELECTION gives the
     * aligned size (1280 for a 1256 wide H.264 stream). Ask again once a frame is out; true if the visible
     * rectangle changed. */
public:
    bool RefreshCrop()
    {
        v4l2_selection sel = {};
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_COMPOSE;
        if (Ioctl(VIDIOC_G_SELECTION, &sel) != 0 || sel.r.width == 0 || sel.r.height == 0 || sel.r.left < 0 ||
            sel.r.top < 0 || static_cast<uint32_t>(sel.r.left) + sel.r.width > codedW ||
            static_cast<uint32_t>(sel.r.top) + sel.r.height > codedH) {
            return false;
        }
        if (static_cast<uint32_t>(sel.r.left) == visLeft && static_cast<uint32_t>(sel.r.top) == visTop &&
            sel.r.width == visW && sel.r.height == visH) {
            return false;
        }
        visLeft = static_cast<uint32_t>(sel.r.left);
        visTop = static_cast<uint32_t>(sel.r.top);
        visW = sel.r.width;
        visH = sel.r.height;
        return true;
    }

private:
    bool SetupCapture(const v4l2_format &g)
    {
        codedW = g.fmt.pix_mp.width;
        codedH = g.fmt.pix_mp.height;
        bpl0 = g.fmt.pix_mp.plane_fmt[0].bytesperline ? g.fmt.pix_mp.plane_fmt[0].bytesperline : codedW;
        bpl1 = g.fmt.pix_mp.plane_fmt[1].bytesperline ? g.fmt.pix_mp.plane_fmt[1].bytesperline : codedW;
        visLeft = 0;
        visTop = 0;
        visW = codedW;
        visH = codedH;
        v4l2_selection sel = {};
        sel.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        sel.target = V4L2_SEL_TGT_COMPOSE;
        if (Ioctl(VIDIOC_G_SELECTION, &sel) == 0 && sel.r.width > 0 && sel.r.height > 0) {
            visLeft = static_cast<uint32_t>(sel.r.left);
            visTop = static_cast<uint32_t>(sel.r.top);
            visW = sel.r.width;
            visH = sel.r.height;
        }
        v4l2_control c = {};
        c.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
        int minBufs = Ioctl(VIDIOC_G_CTRL, &c) == 0 ? c.value : 4;
        v4l2_requestbuffers rb = {};
        rb.count = std::min<unsigned>(static_cast<unsigned>(minBufs) + V4L2_CAP_EXTRA, V4L2_CAP_MAX);
        rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        rb.memory = V4L2_MEMORY_MMAP;
        if (Ioctl(VIDIOC_REQBUFS, &rb) != 0 || rb.count == 0) {
            LOGE("REQBUFS CAPTURE failed: %{public}d", errno);
            return false;
        }
        cap_.assign(rb.count, {});
        for (unsigned i = 0; i < rb.count; i++) {
            v4l2_plane pl[2] = {};
            v4l2_buffer b = {};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            b.m.planes = pl;
            b.length = 2;
            if (Ioctl(VIDIOC_QUERYBUF, &b) != 0) {
                LOGE("QUERYBUF CAPTURE failed: %{public}d", errno);
                return false;
            }
            for (int p = 0; p < 2; p++) {
                void *m = mmap(nullptr, pl[p].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, pl[p].m.mem_offset);
                if (m == MAP_FAILED) {
                    LOGE("mmap CAPTURE failed: %{public}d", errno);
                    return false;
                }
                cap_[i][p].p = static_cast<uint8_t *>(m);
                cap_[i][p].len = pl[p].length;
            }
            if (Ioctl(VIDIOC_QBUF, &b) != 0) {
                LOGE("QBUF CAPTURE failed: %{public}d", errno);
                return false;
            }
        }
        int t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        if (Ioctl(VIDIOC_STREAMON, &t) != 0) {
            LOGE("STREAMON CAPTURE failed: %{public}d", errno);
            return false;
        }
        capOn_ = true;
        LOGI("stream %{public}ux%{public}u (coded %{public}ux%{public}u, visible %{public}u,%{public}u "
             "%{public}ux%{public}u), %{public}u capture buffers", visW, visH, codedW, codedH, visLeft, visTop,
             visW, visH, rb.count);
        return true;
    }

    void UnmapCapture()
    {
        for (auto &b : cap_) {
            for (auto &p : b) {
                if (p.p != nullptr) {
                    munmap(p.p, p.len);
                }
            }
        }
        cap_.clear();
        if (fd_ >= 0) {
            v4l2_requestbuffers rb = {};
            rb.count = 0;
            rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
            rb.memory = V4L2_MEMORY_MMAP;
            (void)Ioctl(VIDIOC_REQBUFS, &rb);
        }
    }

    int fd_ = -1;
    bool hevc_ = false;
    bool outOn_ = false;
    bool capOn_ = false;
    bool stopSent_ = false;
    std::vector<Plane> out_;
    std::deque<unsigned> outFree_;
    std::vector<std::array<Plane, 2>> cap_;
};

/* ---- the OMX component ---- */
struct Port {
    OMX_PARAM_PORTDEFINITIONTYPE def;
    std::vector<OMX_BUFFERHEADERTYPE *> buffers;
    uint32_t bufferType = CODEC_BUFFER_TYPE_AVSHARE_MEM_FD;
    bool transitioningToEnable = false;
    bool transitioningToDisable = false;
};

struct Command {
    OMX_COMMANDTYPE cmd;
    OMX_U32 param;
};

class Component {
public:
    explicit Component(const CompInfo &ci) : info_(ci)
    {
        InitStruct(comp_);
        comp_.pComponentPrivate = this;
        comp_.GetComponentVersion = &Component::SGetComponentVersion;
        comp_.SendCommand = &Component::SSendCommand;
        comp_.GetParameter = &Component::SGetParameter;
        comp_.SetParameter = &Component::SSetParameter;
        comp_.GetConfig = &Component::SGetConfig;
        comp_.SetConfig = &Component::SSetConfig;
        comp_.GetExtensionIndex = &Component::SGetExtensionIndex;
        comp_.GetState = &Component::SGetState;
        comp_.ComponentTunnelRequest = &Component::SComponentTunnelRequest;
        comp_.UseBuffer = &Component::SUseBuffer;
        comp_.AllocateBuffer = &Component::SAllocateBuffer;
        comp_.FreeBuffer = &Component::SFreeBuffer;
        comp_.EmptyThisBuffer = &Component::SEmptyThisBuffer;
        comp_.FillThisBuffer = &Component::SFillThisBuffer;
        comp_.SetCallbacks = &Component::SSetCallbacks;
        comp_.ComponentDeInit = &Component::SComponentDeInit;
        comp_.UseEGLImage = &Component::SUseEGLImage;
        comp_.ComponentRoleEnum = &Component::SComponentRoleEnum;

        auto &in = ports_[IN_PORT].def;
        InitStruct(in);
        in.nPortIndex = IN_PORT;
        in.eDir = OMX_DirInput;
        in.nBufferCountActual = IN_BUF_COUNT;
        in.nBufferCountMin = 2;
        in.nBufferSize = IN_BUF_SIZE;
        in.bEnabled = OMX_TRUE;
        in.eDomain = OMX_PortDomainVideo;
        in.nBufferAlignment = 1;
        in.format.video.nFrameWidth = 1920;
        in.format.video.nFrameHeight = 1080;
        in.format.video.nStride = 1920;
        in.format.video.nSliceHeight = 1080;
        in.format.video.xFramerate = 30 << 16;
        in.format.video.eCompressionFormat = ci.coding;
        in.format.video.eColorFormat = OMX_COLOR_FormatUnused;
        static char mimeAvc[] = "video/avc";
        static char mimeHevc[] = "video/hevc";
        in.format.video.cMIMEType = ci.hevc ? mimeHevc : mimeAvc;

        auto &out = ports_[OUT_PORT].def;
        InitStruct(out);
        out.nPortIndex = OUT_PORT;
        out.eDir = OMX_DirOutput;
        out.nBufferCountActual = OUT_BUF_COUNT;
        out.nBufferCountMin = OUT_BUF_MIN;
        out.bEnabled = OMX_TRUE;
        out.eDomain = OMX_PortDomainVideo;
        out.nBufferAlignment = 1;
        out.format.video.xFramerate = 30 << 16;
        out.format.video.eCompressionFormat = OMX_VIDEO_CodingUnused;
        out.format.video.eColorFormat = OMX_COLOR_FormatYUV420SemiPlanar;
        static char mimeRaw[] = "video/raw";
        out.format.video.cMIMEType = mimeRaw;
        SetOutputSize(1920, 1080, 1920, 1080);

        evFd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        worker_ = std::thread([this] { Run(); });
        LOGI("%{public}s created", info_.name);
    }

    ~Component()
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            quit_ = true;
        }
        Wake();
        if (worker_.joinable()) {
            worker_.join();
        }
        mfc_.Close();
        for (auto &p : ports_) {
            for (auto *h : p.buffers) {
                DeleteHeader(h);
            }
        }
        close(evFd_);
        LOGI("%{public}s destroyed", info_.name);
    }

    OMX_COMPONENTTYPE *Handle()
    {
        return &comp_;
    }

private:
    /* ---- static trampolines ---- */
    static Component *Self(OMX_HANDLETYPE h)
    {
        return h ? static_cast<Component *>(static_cast<OMX_COMPONENTTYPE *>(h)->pComponentPrivate) : nullptr;
    }
    static OMX_ERRORTYPE SGetComponentVersion(OMX_HANDLETYPE h, OMX_STRING name, OMX_VERSIONTYPE *cv,
        OMX_VERSIONTYPE *sv, OMX_UUIDTYPE *uuid)
    {
        Component *c = Self(h);
        if (c == nullptr || name == nullptr || cv == nullptr || sv == nullptr) {
            return OMX_ErrorBadParameter;
        }
        strncpy(name, c->info_.name, OMX_MAX_STRINGNAME_SIZE - 1);
        name[OMX_MAX_STRINGNAME_SIZE - 1] = 0;
        cv->nVersion = 0;
        cv->s.nVersionMajor = 1;
        cv->s.nVersionMinor = 1;
        cv->s.nRevision = 2;
        *sv = *cv;
        if (uuid != nullptr) {
            memset(uuid, 0, sizeof(*uuid));
        }
        return OMX_ErrorNone;
    }
    static OMX_ERRORTYPE SSendCommand(OMX_HANDLETYPE h, OMX_COMMANDTYPE cmd, OMX_U32 p, OMX_PTR data)
    {
        (void)data;
        return Self(h)->SendCommand(cmd, p);
    }
    static OMX_ERRORTYPE SGetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
    {
        return Self(h)->GetParameter(static_cast<uint32_t>(i), p);
    }
    static OMX_ERRORTYPE SSetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
    {
        return Self(h)->SetParameter(static_cast<uint32_t>(i), p);
    }
    static OMX_ERRORTYPE SGetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
    {
        return Self(h)->GetConfig(static_cast<uint32_t>(i), p);
    }
    static OMX_ERRORTYPE SSetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE i, OMX_PTR p)
    {
        (void)h;
        (void)p;
        LOGI("SetConfig index 0x%{public}x accepted", static_cast<unsigned>(i));
        return OMX_ErrorNone;
    }
    static OMX_ERRORTYPE SGetExtensionIndex(OMX_HANDLETYPE h, OMX_STRING name, OMX_INDEXTYPE *idx)
    {
        (void)h;
        (void)idx;
        LOGW("GetExtensionIndex %{public}s: unsupported", name ? name : "(null)");
        return OMX_ErrorUnsupportedIndex;
    }
    static OMX_ERRORTYPE SGetState(OMX_HANDLETYPE h, OMX_STATETYPE *s)
    {
        Component *c = Self(h);
        if (c == nullptr || s == nullptr) {
            return OMX_ErrorBadParameter;
        }
        std::lock_guard<std::mutex> lk(c->mu_);
        *s = c->state_;
        return OMX_ErrorNone;
    }
    static OMX_ERRORTYPE SComponentTunnelRequest(OMX_HANDLETYPE, OMX_U32, OMX_HANDLETYPE, OMX_U32,
        OMX_TUNNELSETUPTYPE *)
    {
        return OMX_ErrorNotImplemented;
    }
    static OMX_ERRORTYPE SUseBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **pp, OMX_U32 port, OMX_PTR app,
        OMX_U32 size, OMX_U8 *buf)
    {
        return Self(h)->AddBuffer(pp, port, app, size, buf, false);
    }
    static OMX_ERRORTYPE SAllocateBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE **pp, OMX_U32 port, OMX_PTR app,
        OMX_U32 size)
    {
        return Self(h)->AddBuffer(pp, port, app, size, nullptr, true);
    }
    static OMX_ERRORTYPE SFreeBuffer(OMX_HANDLETYPE h, OMX_U32 port, OMX_BUFFERHEADERTYPE *b)
    {
        return Self(h)->FreeBuffer(port, b);
    }
    static OMX_ERRORTYPE SEmptyThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
    {
        return Self(h)->QueueBuffer(IN_PORT, b);
    }
    static OMX_ERRORTYPE SFillThisBuffer(OMX_HANDLETYPE h, OMX_BUFFERHEADERTYPE *b)
    {
        return Self(h)->QueueBuffer(OUT_PORT, b);
    }
    static OMX_ERRORTYPE SSetCallbacks(OMX_HANDLETYPE h, OMX_CALLBACKTYPE *cb, OMX_PTR app)
    {
        Component *c = Self(h);
        if (c == nullptr || cb == nullptr) {
            return OMX_ErrorBadParameter;
        }
        std::lock_guard<std::mutex> lk(c->mu_);
        c->cb_ = *cb;
        c->appData_ = app;
        return OMX_ErrorNone;
    }
    static OMX_ERRORTYPE SComponentDeInit(OMX_HANDLETYPE h)
    {
        (void)h;
        return OMX_ErrorNone; /* OMX_FreeHandle deletes the component */
    }
    static OMX_ERRORTYPE SUseEGLImage(OMX_HANDLETYPE, OMX_BUFFERHEADERTYPE **, OMX_U32, OMX_PTR, void *)
    {
        return OMX_ErrorNotImplemented;
    }
    static OMX_ERRORTYPE SComponentRoleEnum(OMX_HANDLETYPE h, OMX_U8 *role, OMX_U32 index)
    {
        Component *c = Self(h);
        if (c == nullptr || role == nullptr) {
            return OMX_ErrorBadParameter;
        }
        if (index > 0) {
            return OMX_ErrorNoMore;
        }
        strncpy(reinterpret_cast<char *>(role), c->info_.role, OMX_MAX_STRINGNAME_SIZE - 1);
        return OMX_ErrorNone;
    }

    /* ---- parameters ---- */
    void SetOutputSize(uint32_t w, uint32_t h, uint32_t stride, uint32_t slice)
    {
        auto &v = ports_[OUT_PORT].def.format.video;
        v.nFrameWidth = w;
        v.nFrameHeight = h;
        v.nStride = static_cast<OMX_S32>(std::max(stride, w));
        v.nSliceHeight = std::max(slice, h);
        ports_[OUT_PORT].def.nBufferSize = static_cast<OMX_U32>(v.nStride) * v.nSliceHeight * 3 / 2;
    }

    bool ValidPort(OMX_U32 p) const
    {
        return p == IN_PORT || p == OUT_PORT;
    }

    OMX_ERRORTYPE GetParameter(uint32_t index, OMX_PTR p)
    {
        if (p == nullptr) {
            return OMX_ErrorBadParameter;
        }
        std::lock_guard<std::mutex> lk(mu_);
        switch (index) {
            case OMX_IndexParamPortDefinition: {
                auto *d = static_cast<OMX_PARAM_PORTDEFINITIONTYPE *>(p);
                if (!ValidPort(d->nPortIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                *d = ports_[d->nPortIndex].def;
                return OMX_ErrorNone;
            }
            case OMX_IndexParamVideoInit: {
                auto *d = static_cast<OMX_PORT_PARAM_TYPE *>(p);
                d->nPorts = 2;
                d->nStartPortNumber = 0;
                return OMX_ErrorNone;
            }
            case OMX_IndexParamVideoPortFormat: {
                auto *d = static_cast<OMX_VIDEO_PARAM_PORTFORMATTYPE *>(p);
                if (!ValidPort(d->nPortIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                if (d->nIndex > 0) {
                    return OMX_ErrorNoMore;
                }
                const auto &v = ports_[d->nPortIndex].def.format.video;
                d->eCompressionFormat = v.eCompressionFormat;
                d->eColorFormat = v.eColorFormat;
                d->xFramerate = v.xFramerate;
                return OMX_ErrorNone;
            }
            case OMX_IndexCodecVideoPortFormat: {
                auto *d = static_cast<CodecVideoPortFormatParam *>(p);
                if (!ValidPort(d->portIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                if (d->codecColorIndex > 0) {
                    return OMX_ErrorNoMore;
                }
                const auto &v = ports_[d->portIndex].def.format.video;
                d->codecColorFormat = d->portIndex == OUT_PORT ? PIXEL_FMT_NV12 : 0;
                d->codecCompressFormat = static_cast<uint32_t>(v.eCompressionFormat);
                d->framerate = v.xFramerate;
                return OMX_ErrorNone;
            }
            case OMX_IndexParamSupportBufferType: {
                auto *d = static_cast<SupportBufferType *>(p);
                if (!ValidPort(d->portIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                d->bufferTypes = d->portIndex == IN_PORT ? CODEC_BUFFER_TYPE_AVSHARE_MEM_FD :
                    (CODEC_BUFFER_TYPE_AVSHARE_MEM_FD | CODEC_BUFFER_TYPE_HANDLE);
                return OMX_ErrorNone;
            }
            case OMX_IndexParamGetBufferHandleUsage: {
                auto *d = static_cast<GetBufferHandleUsageParams *>(p);
                if (!ValidPort(d->portIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                d->usage = OUT_USAGE;
                return OMX_ErrorNone;
            }
            case OMX_IndexParamStandardComponentRole: {
                auto *d = static_cast<OMX_PARAM_COMPONENTROLETYPE *>(p);
                strncpy(reinterpret_cast<char *>(d->cRole), info_.role, OMX_MAX_STRINGNAME_SIZE - 1);
                return OMX_ErrorNone;
            }
            case OMX_IndexParamVideoAvc: {
                if (info_.hevc) {
                    return OMX_ErrorUnsupportedIndex;
                }
                auto *d = static_cast<OMX_VIDEO_PARAM_AVCTYPE *>(p);
                OMX_U32 port = d->nPortIndex;
                memset(reinterpret_cast<uint8_t *>(d) + offsetof(OMX_VIDEO_PARAM_AVCTYPE, nSliceHeaderSpacing), 0,
                    sizeof(*d) - offsetof(OMX_VIDEO_PARAM_AVCTYPE, nSliceHeaderSpacing));
                d->nPortIndex = port;
                d->eProfile = OMX_VIDEO_AVCProfileHigh;
                d->eLevel = OMX_VIDEO_AVCLevel51;
                return OMX_ErrorNone;
            }
            case OMX_IndexParamVideoHevc: {
                if (!info_.hevc) {
                    return OMX_ErrorUnsupportedIndex;
                }
                auto *d = static_cast<CodecVideoParamHevc *>(p);
                d->profile = CODEC_HEVC_PROFILE_MAIN;
                d->level = CODEC_HEVC_MAIN_TIER_LEVEL51;
                d->keyFrameInterval = 0;
                return OMX_ErrorNone;
            }
            default:
                LOGW("GetParameter index 0x%{public}x unsupported", index);
                return OMX_ErrorUnsupportedIndex;
        }
    }

    OMX_ERRORTYPE SetParameter(uint32_t index, OMX_PTR p)
    {
        if (p == nullptr) {
            return OMX_ErrorBadParameter;
        }
        std::lock_guard<std::mutex> lk(mu_);
        switch (index) {
            case OMX_IndexParamPortDefinition: {
                auto *d = static_cast<OMX_PARAM_PORTDEFINITIONTYPE *>(p);
                if (!ValidPort(d->nPortIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                Port &port = ports_[d->nPortIndex];
                port.def.nBufferCountActual = std::max(d->nBufferCountActual, port.def.nBufferCountMin);
                const auto &v = d->format.video;
                if (d->nPortIndex == IN_PORT) {
                    port.def.nBufferSize = std::max(d->nBufferSize, IN_BUF_SIZE);
                    if (v.nFrameWidth && v.nFrameHeight) {
                        port.def.format.video.nFrameWidth = v.nFrameWidth;
                        port.def.format.video.nFrameHeight = v.nFrameHeight;
                        port.def.format.video.nStride = static_cast<OMX_S32>(v.nFrameWidth);
                        port.def.format.video.nSliceHeight = v.nFrameHeight;
                        /* the output follows the input size until the MFC parsed the stream */
                        if (!mfc_.Streaming()) {
                            SetOutputSize(v.nFrameWidth, v.nFrameHeight, v.nFrameWidth, v.nFrameHeight);
                        }
                    }
                    if (v.xFramerate) {
                        port.def.format.video.xFramerate = v.xFramerate;
                    }
                } else if (v.nFrameWidth && v.nFrameHeight) {
                    if (!mfc_.Streaming()) {
                        SetOutputSize(v.nFrameWidth, v.nFrameHeight, v.nStride > 0 ? v.nStride : 0, v.nSliceHeight);
                    }
                    port.def.nBufferSize = std::max(port.def.nBufferSize, d->nBufferSize);
                }
                LOGI("port %{public}u: %{public}ux%{public}u x%{public}u buffers of %{public}u", d->nPortIndex,
                    port.def.format.video.nFrameWidth, port.def.format.video.nFrameHeight,
                    port.def.nBufferCountActual, port.def.nBufferSize);
                return OMX_ErrorNone;
            }
            case OMX_IndexParamVideoPortFormat: {
                auto *d = static_cast<OMX_VIDEO_PARAM_PORTFORMATTYPE *>(p);
                if (!ValidPort(d->nPortIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                if (d->nPortIndex == OUT_PORT && d->eColorFormat != OMX_COLOR_FormatYUV420SemiPlanar &&
                    d->eColorFormat != OMX_COLOR_FormatUnused) {
                    LOGE("output color format %{public}d unsupported", d->eColorFormat);
                    return OMX_ErrorUnsupportedSetting;
                }
                if (d->xFramerate) {
                    ports_[d->nPortIndex].def.format.video.xFramerate = d->xFramerate;
                }
                return OMX_ErrorNone;
            }
            case OMX_IndexCodecVideoPortFormat: {
                auto *d = static_cast<CodecVideoPortFormatParam *>(p);
                if (!ValidPort(d->portIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                if (d->portIndex == OUT_PORT && d->codecColorFormat != static_cast<uint32_t>(PIXEL_FMT_NV12)) {
                    LOGE("output pixel format %{public}u unsupported (NV12 only)", d->codecColorFormat);
                    return OMX_ErrorUnsupportedSetting;
                }
                if (d->framerate) {
                    ports_[d->portIndex].def.format.video.xFramerate = d->framerate;
                }
                return OMX_ErrorNone;
            }
            case OMX_IndexParamUseBufferType: {
                auto *d = static_cast<UseBufferType *>(p);
                if (!ValidPort(d->portIndex)) {
                    return OMX_ErrorBadPortIndex;
                }
                uint32_t ok = d->portIndex == IN_PORT ? CODEC_BUFFER_TYPE_AVSHARE_MEM_FD :
                    (CODEC_BUFFER_TYPE_AVSHARE_MEM_FD | CODEC_BUFFER_TYPE_HANDLE);
                if ((d->bufferType & ok) == 0) {
                    LOGE("port %{public}u: buffer type 0x%{public}x unsupported", d->portIndex, d->bufferType);
                    return OMX_ErrorUnsupportedSetting;
                }
                ports_[d->portIndex].bufferType = d->bufferType;
                LOGI("port %{public}u uses buffer type 0x%{public}x", d->portIndex, d->bufferType);
                return OMX_ErrorNone;
            }
            case OMX_IndexParamStandardComponentRole:
            case OMX_IndexParamVideoAvc:
            case OMX_IndexParamVideoHevc:
            case OMX_IndexParamProcessName:
            case OMX_IndexParamWorkingFrequency:
            case OMX_IndexParamLowLatency:
            case OMX_IndexColorAspects:
            case OMX_IndexParamPassthrough:
                return OMX_ErrorNone;
            default:
                LOGW("SetParameter index 0x%{public}x unsupported", index);
                return OMX_ErrorUnsupportedIndex;
        }
    }

    OMX_ERRORTYPE GetConfig(uint32_t index, OMX_PTR p)
    {
        if (p == nullptr) {
            return OMX_ErrorBadParameter;
        }
        std::lock_guard<std::mutex> lk(mu_);
        if (index == OMX_IndexConfigCommonOutputCrop) {
            auto *r = static_cast<OMX_CONFIG_RECTTYPE *>(p);
            const auto &v = ports_[OUT_PORT].def.format.video;
            r->nLeft = 0;
            r->nTop = 0;
            r->nWidth = v.nFrameWidth;
            r->nHeight = v.nFrameHeight;
            if (cropValid_ && crop_[0] + crop_[2] <= v.nFrameWidth && crop_[1] + crop_[3] <= v.nFrameHeight) {
                r->nLeft = static_cast<OMX_S32>(crop_[0]);
                r->nTop = static_cast<OMX_S32>(crop_[1]);
                r->nWidth = crop_[2];
                r->nHeight = crop_[3];
            }
            return OMX_ErrorNone;
        }
        LOGW("GetConfig index 0x%{public}x unsupported", index);
        return OMX_ErrorUnsupportedIndex;
    }

    /* ---- buffers ---- */
    void DeleteHeader(OMX_BUFFERHEADERTYPE *h)
    {
        if (h->pPlatformPrivate != nullptr) { /* we allocated pBuffer */
            free(h->pBuffer);
        }
        delete h;
    }

    OMX_ERRORTYPE AddBuffer(OMX_BUFFERHEADERTYPE **pp, OMX_U32 portIndex, OMX_PTR app, OMX_U32 size, OMX_U8 *buf,
        bool allocate)
    {
        if (pp == nullptr || !ValidPort(portIndex)) {
            return OMX_ErrorBadParameter;
        }
        auto *h = new OMX_BUFFERHEADERTYPE;
        InitStruct(*h);
        if (allocate) {
            h->pBuffer = static_cast<OMX_U8 *>(calloc(1, size));
            if (h->pBuffer == nullptr) {
                delete h;
                return OMX_ErrorInsufficientResources;
            }
            h->pPlatformPrivate = h; /* marks pBuffer as ours */
        } else {
            h->pBuffer = buf;
        }
        h->nAllocLen = size;
        h->pAppPrivate = app;
        if (portIndex == IN_PORT) {
            h->nInputPortIndex = IN_PORT;
            h->nOutputPortIndex = OMX_ALL;
        } else {
            h->nOutputPortIndex = OUT_PORT;
            h->nInputPortIndex = OMX_ALL;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            Port &port = ports_[portIndex];
            port.buffers.push_back(h);
            if (port.buffers.size() >= port.def.nBufferCountActual) {
                port.def.bPopulated = OMX_TRUE;
            }
        }
        *pp = h;
        Wake();
        return OMX_ErrorNone;
    }

    OMX_ERRORTYPE FreeBuffer(OMX_U32 portIndex, OMX_BUFFERHEADERTYPE *h)
    {
        if (h == nullptr || !ValidPort(portIndex)) {
            return OMX_ErrorBadParameter;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            Port &port = ports_[portIndex];
            auto it = std::find(port.buffers.begin(), port.buffers.end(), h);
            if (it == port.buffers.end()) {
                return OMX_ErrorBadParameter;
            }
            port.buffers.erase(it);
            port.def.bPopulated = OMX_FALSE;
            auto &q = portIndex == IN_PORT ? inQueue_ : outQueue_;
            q.erase(std::remove(q.begin(), q.end(), h), q.end());
        }
        DeleteHeader(h);
        Wake();
        return OMX_ErrorNone;
    }

    OMX_ERRORTYPE QueueBuffer(OMX_U32 portIndex, OMX_BUFFERHEADERTYPE *h)
    {
        if (h == nullptr) {
            return OMX_ErrorBadParameter;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (state_ != OMX_StateExecuting && state_ != OMX_StatePause && state_ != OMX_StateIdle) {
                return OMX_ErrorIncorrectStateOperation;
            }
            (portIndex == IN_PORT ? inQueue_ : outQueue_).push_back(h);
        }
        Wake();
        return OMX_ErrorNone;
    }

    /* ---- commands ---- */
    OMX_ERRORTYPE SendCommand(OMX_COMMANDTYPE cmd, OMX_U32 param)
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if ((cmd == OMX_CommandPortDisable || cmd == OMX_CommandPortEnable || cmd == OMX_CommandFlush) &&
                param != OMX_ALL && !ValidPort(param)) {
                return OMX_ErrorBadPortIndex;
            }
            if (cmd == OMX_CommandPortDisable || cmd == OMX_CommandPortEnable) {
                /* bEnabled changes at once (OMX IL 1.1 3.2.2.4/5): buffers may be freed/added from now on */
                for (OMX_U32 i = 0; i < 2; i++) {
                    if (param == OMX_ALL || param == i) {
                        ports_[i].def.bEnabled = cmd == OMX_CommandPortEnable ? OMX_TRUE : OMX_FALSE;
                        ports_[i].transitioningToDisable = cmd == OMX_CommandPortDisable;
                        ports_[i].transitioningToEnable = cmd == OMX_CommandPortEnable;
                    }
                }
            }
            cmds_.push_back({ cmd, param });
        }
        Wake();
        return OMX_ErrorNone;
    }

    void Wake()
    {
        uint64_t one = 1;
        (void)write(evFd_, &one, sizeof(one));
    }

    void Event(OMX_EVENTTYPE ev, OMX_U32 d1, OMX_U32 d2)
    {
        if (cb_.EventHandler != nullptr) {
            cb_.EventHandler(&comp_, appData_, ev, d1, d2, nullptr);
        }
    }

    void ReturnInput(OMX_BUFFERHEADERTYPE *h)
    {
        h->nFilledLen = 0;
        h->nOffset = 0;
        if (cb_.EmptyBufferDone != nullptr) {
            cb_.EmptyBufferDone(&comp_, appData_, h);
        }
    }

    void ReturnOutput(OMX_BUFFERHEADERTYPE *h)
    {
        if (cb_.FillBufferDone != nullptr) {
            cb_.FillBufferDone(&comp_, appData_, h);
        }
    }

    /* give every queued buffer of a port back (empty) */
    void ReturnAll(OMX_U32 portIndex)
    {
        std::deque<OMX_BUFFERHEADERTYPE *> q;
        {
            std::lock_guard<std::mutex> lk(mu_);
            q.swap(portIndex == IN_PORT ? inQueue_ : outQueue_);
        }
        for (auto *h : q) {
            if (portIndex == IN_PORT) {
                ReturnInput(h);
            } else {
                h->nFilledLen = 0;
                h->nFlags = 0;
                ReturnOutput(h);
            }
        }
    }

    void ResetDecoder()
    {
        for (auto &f : pending_) {
            if (mfc_.IsOpen()) {
                mfc_.RequeueFrame(f.index);
            }
        }
        pending_.clear();
        mfc_.Close();
        eosPending_ = false;
    }

    /* worker: run one command; false = not finished yet (waits for buffers) */
    bool RunCommand(const Command &c)
    {
        switch (c.cmd) {
            case OMX_CommandStateSet: {
                auto target = static_cast<OMX_STATETYPE>(c.param);
                OMX_STATETYPE cur;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    cur = state_;
                }
                if (target == cur) {
                    Event(OMX_EventError, static_cast<OMX_U32>(OMX_ErrorSameState), 0);
                    return true;
                }
                if (cur == OMX_StateLoaded && target == OMX_StateIdle) {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (auto &p : ports_) {
                        if (p.def.bEnabled && p.buffers.size() < p.def.nBufferCountActual) {
                            return false;
                        }
                    }
                } else if ((cur == OMX_StateExecuting || cur == OMX_StatePause) && target == OMX_StateIdle) {
                    ResetDecoder();
                    ReturnAll(IN_PORT);
                    ReturnAll(OUT_PORT);
                } else if (cur == OMX_StateIdle && target == OMX_StateLoaded) {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (auto &p : ports_) {
                        if (!p.buffers.empty()) {
                            return false;
                        }
                    }
                } else if (target == OMX_StateInvalid) {
                    ResetDecoder();
                } else if (!((cur == OMX_StateIdle && (target == OMX_StateExecuting || target == OMX_StatePause)) ||
                    (cur == OMX_StateExecuting && target == OMX_StatePause) ||
                    (cur == OMX_StatePause && target == OMX_StateExecuting) ||
                    (cur == OMX_StateLoaded && target == OMX_StateWaitForResources))) {
                    Event(OMX_EventError, static_cast<OMX_U32>(OMX_ErrorIncorrectStateTransition), 0);
                    return true;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = target;
                }
                LOGI("state %{public}d -> %{public}d", cur, target);
                Event(OMX_EventCmdComplete, OMX_CommandStateSet, target);
                return true;
            }
            case OMX_CommandFlush: {
                for (OMX_U32 i = 0; i < 2; i++) {
                    if (c.param != OMX_ALL && c.param != i) {
                        continue;
                    }
                    if (i == IN_PORT) {
                        ResetDecoder(); /* reopened with the cached header on the next input */
                    } else {
                        for (auto &f : pending_) {
                            mfc_.RequeueFrame(f.index);
                        }
                        pending_.clear();
                    }
                    ReturnAll(i);
                    Event(OMX_EventCmdComplete, OMX_CommandFlush, i);
                }
                return true;
            }
            case OMX_CommandPortDisable: {
                for (OMX_U32 i = 0; i < 2; i++) {
                    if (c.param == OMX_ALL || c.param == i) {
                        if (i == IN_PORT) {
                            ResetDecoder();
                        }
                        ReturnAll(i);
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    for (OMX_U32 i = 0; i < 2; i++) {
                        if ((c.param == OMX_ALL || c.param == i) && !ports_[i].buffers.empty()) {
                            return false;
                        }
                    }
                    for (OMX_U32 i = 0; i < 2; i++) {
                        if (c.param == OMX_ALL || c.param == i) {
                            ports_[i].transitioningToDisable = false;
                        }
                    }
                }
                for (OMX_U32 i = 0; i < 2; i++) {
                    if (c.param == OMX_ALL || c.param == i) {
                        Event(OMX_EventCmdComplete, OMX_CommandPortDisable, i);
                    }
                }
                return true;
            }
            case OMX_CommandPortEnable: {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (state_ != OMX_StateLoaded) {
                        for (OMX_U32 i = 0; i < 2; i++) {
                            if ((c.param == OMX_ALL || c.param == i) &&
                                ports_[i].buffers.size() < ports_[i].def.nBufferCountActual) {
                                return false;
                            }
                        }
                    }
                    for (OMX_U32 i = 0; i < 2; i++) {
                        if (c.param == OMX_ALL || c.param == i) {
                            ports_[i].transitioningToEnable = false;
                        }
                    }
                    if (c.param == OUT_PORT || c.param == OMX_ALL) {
                        reconfiguring_ = false;
                    }
                }
                for (OMX_U32 i = 0; i < 2; i++) {
                    if (c.param == OMX_ALL || c.param == i) {
                        Event(OMX_EventCmdComplete, OMX_CommandPortEnable, i);
                    }
                }
                return true;
            }
            default:
                Event(OMX_EventError, static_cast<OMX_U32>(OMX_ErrorNotImplemented), 0);
                return true;
        }
    }

    /* ---- decoding ---- */

    /* open the MFC and get the header in; true when the stream is running */
    bool EnsureStreaming(const uint8_t *data, size_t len, size_t &consumed)
    {
        consumed = 0;
        if (!mfc_.IsOpen()) {
            uint32_t inSize;
            {
                std::lock_guard<std::mutex> lk(mu_);
                inSize = ports_[IN_PORT].def.nBufferSize;
            }
            if (!mfc_.Open(info_, inSize)) {
                Event(OMX_EventError, static_cast<OMX_U32>(OMX_ErrorHardware), 0);
                return false;
            }
        }
        if (mfc_.Streaming()) {
            return true;
        }
        size_t hl = HeaderLen(data, len, info_.hevc);
        if (hl > 0) {
            header_.assign(data, data + hl);
            consumed = hl;
        }
        if (header_.empty()) {
            return false; /* no header yet: wait for one */
        }
        if (!mfc_.QueueInput(header_.data(), header_.size(), 0)) {
            return false;
        }
        if (!mfc_.StartCapture()) {
            mfc_.Close();
            LOGE("MFC could not start decoding (out of CMA?)");
            Event(OMX_EventError, static_cast<OMX_U32>(OMX_ErrorInsufficientResources), 0);
            return false;
        }
        OnStreamGeometry();
        return true;
    }

    /* the MFC knows the picture size: tell the client if the output port has to change */
    void OnStreamGeometry()
    {
        bool changed;
        {
            std::lock_guard<std::mutex> lk(mu_);
            cropValid_ = false;
            cropChecked_ = false;
            const auto &v = ports_[OUT_PORT].def.format.video;
            changed = v.nFrameWidth != mfc_.visW || v.nFrameHeight != mfc_.visH;
            if (changed) {
                SetOutputSize(mfc_.visW, mfc_.visH, mfc_.visW, mfc_.visH);
                reconfiguring_ = true;
            }
        }
        if (changed) {
            LOGI("output port changes to %{public}ux%{public}u", mfc_.visW, mfc_.visH);
            Event(OMX_EventPortSettingsChanged, OUT_PORT, OMX_IndexParamPortDefinition);
        }
    }

    void FeedInputs()
    {
        for (;;) {
            OMX_BUFFERHEADERTYPE *h = nullptr;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (state_ != OMX_StateExecuting || inQueue_.empty() || !ports_[IN_PORT].def.bEnabled) {
                    return;
                }
                h = inQueue_.front();
            }
            const uint8_t *data = h->pBuffer + h->nOffset;
            size_t len = h->nFilledLen;
            bool eos = (h->nFlags & OMX_BUFFERFLAG_EOS) != 0;
            if (inputsSeen_ < 4) {
                inputsSeen_++;
                char hex[64] = {};
                for (size_t i = 0; i < len && i < 16; i++) {
                    snprintf(hex + i * 3, 4, " %02x", data[i]);
                }
                LOGW("input %{public}u: %{public}zu bytes flags 0x%{public}x:%{public}s", inputsSeen_, len,
                    h->nFlags, hex);
            }
            bool config = (h->nFlags & OMX_BUFFERFLAG_CODECCONFIG) != 0;
            if (len > 0 && !eosPending_) {
                if (config && mfc_.Streaming()) {
                    size_t hl = HeaderLen(data, len, info_.hevc);
                    if (hl == len) {
                        header_.assign(data, data + len); /* new parameter sets: kept for a reopen */
                        len = 0;
                    }
                }
                if (len > 0) {
                    if (mfc_.IsOpen()) {
                        mfc_.DequeueInputs();
                    }
                    if (mfc_.IsOpen() && mfc_.Streaming() && !mfc_.HasFreeInput()) {
                        return; /* MFC input full: wait */
                    }
                    size_t consumed = 0;
                    if (!mfc_.Streaming() && !EnsureStreaming(data, len, consumed)) {
                        /* no header yet (or MFC failure): the buffer is dropped */
                        len = 0;
                    } else {
                        data += consumed;
                        len -= consumed;
                        if (len > 0) {
                            mfc_.DequeueInputs();
                            if (!mfc_.HasFreeInput()) {
                                /* header went in, frame waits: keep the rest of this buffer */
                                h->nOffset += static_cast<OMX_U32>(consumed);
                                h->nFilledLen -= static_cast<OMX_U32>(consumed);
                                return;
                            }
                            (void)mfc_.QueueInput(data, len, h->nTimeStamp);
                        }
                    }
                }
            }
            if (eos) {
                if (mfc_.Streaming()) {
                    mfc_.Stop();
                    eosPending_ = true;
                } else {
                    eosWithoutStream_ = true;
                }
            }
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (!inQueue_.empty() && inQueue_.front() == h) {
                    inQueue_.pop_front();
                } else {
                    continue; /* freed meanwhile */
                }
            }
            ReturnInput(h);
        }
    }

    /* copy one NV12M frame into an output buffer; returns the bytes written */
    size_t CopyFrame(unsigned index, OMX_BUFFERHEADERTYPE *h, uint32_t bufferType)
    {
        const Plane &y = mfc_.CapPlane(index, 0);
        const Plane &uv = mfc_.CapPlane(index, 1);
        uint32_t w = mfc_.visW, ht = mfc_.visH;
        const uint8_t *sy = y.p + static_cast<size_t>(mfc_.visTop) * mfc_.bpl0 + mfc_.visLeft;
        const uint8_t *suv = uv.p + static_cast<size_t>(mfc_.visTop / 2) * mfc_.bpl1 + (mfc_.visLeft & ~1u);
        if (bufferType == CODEC_BUFFER_TYPE_HANDLE) {
            auto *bh = reinterpret_cast<BufferHandle *>(h->pBuffer);
            if (bh == nullptr || bh->fd < 0 || bh->stride <= 0 || bh->height <= 0) {
                return 0;
            }
            uint32_t stride = static_cast<uint32_t>(bh->stride);
            uint32_t rows = static_cast<uint32_t>(bh->height);
            size_t need = static_cast<size_t>(stride) * rows * 3 / 2;
            size_t size = bh->size > 0 ? static_cast<size_t>(bh->size) : need;
            if (size < need || stride < w) {
                LOGE("output handle %{public}dx%{public}d stride %{public}d size %{public}d too small",
                    bh->width, bh->height, bh->stride, bh->size);
                return 0;
            }
            void *m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, bh->fd, 0);
            if (m == MAP_FAILED) {
                LOGE("mmap output handle failed: %{public}d", errno);
                return 0;
            }
            dma_buf_sync s = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE };
            (void)ioctl(bh->fd, DMA_BUF_IOCTL_SYNC, &s);
            CopyPlanes(static_cast<uint8_t *>(m), stride, rows, sy, suv, std::min(w, stride), std::min(ht, rows));
            s.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE;
            (void)ioctl(bh->fd, DMA_BUF_IOCTL_SYNC, &s);
            munmap(m, size);
            return need;
        }
        uint32_t stride, slice;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stride = static_cast<uint32_t>(ports_[OUT_PORT].def.format.video.nStride);
            slice = ports_[OUT_PORT].def.format.video.nSliceHeight;
        }
        size_t need = static_cast<size_t>(stride) * slice * 3 / 2;
        if (h->pBuffer == nullptr || h->nAllocLen < need) {
            LOGE("output buffer of %{public}u bytes < %{public}zu", h->nAllocLen, need);
            return 0;
        }
        CopyPlanes(h->pBuffer, stride, slice, sy, suv, w, ht);
        return need;
    }

    void CopyPlanes(uint8_t *dst, uint32_t stride, uint32_t rows, const uint8_t *sy, const uint8_t *suv, uint32_t w,
        uint32_t h)
    {
        for (uint32_t r = 0; r < h; r++) {
            memcpy(dst + static_cast<size_t>(r) * stride, sy + static_cast<size_t>(r) * mfc_.bpl0, w);
        }
        uint8_t *duv = dst + static_cast<size_t>(stride) * rows;
        for (uint32_t r = 0; r < h / 2; r++) {
            memcpy(duv + static_cast<size_t>(r) * stride, suv + static_cast<size_t>(r) * mfc_.bpl1, w);
        }
    }

    void DrainOutputs()
    {
        if (mfc_.IsOpen()) {
            if (mfc_.CheckEvents()) {
                LOGI("resolution change");
                for (auto &f : pending_) {
                    mfc_.RequeueFrame(f.index);
                }
                pending_.clear();
                if (mfc_.RestartCapture()) {
                    OnStreamGeometry();
                }
            }
            Frame fr;
            while (mfc_.DequeueFrame(fr)) {
                pending_.push_back(fr);
            }
            mfc_.DequeueInputs();
            if (!cropChecked_ && !pending_.empty()) {
                cropChecked_ = true;
                if (mfc_.RefreshCrop()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        crop_ = {0, 0, mfc_.visW, mfc_.visH}; /* CopyFrame puts the visible area at 0,0 */
                        cropValid_ = true;
                    }
                    LOGI("crop changes to %{public}u,%{public}u %{public}ux%{public}u", mfc_.visLeft, mfc_.visTop,
                         mfc_.visW, mfc_.visH);
                    Event(OMX_EventPortSettingsChanged, OUT_PORT, OMX_IndexConfigCommonOutputCrop);
                }
            }
        }
        for (;;) {
            OMX_BUFFERHEADERTYPE *h = nullptr;
            uint32_t type;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (state_ != OMX_StateExecuting || reconfiguring_ || !ports_[OUT_PORT].def.bEnabled ||
                    outQueue_.empty()) {
                    break;
                }
                if (pending_.empty() && !eosWithoutStream_) {
                    break;
                }
                h = outQueue_.front();
                outQueue_.pop_front();
                type = ports_[OUT_PORT].bufferType;
            }
            h->nOffset = 0;
            h->nFlags = 0;
            h->nFilledLen = 0;
            if (pending_.empty()) { /* EOS before any stream */
                eosWithoutStream_ = false;
                h->nFlags = OMX_BUFFERFLAG_EOS;
                ReturnOutput(h);
                Event(OMX_EventBufferFlag, OUT_PORT, OMX_BUFFERFLAG_EOS);
                continue;
            }
            Frame fr = pending_.front();
            pending_.pop_front();
            if (!fr.empty) {
                h->nFilledLen = static_cast<OMX_U32>(CopyFrame(fr.index, h, type));
                h->nTimeStamp = fr.pts;
                h->nFlags = OMX_BUFFERFLAG_ENDOFFRAME;
                frames_++;
            }
            mfc_.RequeueFrame(fr.index);
            if (fr.last) {
                h->nFlags |= OMX_BUFFERFLAG_EOS;
                eosPending_ = false;
                LOGI("EOS after %{public}llu frames", static_cast<unsigned long long>(frames_));
                /* the MFC instance is finished: reopen on new input */
                pending_.clear();
                mfc_.Close();
            }
            ReturnOutput(h);
            if (h->nFlags & OMX_BUFFERFLAG_EOS) {
                Event(OMX_EventBufferFlag, OUT_PORT, OMX_BUFFERFLAG_EOS);
            }
        }
    }

    void Run()
    {
        for (;;) {
            pollfd p[2] = {};
            p[0].fd = evFd_;
            p[0].events = POLLIN;
            int n = 1;
            if (mfc_.IsOpen()) {
                p[1].fd = mfc_.Fd();
                p[1].events = POLLIN | POLLOUT | POLLPRI;
                n = 2;
            }
            (void)poll(p, n, 50);
            uint64_t v;
            (void)read(evFd_, &v, sizeof(v));
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (quit_) {
                    return;
                }
            }
            /* commands in order; one that waits for buffers blocks the ones behind it */
            for (;;) {
                Command c;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (cmds_.empty()) {
                        break;
                    }
                    c = cmds_.front();
                }
                if (!RunCommand(c)) {
                    break;
                }
                std::lock_guard<std::mutex> lk(mu_);
                cmds_.pop_front();
            }
            FeedInputs();
            DrainOutputs();
            FeedInputs();
        }
    }

    const CompInfo &info_;
    OMX_COMPONENTTYPE comp_;
    OMX_CALLBACKTYPE cb_ = {};
    OMX_PTR appData_ = nullptr;
    std::mutex mu_;
    OMX_STATETYPE state_ = OMX_StateLoaded;
    Port ports_[2];
    std::deque<OMX_BUFFERHEADERTYPE *> inQueue_, outQueue_;
    std::deque<Command> cmds_;
    bool quit_ = false;
    bool reconfiguring_ = false;
    int evFd_ = -1;
    std::thread worker_;
    /* worker-only state */
    Mfc mfc_;
    std::vector<uint8_t> header_;
    std::deque<Frame> pending_;
    bool eosPending_ = false;
    bool eosWithoutStream_ = false;
    /* visible rectangle reported after the first frame (left, top, width, height) */
    std::array<uint32_t, 4> crop_ {};
    bool cropValid_ = false;
    bool cropChecked_ = false;
    uint64_t frames_ = 0;
    unsigned inputsSeen_ = 0;
};

const CompInfo *FindComponent(const char *name)
{
    for (const auto &c : COMPONENTS) {
        if (name != nullptr && strcmp(name, c.name) == 0) {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

/* ---- OMX core ---- */
extern "C" {
OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_Init(void)
{
    LOGI("MFC OMX core (dream2lte)");
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_Deinit(void)
{
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_ComponentNameEnum(OMX_STRING name, OMX_U32 len, OMX_U32 index)
{
    if (name == nullptr || len == 0) {
        return OMX_ErrorBadParameter;
    }
    if (index >= sizeof(COMPONENTS) / sizeof(COMPONENTS[0])) {
        return OMX_ErrorNoMore;
    }
    strncpy(name, COMPONENTS[index].name, len - 1);
    name[len - 1] = 0;
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetHandle(OMX_HANDLETYPE *handle, OMX_STRING name, OMX_PTR appData,
    OMX_CALLBACKTYPE *callbacks)
{
    if (handle == nullptr) {
        return OMX_ErrorBadParameter;
    }
    const CompInfo *ci = FindComponent(name);
    if (ci == nullptr) {
        LOGW("component %{public}s not available on the MFC", name ? name : "(null)");
        return OMX_ErrorComponentNotFound;
    }
    /* No component without a usable MFC (not loaded yet, or its node not yet handed to us early in boot): the
     * codec framework then falls back to the software decoder instead of a component that fails in Executing. */
    int probe = open(MFC_DEV, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (probe < 0) {
        LOGW("%{public}s: cannot open %{public}s (%{public}d), not offering the hardware decoder", ci->name,
             MFC_DEV, errno);
        return OMX_ErrorInsufficientResources;
    }
    close(probe);
    auto *c = new (std::nothrow) Component(*ci);
    if (c == nullptr) {
        return OMX_ErrorInsufficientResources;
    }
    OMX_COMPONENTTYPE *comp = c->Handle();
    if (callbacks != nullptr) {
        comp->SetCallbacks(comp, callbacks, appData);
    }
    *handle = comp;
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_FreeHandle(OMX_HANDLETYPE handle)
{
    if (handle == nullptr) {
        return OMX_ErrorBadParameter;
    }
    auto *comp = static_cast<OMX_COMPONENTTYPE *>(handle);
    delete static_cast<Component *>(comp->pComponentPrivate);
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetRolesOfComponent(OMX_STRING name, OMX_U32 *num, OMX_U8 **roles)
{
    const CompInfo *ci = FindComponent(name);
    if (ci == nullptr || num == nullptr) {
        return OMX_ErrorInvalidComponentName;
    }
    if (roles != nullptr && *num >= 1 && roles[0] != nullptr) {
        strncpy(reinterpret_cast<char *>(roles[0]), ci->role, OMX_MAX_STRINGNAME_SIZE - 1);
        roles[0][OMX_MAX_STRINGNAME_SIZE - 1] = 0;
    }
    *num = 1;
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_GetComponentsOfRole(OMX_STRING role, OMX_U32 *num, OMX_U8 **names)
{
    if (role == nullptr || num == nullptr) {
        return OMX_ErrorBadParameter;
    }
    OMX_U32 n = 0;
    for (const auto &c : COMPONENTS) {
        if (strcmp(role, c.role) != 0) {
            continue;
        }
        if (names != nullptr && n < *num && names[n] != nullptr) {
            strncpy(reinterpret_cast<char *>(names[n]), c.name, OMX_MAX_STRINGNAME_SIZE - 1);
            names[n][OMX_MAX_STRINGNAME_SIZE - 1] = 0;
        }
        n++;
    }
    *num = n;
    return OMX_ErrorNone;
}

OMX_API OMX_ERRORTYPE OMX_APIENTRY OMX_SetupTunnel(OMX_HANDLETYPE, OMX_U32, OMX_HANDLETYPE, OMX_U32)
{
    return OMX_ErrorNotImplemented;
}

OMX_API OMX_ERRORTYPE OMX_GetContentPipe(OMX_HANDLETYPE *, OMX_STRING)
{
    return OMX_ErrorNotImplemented;
}
} // extern "C"
