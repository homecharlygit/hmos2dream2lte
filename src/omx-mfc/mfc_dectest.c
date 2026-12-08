/* mfc_dectest: decode an H.264/HEVC Annex-B elementary stream on the Exynos MFC (s5p-mfc, stateful V4L2 M2M)
 * and report frames, size and a checksum of the first decoded frame. Proves the kernel/firmware side of
 * hardware decoding before the OMX component is written.
 *   mfc_dectest <file.h264|file.h265> [/dev/video0] [out.nv12]   (out: first frame, NV12)
 * Flow of the mainline s5p-mfc stateful decoder: queue SPS/PPS alone, STREAMON(OUTPUT), poll G_FMT(CAPTURE)
 * until the header is parsed (no initial SOURCE_CHANGE), then one access unit per OUTPUT buffer. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <linux/videodev2.h>

#define NOUT 4
#define MAXCAP 32
#define OUTSZ (2 * 1024 * 1024)

struct plane { void *p; size_t len; };
static int fd;
static struct plane outb[NOUT];
static struct plane capb[MAXCAP][2];
static unsigned ncap;

static int xioctl(unsigned long r, void *a) { int t; do t = ioctl(fd, r, a); while (t < 0 && errno == EINTR); return t; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* split Annex-B stream into NAL units (with start codes) */
static size_t next_nal(const uint8_t *d, size_t n, size_t pos)
{
    for (size_t i = pos + 3; i + 3 < n; i++)
        if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && d[i + 3] == 1)))
            return i;
    return n;
}

static int g_hevc;
static int nal_is_vcl(const uint8_t *d, size_t n, size_t pos)
{
    size_t i = pos + (d[pos + 2] == 1 ? 3 : 4);
    if (i >= n) return 0;
    if (g_hevc) return ((d[i] >> 1) & 0x3f) < 32;
    unsigned t = d[i] & 0x1f;
    return t >= 1 && t <= 5;
}
/* next access unit: leading non-VCL NALs + one VCL NAL (single-slice streams); header=1: non-VCL only */
static size_t next_au(const uint8_t *d, size_t n, size_t pos, int header)
{
    while (pos < n) {
        size_t e = next_nal(d, n, pos);
        if (nal_is_vcl(d, n, pos)) return header ? pos : e;
        pos = e;
    }
    return n;
}

static int queue_out(unsigned idx, const uint8_t *d, size_t len, int last)
{
    struct v4l2_plane pl = {0};
    struct v4l2_buffer b = {0};
    if (len > OUTSZ) len = OUTSZ;
    memcpy(outb[idx].p, d, len);
    b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE; b.memory = V4L2_MEMORY_MMAP; b.index = idx;
    b.m.planes = &pl; b.length = 1; pl.bytesused = len;
    b.timestamp.tv_usec = idx;
    (void)last;
    return xioctl(VIDIOC_QBUF, &b);
}

