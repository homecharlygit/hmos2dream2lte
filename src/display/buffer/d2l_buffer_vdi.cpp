/*
 * Display buffer VDI for HarmonyOS on the Galaxy S8+ (dream2lte, Exynos 8895, mainline Linux).
 *
 * Two kinds of memory:
 *  - the framebuffer target of render_service (HBM_USE_MEM_FB): the only buffer the composer scans out. The
 *    Exynos 8895 DECON has no IOMMU, so it must be physically contiguous: a DRM dumb buffer of exynos-drm
 *    (/dev/dri/card0, from the 256 MB CMA pool), exported as a dma-buf;
 *  - everything else (app windows, textures, video): the dma-buf system heap (/dev/dma_heap/system). panfrost
 *    reaches it through the Mali MMU, and keeping it out of CMA leaves the pool for scanout.
 * Based on the hmos2star2lte allocator (itself based on the hmos2sweet DRM dumb-buffer allocator).
 *
 * Interface: OpenHarmony 5.0.x IDisplayBufferVdi.  License: Apache-2.0
 */
#define SWEET_LOG_TAG "D2lGralloc"
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dlfcn.h>
#include <linux/dma-buf.h>

#include "idisplay_buffer_vdi.h"
#include "v1_0/display_composer_type.h"
#include "sweet_log.h"

using namespace OHOS::HDI::Display::Buffer::V1_0;
using namespace OHOS::HDI::Display::Composer::V1_0;

namespace {
constexpr int32_t DISPLAY_SUCCESS_ = 0;
constexpr int32_t DISPLAY_FAILURE_ = -1;
constexpr int32_t DISPLAY_PARAM_ERR_ = -2;
constexpr int32_t DISPLAY_NOMEM_ = -6;
constexpr int32_t DISPLAY_NOT_SUPPORT_ = -5;

struct FormatInfo {
    uint32_t bitsPerPixel;   /* for the first plane, used for the dumb allocation */
    uint32_t heightNum;      /* total height = height * heightNum / heightDen */
    uint32_t heightDen;
};

bool GetFormatInfo(uint32_t format, FormatInfo &fi)
{
    switch (format) {
        case PIXEL_FMT_RGBX_8888:
        case PIXEL_FMT_RGBA_8888:
        case PIXEL_FMT_BGRX_8888:
        case PIXEL_FMT_BGRA_8888:
        case PIXEL_FMT_RGBA_1010102:
            fi = {32, 1, 1}; return true;
        case PIXEL_FMT_RGB_888:
            fi = {24, 1, 1}; return true;
        case PIXEL_FMT_RGB_565:
        case PIXEL_FMT_BGR_565:
        case PIXEL_FMT_RGBA_4444:
        case PIXEL_FMT_RGBX_4444:
        case PIXEL_FMT_BGRA_4444:
        case PIXEL_FMT_BGRX_4444:
        case PIXEL_FMT_RGBA_5551:
        case PIXEL_FMT_RGBX_5551:
        case PIXEL_FMT_BGRA_5551:
        case PIXEL_FMT_BGRX_5551:
        case PIXEL_FMT_YUYV_422_PKG:
        case PIXEL_FMT_UYVY_422_PKG:
        case PIXEL_FMT_YVYU_422_PKG:
        case PIXEL_FMT_VYUY_422_PKG:
        case PIXEL_FMT_YUV_422_I:
            fi = {16, 1, 1}; return true;
        case 38: /* PIXEL_FMT_BLOB: camera JPEG output, sized like a 4:2:0 frame */
        case PIXEL_FMT_YCBCR_420_SP:
        case PIXEL_FMT_YCRCB_420_SP:
        case PIXEL_FMT_YCBCR_420_P:
        case PIXEL_FMT_YCRCB_420_P:
            fi = {8, 3, 2}; return true;
        case PIXEL_FMT_YCBCR_422_SP:
        case PIXEL_FMT_YCRCB_422_SP:
        case PIXEL_FMT_YCBCR_422_P:
        case PIXEL_FMT_YCRCB_422_P:
            fi = {8, 2, 1}; return true;
        default:
            return false;
    }
}

/* dma-buf heaps (<linux/dma-heap.h>, spelled out: the OHOS sysroot may not have the header) */
struct DmaHeapAllocationData { uint64_t len; uint32_t fd; uint32_t fdFlags; uint64_t heapFlags; };
constexpr unsigned long DMA_HEAP_IOCTL_ALLOC_ = _IOWR('H', 0x0, DmaHeapAllocationData);

/* DRM dumb buffers + PRIME (<drm/drm.h>, <drm/drm_mode.h>) */
struct DrmModeCreateDumb { uint32_t height; uint32_t width; uint32_t bpp; uint32_t flags;
                           uint32_t handle; uint32_t pitch; uint64_t size; };
struct DrmModeDestroyDumb { uint32_t handle; };
struct DrmPrimeHandle { uint32_t handle; uint32_t flags; int32_t fd; };
constexpr unsigned long DRM_IOCTL_MODE_CREATE_DUMB_ = _IOWR('d', 0xB2, DrmModeCreateDumb);
constexpr unsigned long DRM_IOCTL_MODE_DESTROY_DUMB_ = _IOWR('d', 0xB4, DrmModeDestroyDumb);
constexpr unsigned long DRM_IOCTL_PRIME_HANDLE_TO_FD_ = _IOWR('d', 0x2d, DrmPrimeHandle);
constexpr unsigned long DRM_IOCTL_DROP_MASTER_ = _IO('d', 0x1f);

/* bring-up trace to /dev/kmsg (hilog drops this host's lines): the CACHE log keeps it */
void KTrace(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void KTrace(const char *fmt, ...)
{
    static int kfd = -2;
    if (kfd == -2) {
        kfd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    if (kfd < 0) {
        return;
    }
    char msg[256];
    int n = snprintf(msg, sizeof(msg), "<6>gralloc: ");
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg + n, sizeof(msg) - n, fmt, ap);
    va_end(ap);
    (void)write(kfd, msg, strnlen(msg, sizeof(msg)));
}

/* panel size (exynos-drm mode): buffers at least this big are full-screen candidates for scanout */
constexpr uint32_t PANEL_W = 1440;
constexpr uint32_t PANEL_H = 2960;

int HeapFd()
{
    static int fd = -1;
    static std::once_flag once;
    std::call_once(once, [] {
        fd = open("/dev/dma_heap/system", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            SLOGE("open /dev/dma_heap/system failed: %{public}d", errno);
        }
    });
    return fd;
}

/* dma-buf of at least len bytes from the system heap, -1 on failure */
int HeapAllocFd(size_t len)
{
    int heap = HeapFd();
    if (heap < 0) {
        return -1;
    }
    DmaHeapAllocationData a = {len, 0, O_RDWR | O_CLOEXEC, 0};
    if (ioctl(heap, DMA_HEAP_IOCTL_ALLOC_, &a) != 0) {
        SLOGE("DMA_HEAP_IOCTL_ALLOC %{public}zu failed: %{public}d", len, errno);
        return -1;
    }
    return static_cast<int>(a.fd);
}

/*
 * uid of the process asking for the buffer (traced only). allocator_host serves AllocMem on an IPC thread, so
 * IPCSkeleton::GetCallingUid() is the client. It is render_service (1003) for every window: the buffer queues live
 * there. -1 if unavailable.
 */

int CallerUid()
{
    using Fn = int (*)();
    static Fn fn = reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, "_ZN4OHOS11IPCSkeleton13GetCallingUidEv"));
    return fn != nullptr ? fn() : -1;
}

/*
 * CMA left free, in KiB (-1 if unknown). Full-screen window buffers only go to CMA while this stays above
 * CMA_RESERVE_KB: render_service allocates every window with the scanout usage, and without a reserve they took the
 * whole pool, leaving nothing for the MFC (its frame buffers are CMA too). The framebuffer target (HBM_USE_MEM_FB)
 * ignores the reserve; a full-screen target that lands in the heap is shown by the composer through a copy.
 */
constexpr long CMA_RESERVE_KB = 96 * 1024;

long MeminfoKb(const char *key)
{
    int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return -1;
    }
    buf[n] = 0;
    const char *p = strstr(buf, key);
    return p != nullptr ? strtol(p + strlen(key), nullptr, 10) : -1;
}