static int setup_capture(unsigned *w, unsigned *h, unsigned *s0, unsigned *s1)
{
    struct v4l2_format f = {0};
    f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(VIDIOC_G_FMT, &f)) { perror("G_FMT cap"); return -1; }
    *w = f.fmt.pix_mp.width; *h = f.fmt.pix_mp.height;
    *s0 = f.fmt.pix_mp.plane_fmt[0].sizeimage; *s1 = f.fmt.pix_mp.plane_fmt[1].sizeimage;
    char fc[5] = {0}; memcpy(fc, &f.fmt.pix_mp.pixelformat, 4);
    struct v4l2_control c = {.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE};
    xioctl(VIDIOC_G_CTRL, &c);
    printf("capture: %ux%u %s planes=%u sizes=%u/%u bpl=%u min_bufs=%d\n", *w, *h, fc, f.fmt.pix_mp.num_planes,
           *s0, *s1, f.fmt.pix_mp.plane_fmt[0].bytesperline, c.value);
    struct v4l2_requestbuffers rb = {.count = c.value + 2, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP};
    if (rb.count > MAXCAP) rb.count = MAXCAP;
    if (xioctl(VIDIOC_REQBUFS, &rb)) { perror("REQBUFS cap"); return -1; }
    ncap = rb.count;
    for (unsigned i = 0; i < ncap; i++) {
        struct v4l2_plane pl[2] = {{0}};
        struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .index = i, .m.planes = pl, .length = 2};
        if (xioctl(VIDIOC_QUERYBUF, &b)) { perror("QUERYBUF cap"); return -1; }
        for (int p = 0; p < 2; p++) {
            capb[i][p].len = pl[p].length;
            capb[i][p].p = mmap(0, pl[p].length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pl[p].m.mem_offset);
            if (capb[i][p].p == MAP_FAILED) { perror("mmap cap"); return -1; }
        }
        if (xioctl(VIDIOC_QBUF, &b)) { perror("QBUF cap"); return -1; }
    }
    int t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(VIDIOC_STREAMON, &t)) { perror("STREAMON cap"); return -1; }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <stream> [dev] [out.nv12]\n", argv[0]); return 2; }
    const char *dev = argc > 2 ? argv[2] : "/dev/video0";
    int in = open(argv[1], O_RDONLY); struct stat st;
    if (in < 0 || fstat(in, &st)) { perror(argv[1]); return 1; }
    uint8_t *data = malloc(st.st_size); size_t n = read(in, data, st.st_size); close(in);
    int hevc = strstr(argv[1], "265") || strstr(argv[1], "hevc");
    g_hevc = hevc;

    fd = open(dev, O_RDWR | O_NONBLOCK);
    if (fd < 0) { perror(dev); return 1; }
    struct v4l2_capability cap = {0};
    xioctl(VIDIOC_QUERYCAP, &cap);
    printf("driver %s card %s caps 0x%x\n", cap.driver, cap.card, cap.device_caps);

    struct v4l2_format f = {0};
    f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    f.fmt.pix_mp.pixelformat = hevc ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;
    f.fmt.pix_mp.num_planes = 1; f.fmt.pix_mp.plane_fmt[0].sizeimage = OUTSZ;
    if (xioctl(VIDIOC_S_FMT, &f)) { perror("S_FMT out"); return 1; }
    struct v4l2_format cf = {0};
    cf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE; cf.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
    if (xioctl(VIDIOC_S_FMT, &cf)) perror("S_FMT cap NV12M");
    struct v4l2_requestbuffers rb = {.count = NOUT, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP};
    if (xioctl(VIDIOC_REQBUFS, &rb)) { perror("REQBUFS out"); return 1; }
    for (unsigned i = 0; i < NOUT; i++) {
        struct v4l2_plane pl = {0};
        struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP, .index = i, .m.planes = &pl, .length = 1};
        if (xioctl(VIDIOC_QUERYBUF, &b)) { perror("QUERYBUF out"); return 1; }
        outb[i].len = pl.length;
        outb[i].p = mmap(0, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, pl.m.mem_offset);
    }
    struct v4l2_event_subscription sub = {.type = V4L2_EVENT_SOURCE_CHANGE};
    xioctl(VIDIOC_SUBSCRIBE_EVENT, &sub);
    struct v4l2_event_subscription sub2 = {.type = V4L2_EVENT_EOS};
    xioctl(VIDIOC_SUBSCRIBE_EVENT, &sub2);

    size_t pos = 0; unsigned queued = 0;
    unsigned frames = 0, w = 0, h = 0, s0 = 0, s1 = 0; int capon = 0, stopped = 0, done = 0;
    uint32_t sum = 0; double t0 = now(), tfirst = 0;
    unsigned outfree_mask = (1u << NOUT) - 1;
    /* header (SPS/PPS) first, then STREAMON, then wait for the parsed format on CAPTURE */
    size_t he = next_au(data, n, 0, 1);
    if (queue_out(0, data, he, 0)) { perror("QBUF hdr"); return 1; }
    outfree_mask &= ~1u; queued++; pos = he;
    int t = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (xioctl(VIDIOC_STREAMON, &t)) { perror("STREAMON out"); return 1; }
    for (int i = 0; i < 100 && !capon; i++) {
        struct v4l2_format g = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE};
        if (!xioctl(VIDIOC_G_FMT, &g) && g.fmt.pix_mp.width) {
            if (setup_capture(&w, &h, &s0, &s1)) return 1;
            capon = 1;
        } else usleep(10000);
    }
    if (!capon) printf("header not parsed after 1 s (header %zu bytes)\n", he);
    while (!done) {
        /* feed NAL units: MFC wants one frame (or SPS/PPS) per buffer; keep SPS+PPS+IDR together is fine too */
        while (outfree_mask && pos < n) {
            size_t e = next_au(data, n, pos, 0);
            unsigned idx = __builtin_ctz(outfree_mask);
            if (queue_out(idx, data + pos, e - pos, 0)) { perror("QBUF out"); return 1; }
            outfree_mask &= ~(1u << idx); queued++; pos = e;
        }
        if (pos >= n && !stopped && outfree_mask == (1u << NOUT) - 1) {
            struct v4l2_decoder_cmd dc = {.cmd = V4L2_DEC_CMD_STOP};
            if (xioctl(VIDIOC_DECODER_CMD, &dc)) perror("DECODER_CMD stop");
            stopped = 1;
        }
        struct pollfd p = {.fd = fd, .events = POLLIN | POLLOUT | POLLPRI};
        int r = poll(&p, 1, 2000);
        if (r <= 0) { printf("timeout (frames %u, queued %u, pos %zu/%zu)\n", frames, queued, pos, n); break; }
        if (p.revents & POLLPRI) {
            struct v4l2_event ev;
            while (!xioctl(VIDIOC_DQEVENT, &ev)) {
                if (ev.type == V4L2_EVENT_SOURCE_CHANGE && !capon) {
                    if (setup_capture(&w, &h, &s0, &s1)) return 1;
                    capon = 1;
                } else if (ev.type == V4L2_EVENT_EOS) {
                    printf("EOS event\n");
                }
            }
        }
        if (p.revents & POLLOUT) {
            struct v4l2_plane pl = {0};
            struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_MMAP, .m.planes = &pl, .length = 1};
            while (!xioctl(VIDIOC_DQBUF, &b)) outfree_mask |= 1u << b.index;
        }
        if (capon && (p.revents & POLLIN)) {
            struct v4l2_plane pl[2] = {{0}};
            struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .m.planes = pl, .length = 2};
            while (!xioctl(VIDIOC_DQBUF, &b)) {
                if (pl[0].bytesused) {
                    if (!frames) {
                        tfirst = now() - t0;
                        const uint8_t *y = capb[b.index][0].p;
                        for (unsigned i = 0; i < pl[0].bytesused; i++) sum = sum * 31 + y[i];
                        if (argc > 3) {
                            FILE *o = fopen(argv[3], "wb");
                            /* plain NV12 (sizeimage carries 64 bytes of padding after the luma plane) */
                            if (o) { fwrite(capb[b.index][0].p, 1, (size_t)w * h, o);
                                     fwrite(capb[b.index][1].p, 1, (size_t)w * h / 2, o); fclose(o); }
                        }
                    }
                    frames++;
                }
                if (b.flags & V4L2_BUF_FLAG_LAST) { done = 1; break; }
                b.m.planes = pl; b.length = 2;
                xioctl(VIDIOC_QBUF, &b);
                memset(pl, 0, sizeof(pl));
            }
        }
    }
    double el = now() - t0;
    printf("decoded %u frames %ux%u in %.2fs (%.1f fps), first frame after %.0f ms, Y checksum %08x\n",
           frames, w, h, el, frames / (el > 0 ? el : 1), tfirst * 1000, sum);
    return frames ? 0 : 1;
}