long CmaFreeKb()
{
    return MeminfoKb("CmaFree:");
}

/*
 * With the 384 MB pool (cma=384M, devices/dream2lte/device.json) the reserve is not checked: app windows no longer
 * ask for scanout memory (only render_service's own full-screen buffers do), and CmaFree no longer means anything
 * there, because the kernel lends free pool pages to movable memory and takes them back on allocation. If the pool
 * really is full, CREATE_DUMB fails and the buffer goes to the heap as before.
 */
constexpr long BIG_CMA_KB = 384 * 1024;

bool BigCmaPool()
{
    static long total = MeminfoKb("CmaTotal:");
    return total >= BIG_CMA_KB;
}

int CardFd()
{
    static int fd = -1;
    static std::once_flag once;
    std::call_once(once, [] {
        fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            SLOGE("open /dev/dri/card0 failed: %{public}d", errno);
            return;
        }
        /* the first opener of a card becomes DRM master: never keep it, composer_host needs it */
        ioctl(fd, DRM_IOCTL_DROP_MASTER_, 0);
    });
    return fd;
}

/* contiguous scanout buffer: an exynos-drm dumb buffer as a dma-buf. Returns the fd; pitch and size out. */
int ScanoutAllocFd(uint32_t width, uint32_t height, uint32_t bpp, uint32_t *pitch, size_t *size)
{
    int card = CardFd();
    if (card < 0) {
        return -1;
    }
    DrmModeCreateDumb cd = {height, width, bpp, 0, 0, 0, 0};
    if (ioctl(card, DRM_IOCTL_MODE_CREATE_DUMB_, &cd) != 0) {
        SLOGE("CREATE_DUMB %{public}ux%{public}u failed: %{public}d (CMA exhausted?)", width, height, errno);
        return -1;
    }
    DrmPrimeHandle ph = {cd.handle, static_cast<uint32_t>(O_CLOEXEC | O_RDWR), -1};
    int ret = ioctl(card, DRM_IOCTL_PRIME_HANDLE_TO_FD_, &ph);
    DrmModeDestroyDumb dd = {cd.handle};
    ioctl(card, DRM_IOCTL_MODE_DESTROY_DUMB_, &dd); /* the dma-buf keeps the buffer alive */
    if (ret != 0 || ph.fd < 0) {
        SLOGE("PRIME_HANDLE_TO_FD failed: %{public}d", errno);
        return -1;
    }
    *pitch = cd.pitch;
    *size = static_cast<size_t>(cd.size);
    return ph.fd;
}

struct MetaKey {
    dev_t dev;
    ino_t ino;
    bool operator<(const MetaKey &o) const { return dev != o.dev ? dev < o.dev : ino < o.ino; }
};

class D2lBufferVdi : public IDisplayBufferVdi {
public:
    int32_t AllocMem(const AllocInfo &info, BufferHandle *&handle) const override
    {
        FormatInfo fi;
        if (info.width == 0 || info.height == 0 || !GetFormatInfo(info.format, fi)) {
            SLOGE("unsupported alloc %{public}ux%{public}u fmt %{public}u", info.width, info.height, info.format);
            return DISPLAY_NOT_SUPPORT_;
        }
        /* width aligned to 64 px (fine for panfrost and the DECON), height covers all planes */
        uint32_t alignedW = (info.width + 63) & ~63u;
        uint32_t allocH = (info.height * fi.heightNum + fi.heightDen - 1) / fi.heightDen;
        uint32_t pitch = alignedW * fi.bitsPerPixel / 8;
        size_t size = (static_cast<size_t>(pitch) * allocH + 4095) & ~static_cast<size_t>(4095);
        int dmaFd = -1;
        /* only the composer target is scanned out (one DECON plane, everything client-composed) */
        /* render_service's client target is not always flagged MEM_FB: it carries HW_COMPOSER and is full screen.
         * exynos-drm refuses non-contiguous memory for a framebuffer (AddFB2 -> EINVAL), so those go to CMA;
         * smaller composer candidates stay on the heap (everything is client-composed, CMA is only 256 MB).
         * render_service allocates every window's buffers with this same usage, so the pool can still run out: the
         * composer then shows such a frame through a copy into buffers it reserved (hdi_drm_layer.cpp). */
        bool fullScreen = info.width >= PANEL_W && info.height >= PANEL_H;
        int caller = CallerUid(); /* for the trace */
        bool fb = (info.usage & HBM_USE_MEM_FB) != 0;
        bool scanout = fi.bitsPerPixel == 32 && fi.heightNum == fi.heightDen &&
            (fb || ((info.usage & HBM_USE_HW_COMPOSER) != 0 && fullScreen));
        if (scanout && !fb && !BigCmaPool()) {
            long cmaFree = CmaFreeKb();
            if (cmaFree >= 0 && cmaFree < CMA_RESERVE_KB + static_cast<long>(size / 1024)) {
                scanout = false; /* keep the reserve */
            }
        }
        if (scanout) {
            dmaFd = ScanoutAllocFd(alignedW, info.height, 32, &pitch, &size);
            if (dmaFd < 0) {
                SLOGE("no contiguous scanout buffer: the composer cannot show this one");
                KTrace("CMA scanout alloc %ux%u failed, heap fallback (will not display)", info.width, info.height);
                scanout = false;
            }
        }
        if (dmaFd < 0) {
            dmaFd = HeapAllocFd(size);
        }
        if (dmaFd < 0) {
            return DISPLAY_NOMEM_;
        }
        auto *bh = static_cast<BufferHandle *>(calloc(1, sizeof(BufferHandle)));
        if (bh == nullptr) {
            close(dmaFd);
            return DISPLAY_NOMEM_;
        }
        bh->fd = dmaFd;
        bh->width = static_cast<int32_t>(info.width);
        bh->height = static_cast<int32_t>(info.height);
        bh->stride = static_cast<int32_t>(pitch);
        bh->size = static_cast<int32_t>(size);
        bh->format = static_cast<int32_t>(info.format);
        bh->usage = info.usage;
        bh->virAddr = nullptr;
        bh->phyAddr = 0;
        bh->reserveFds = 0;
        bh->reserveInts = 0;
        handle = bh;
        static int traced;
        if (scanout || traced < 40) {
            traced++;
            KTrace("alloc %ux%u fmt %u usage 0x%llx uid %d -> %s fd %d stride %u size %zu", info.width, info.height,
                info.format, (unsigned long long)info.usage, caller, scanout ? "cma" : "heap", dmaFd, pitch, size);
        }
        SLOGI("alloc %{public}ux%{public}u fmt %{public}u usage 0x%{public}llx -> %{public}s fd %{public}d "
            "stride %{public}u size %{public}llu", info.width, info.height, info.format,
            (unsigned long long)info.usage, scanout ? "cma" : "heap", dmaFd, pitch, (unsigned long long)size);
        return DISPLAY_SUCCESS_;
    }

    void FreeMem(const BufferHandle &handle) const override
    {
        auto *bh = const_cast<BufferHandle *>(&handle);
        if (bh->virAddr != nullptr) {
            munmap(bh->virAddr, bh->size);
            bh->virAddr = nullptr;
        }
        if (bh->fd >= 0) {
            close(bh->fd);
        }
        for (uint32_t i = 0; i < bh->reserveFds; i++) {
            if (bh->reserve[i] >= 0) {
                close(bh->reserve[i]);
            }
        }
        free(bh);
    }

    void *Mmap(const BufferHandle &handle) const override
    {
        auto *bh = const_cast<BufferHandle *>(&handle);
        if (bh->virAddr != nullptr) {
            return bh->virAddr;
        }
        void *p = mmap(nullptr, bh->size, PROT_READ | PROT_WRITE, MAP_SHARED, bh->fd, 0);
        if (p == MAP_FAILED) {
            SLOGE("mmap fd %{public}d size %{public}d failed: %{public}d", bh->fd, bh->size, errno);
            return nullptr;
        }
        bh->virAddr = p;
        return p;
    }

    int32_t Unmap(const BufferHandle &handle) const override
    {
        auto *bh = const_cast<BufferHandle *>(&handle);
        if (bh->virAddr == nullptr) {
            return DISPLAY_PARAM_ERR_;
        }
        munmap(bh->virAddr, bh->size);
        bh->virAddr = nullptr;
        return DISPLAY_SUCCESS_;
    }

    int32_t FlushCache(const BufferHandle &handle) const override
    {
        struct dma_buf_sync s = {DMA_BUF_SYNC_END | DMA_BUF_SYNC_RW};
        ioctl(handle.fd, DMA_BUF_IOCTL_SYNC, &s);
        return DISPLAY_SUCCESS_;
    }

    int32_t InvalidateCache(const BufferHandle &handle) const override
    {
        struct dma_buf_sync s = {DMA_BUF_SYNC_START | DMA_BUF_SYNC_RW};
        ioctl(handle.fd, DMA_BUF_IOCTL_SYNC, &s);
        return DISPLAY_SUCCESS_;
    }

    int32_t IsSupportedAlloc(const std::vector<VerifyAllocInfo> &infos, std::vector<bool> &supporteds) const override
    {
        supporteds.clear();
        for (const auto &i : infos) {
            FormatInfo fi;
            supporteds.push_back(GetFormatInfo(i.format, fi));
        }
        return DISPLAY_SUCCESS_;
    }

    int32_t RegisterBuffer(const BufferHandle &handle) override
    {
        return DISPLAY_SUCCESS_;
    }

    /* Metadata is kept per process, keyed by the dma-buf inode. */
    int32_t SetMetadata(const BufferHandle &handle, uint32_t key, const std::vector<uint8_t> &value) override
    {
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return DISPLAY_PARAM_ERR_;
        }
        std::lock_guard<std::mutex> l(mutex_);
        meta_[k][key] = value;
        return DISPLAY_SUCCESS_;
    }

    int32_t GetMetadata(const BufferHandle &handle, uint32_t key, std::vector<uint8_t> &value) override
    {
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return DISPLAY_PARAM_ERR_;
        }
        std::lock_guard<std::mutex> l(mutex_);
        auto it = meta_.find(k);
        if (it == meta_.end() || it->second.find(key) == it->second.end()) {
            return DISPLAY_NOT_SUPPORT_;
        }
        value = it->second[key];
        return DISPLAY_SUCCESS_;
    }

    int32_t ListMetadataKeys(const BufferHandle &handle, std::vector<uint32_t> &keys) override
    {
        keys.clear();
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return DISPLAY_PARAM_ERR_;
        }
        std::lock_guard<std::mutex> l(mutex_);
        auto it = meta_.find(k);
        if (it != meta_.end()) {
            for (auto &kv : it->second) {
                keys.push_back(kv.first);
            }
        }
        return DISPLAY_SUCCESS_;
    }

    int32_t EraseMetadataKey(const BufferHandle &handle, uint32_t key) override
    {
        MetaKey k;
        if (!KeyOf(handle, k)) {
            return DISPLAY_PARAM_ERR_;
        }
        std::lock_guard<std::mutex> l(mutex_);
        auto it = meta_.find(k);
        if (it != meta_.end()) {
            it->second.erase(key);
        }
        return DISPLAY_SUCCESS_;
    }

    int32_t GetImageLayout(const BufferHandle &handle, OHOS::HDI::Display::Buffer::V1_2::ImageLayout &layout) const override
    {
        return DISPLAY_NOT_SUPPORT_;
    }

private:
    static bool KeyOf(const BufferHandle &h, MetaKey &k)
    {
        struct stat st;
        if (h.fd < 0 || fstat(h.fd, &st) != 0) {
            return false;
        }
        k = {st.st_dev, st.st_ino};
        return true;
    }
    std::mutex mutex_;
    std::map<MetaKey, std::map<uint32_t, std::vector<uint8_t>>> meta_;
};
} // namespace

extern "C" IDisplayBufferVdi *CreateDisplayBufferVdi()
{
    SLOGI("dream2lte display buffer VDI (dma-heap, exynos-drm CMA for scanout)");
    return new D2lBufferVdi();
}

extern "C" void DestroyDisplayBufferVdi(IDisplayBufferVdi *vdi)
{
    delete vdi;
}
