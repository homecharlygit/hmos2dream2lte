/* vdec_ndk_test: decode an H.264/HEVC Annex-B file through av_codec_service (the NDK OH_VideoDecoder API, buffer
 * mode), the path an app takes. Picks the hardware decoder (HCodec -> codec_host -> libOMX_Core) or, with "sw",
 * the software one; prints frames, size, fps and a checksum of the first frame, optionally dumps it (NV12).
 *   vdec_ndk_test <file.h264|file.h265> [hw|sw] [out.nv12]
 * The NDK libraries are not in the build sysroot: everything is resolved with dlopen/dlsym. */
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct OH_AVCodec OH_AVCodec;
typedef struct OH_AVFormat OH_AVFormat;
typedef struct OH_AVBuffer OH_AVBuffer;
typedef struct OH_AVCapability OH_AVCapability;
typedef struct OH_AVSource OH_AVSource;
typedef struct OH_AVDemuxer OH_AVDemuxer;
typedef struct {
    int64_t pts;
    int32_t size;
    int32_t offset;
    uint32_t flags;
} OH_AVCodecBufferAttr;
typedef struct {
    void (*onError)(OH_AVCodec *, int32_t, void *);
    void (*onStreamChanged)(OH_AVCodec *, OH_AVFormat *, void *);
    void (*onNeedInputBuffer)(OH_AVCodec *, uint32_t, OH_AVBuffer *, void *);
    void (*onNewOutputBuffer)(OH_AVCodec *, uint32_t, OH_AVBuffer *, void *);
} OH_AVCodecCallback;
enum { FLAG_EOS = 1, FLAG_SYNC = 2, FLAG_CODEC_DATA = 8 };
enum { HARDWARE = 0, SOFTWARE = 1 };

static OH_AVCodec *(*CreateByName)(const char *);
static int (*RegisterCallback)(OH_AVCodec *, OH_AVCodecCallback, void *);
static int (*Configure)(OH_AVCodec *, OH_AVFormat *);
static int (*Prepare)(OH_AVCodec *);
static int (*Start)(OH_AVCodec *);
static int (*Stop)(OH_AVCodec *);
static int (*Destroy)(OH_AVCodec *);
static int (*PushInputBuffer)(OH_AVCodec *, uint32_t);
static int (*FreeOutputBuffer)(OH_AVCodec *, uint32_t);
static OH_AVFormat *(*GetOutputDescription)(OH_AVCodec *);
static OH_AVFormat *(*FormatCreate)(void);
static int (*FormatSetInt)(OH_AVFormat *, const char *, int32_t);
static int (*FormatGetInt)(OH_AVFormat *, const char *, int32_t *);
static void (*FormatDestroy)(OH_AVFormat *);
static uint8_t *(*BufGetAddr)(OH_AVBuffer *);
static int32_t (*BufGetCapacity)(OH_AVBuffer *);
static int (*BufSetAttr)(OH_AVBuffer *, const OH_AVCodecBufferAttr *);
static int (*BufGetAttr)(OH_AVBuffer *, OH_AVCodecBufferAttr *);
static OH_AVCapability *(*GetCapabilityByCategory)(const char *, int, int);
static const char *(*CapGetName)(OH_AVCapability *);
static OH_AVSource *(*SourceCreateWithFD)(int32_t, int64_t, int64_t);
static OH_AVFormat *(*SourceGetSourceFormat)(OH_AVSource *);
static OH_AVFormat *(*SourceGetTrackFormat)(OH_AVSource *, uint32_t);
static OH_AVDemuxer *(*DemuxerCreate)(OH_AVSource *);
static int (*DemuxerSelectTrack)(OH_AVDemuxer *, uint32_t);
static int (*DemuxerReadSampleBuffer)(OH_AVDemuxer *, uint32_t, OH_AVBuffer *);
static int (*FormatGetString)(OH_AVFormat *, const char *, const char **);

static void *sym(void *lib, const char *name)
{
    void *p = dlsym(lib, name);
    if (!p) { fprintf(stderr, "missing %s\n", name); exit(1); }
    return p;
}

static void load(void)
{
    void *vdec = dlopen("libnative_media_vdec.so", RTLD_NOW);
    void *core = dlopen("libnative_media_core.so", RTLD_NOW);
    void *base = dlopen("libnative_media_codecbase.so", RTLD_NOW);
    if (!vdec || !core || !base) { fprintf(stderr, "dlopen: %s\n", dlerror()); exit(1); }
    CreateByName = sym(vdec, "OH_VideoDecoder_CreateByName");
    RegisterCallback = sym(vdec, "OH_VideoDecoder_RegisterCallback");
    Configure = sym(vdec, "OH_VideoDecoder_Configure");
    Prepare = sym(vdec, "OH_VideoDecoder_Prepare");
    Start = sym(vdec, "OH_VideoDecoder_Start");
    Stop = sym(vdec, "OH_VideoDecoder_Stop");
    Destroy = sym(vdec, "OH_VideoDecoder_Destroy");
    PushInputBuffer = sym(vdec, "OH_VideoDecoder_PushInputBuffer");
    FreeOutputBuffer = sym(vdec, "OH_VideoDecoder_FreeOutputBuffer");
    GetOutputDescription = sym(vdec, "OH_VideoDecoder_GetOutputDescription");
    FormatCreate = sym(core, "OH_AVFormat_Create");
    FormatSetInt = sym(core, "OH_AVFormat_SetIntValue");
    FormatGetInt = sym(core, "OH_AVFormat_GetIntValue");
    FormatDestroy = sym(core, "OH_AVFormat_Destroy");
    BufGetAddr = sym(core, "OH_AVBuffer_GetAddr");
    BufGetCapacity = sym(core, "OH_AVBuffer_GetCapacity");
    BufSetAttr = sym(core, "OH_AVBuffer_SetBufferAttr");
    BufGetAttr = sym(core, "OH_AVBuffer_GetBufferAttr");
    GetCapabilityByCategory = sym(base, "OH_AVCodec_GetCapabilityByCategory");
    CapGetName = sym(base, "OH_AVCapability_GetName");
    FormatGetString = sym(core, "OH_AVFormat_GetStringValue");
    void *src = dlopen("libnative_media_avsource.so", RTLD_NOW);
    void *dmx = dlopen("libnative_media_avdemuxer.so", RTLD_NOW);
    if (src && dmx) {
        SourceCreateWithFD = sym(src, "OH_AVSource_CreateWithFD");
        SourceGetSourceFormat = sym(src, "OH_AVSource_GetSourceFormat");
        SourceGetTrackFormat = sym(src, "OH_AVSource_GetTrackFormat");
        DemuxerCreate = sym(dmx, "OH_AVDemuxer_CreateWithSource");
        DemuxerSelectTrack = sym(dmx, "OH_AVDemuxer_SelectTrackByID");
        DemuxerReadSampleBuffer = sym(dmx, "OH_AVDemuxer_ReadSampleBuffer");
    }
}

/* ---- Annex-B access units ---- */
static uint8_t *g_data;
static size_t g_len, g_pos;
static int g_hevc;

static size_t next_nal(size_t pos)
{
    for (size_t i = pos + 3; i + 3 <= g_len; i++)
        if (g_data[i] == 0 && g_data[i + 1] == 0 && (g_data[i + 2] == 1 || (i + 3 < g_len && g_data[i + 2] == 0 && g_data[i + 3] == 1)))
            return i;
    return g_len;
}
static int nal_vcl(size_t pos)
{
    size_t i = pos;
    while (i < g_len && g_data[i] == 0) i++;
    i++;
    if (i >= g_len) return 0;
    if (g_hevc) return ((g_data[i] >> 1) & 0x3f) < 32;
    unsigned t = g_data[i] & 0x1f;
    return t >= 1 && t <= 5;
}
/* non-VCL NALs + one VCL NAL (single-slice streams) */
static size_t next_au(size_t pos)
{
    while (pos < g_len) {
        size_t e = next_nal(pos);
        if (nal_vcl(pos)) return e;
        pos = e;
    }
    return g_len;
}

/* ---- callbacks ---- */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_done, g_err;
static unsigned g_frames, g_in;
static int64_t g_pts;
static double g_t0, g_tfirst;
static uint32_t g_sum;
static const char *g_dump;
static int32_t g_w, g_h, g_stride, g_slice;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void on_error(OH_AVCodec *c, int32_t e, void *u)
{
    (void)c; (void)u;
    fprintf(stderr, "codec error %d\n", e);
    pthread_mutex_lock(&g_mu); g_err = e; g_done = 1; pthread_cond_signal(&g_cv); pthread_mutex_unlock(&g_mu);
}
static void read_format(OH_AVFormat *f)
{
    FormatGetInt(f, "width", &g_w);
    FormatGetInt(f, "height", &g_h);
    FormatGetInt(f, "stride", &g_stride);
    FormatGetInt(f, "slice_height", &g_slice);
}
static void on_stream_changed(OH_AVCodec *c, OH_AVFormat *f, void *u)
{
    (void)c; (void)u;
    read_format(f);
    printf("stream changed: %dx%d stride %d slice %d\n", g_w, g_h, g_stride, g_slice);
}
static OH_AVDemuxer *g_dmx;
static int32_t g_track = -1;
static void on_need_input(OH_AVCodec *c, uint32_t idx, OH_AVBuffer *b, void *u)
{
    (void)u;
    OH_AVCodecBufferAttr a = {0};
    if (g_dmx) { /* mp4: samples straight from the system demuxer, as the player does */
        if (DemuxerReadSampleBuffer(g_dmx, (uint32_t)g_track, b) != 0) {
            a.flags = FLAG_EOS;
            BufSetAttr(b, &a);
        } else {
            BufGetAttr(b, &a);
            if (g_in < 3) {
                const uint8_t *p = BufGetAddr(b) + a.offset;
                printf("sample %u: %d bytes flags 0x%x:", g_in, a.size, a.flags);
                for (int i = 0; i < 12 && i < a.size; i++) printf(" %02x", p[i]);
                printf("\n");
            }
            if (!(a.flags & FLAG_EOS)) g_in++;
        }
        PushInputBuffer(c, idx);
        return;
    }
    if (g_pos >= g_len) {
        a.flags = FLAG_EOS;
    } else {
        size_t e = next_au(g_pos);
        size_t n = e - g_pos;
        int32_t cap = BufGetCapacity(b);
        if ((int32_t)n > cap) { fprintf(stderr, "AU %zu > buffer %d\n", n, cap); n = cap; }
        memcpy(BufGetAddr(b), g_data + g_pos, n);
        a.size = (int32_t)n;
        a.pts = g_pts;
        g_pts += 33333;
        g_pos = e;
        g_in++;
    }
    BufSetAttr(b, &a);
    PushInputBuffer(c, idx);
}
static void on_new_output(OH_AVCodec *c, uint32_t idx, OH_AVBuffer *b, void *u)
{
    (void)u;
    OH_AVCodecBufferAttr a = {0};
    BufGetAttr(b, &a);
    if (a.size > 0) {
        if (!g_frames) {
            g_tfirst = now() - g_t0;
            OH_AVFormat *f = GetOutputDescription(c);
            if (f) { read_format(f); FormatDestroy(f); }
            const uint8_t *p = BufGetAddr(b) + a.offset;
            for (int32_t i = 0; i < a.size; i++) g_sum = g_sum * 31 + p[i];
            printf("first frame: %d bytes, %dx%d stride %d slice %d, pts %lld\n", a.size, g_w, g_h, g_stride,
                   g_slice, (long long)a.pts);
            if (g_dump) {
                FILE *o = fopen(g_dump, "wb");
                int32_t st = g_stride > 0 ? g_stride : g_w, sl = g_slice > 0 ? g_slice : g_h;
                if (o) {
                    for (int r = 0; r < g_h; r++) fwrite(p + (size_t)r * st, 1, g_w, o);
                    for (int r = 0; r < g_h / 2; r++) fwrite(p + (size_t)st * sl + (size_t)r * st, 1, g_w, o);
                    fclose(o);
                }
            }
        }
        g_frames++;
    }
    FreeOutputBuffer(c, idx);
    if (a.flags & FLAG_EOS) {
        pthread_mutex_lock(&g_mu); g_done = 1; pthread_cond_signal(&g_cv); pthread_mutex_unlock(&g_mu);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: %s <stream> [hw|sw] [out.nv12]\n", argv[0]); return 2; }
    FILE *in = fopen(argv[1], "rb");
    struct stat st;
    if (!in || stat(argv[1], &st)) { perror(argv[1]); return 1; }
    g_hevc = strstr(argv[1], "265") || strstr(argv[1], "hevc") || strstr(argv[1], "HEVC");
    int mp4 = strstr(argv[1], ".mp4") != NULL;
    if (!mp4) { g_data = malloc(st.st_size); g_len = fread(g_data, 1, st.st_size, in); }
    fclose(in);
    int sw = argc > 2 && !strcmp(argv[2], "sw");
    g_dump = argc > 3 ? argv[3] : NULL;
    load();
    OH_AVFormat *trackFmt = NULL;
    if (mp4) {
        if (!SourceCreateWithFD) { fprintf(stderr, "no demuxer libraries\n"); return 1; }
        int fd = open(argv[1], O_RDONLY);
        OH_AVSource *s = SourceCreateWithFD(fd, 0, st.st_size);
        if (!s) { fprintf(stderr, "AVSource failed\n"); return 1; }
        OH_AVFormat *sf = SourceGetSourceFormat(s);
        int32_t n = 0;
        FormatGetInt(sf, "track_count", &n);
        for (int32_t i = 0; i < n && g_track < 0; i++) {
            OH_AVFormat *tf = SourceGetTrackFormat(s, (uint32_t)i);
            const char *m = NULL;
            if (tf && FormatGetString(tf, "codec_mime", &m) && m && !strncmp(m, "video/", 6)) {
                g_track = i;
                trackFmt = tf;
                g_hevc = strstr(m, "hevc") != NULL;
                printf("track %d: %s\n", i, m);
            }
        }
        if (g_track < 0) { fprintf(stderr, "no video track\n"); return 1; }
        g_dmx = DemuxerCreate(s);
        if (!g_dmx || DemuxerSelectTrack(g_dmx, (uint32_t)g_track)) { fprintf(stderr, "demuxer failed\n"); return 1; }
    }

    const char *mime = g_hevc ? "video/hevc" : "video/avc";
    OH_AVCapability *cap = GetCapabilityByCategory(mime, 0, sw ? SOFTWARE : HARDWARE);
    const char *name = cap ? CapGetName(cap) : NULL;
    if (!name) { fprintf(stderr, "no %s decoder for %s\n", sw ? "software" : "hardware", mime); return 1; }
    printf("decoder: %s\n", name);
    OH_AVCodec *c = CreateByName(name);
    if (!c) { fprintf(stderr, "CreateByName failed\n"); return 1; }
    OH_AVCodecCallback cb = { on_error, on_stream_changed, on_need_input, on_new_output };
    if (RegisterCallback(c, cb, NULL)) { fprintf(stderr, "RegisterCallback failed\n"); return 1; }
    OH_AVFormat *f = trackFmt ? trackFmt : FormatCreate();
    if (!trackFmt) {
        FormatSetInt(f, "width", 1920);
        FormatSetInt(f, "height", 1080);
    }
    FormatSetInt(f, "pixel_format", 2); /* AV_PIXEL_FORMAT_NV12 */
    int r = Configure(c, f);
    FormatDestroy(f);
    if (r) { fprintf(stderr, "Configure failed %d\n", r); return 1; }
    if ((r = Prepare(c))) { fprintf(stderr, "Prepare failed %d\n", r); return 1; }
    g_t0 = now();
    if ((r = Start(c))) { fprintf(stderr, "Start failed %d\n", r); return 1; }

    pthread_mutex_lock(&g_mu);
    while (!g_done) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 10;
        if (pthread_cond_timedwait(&g_cv, &g_mu, &ts)) { printf("timeout\n"); break; }
    }
    pthread_mutex_unlock(&g_mu);
    double el = now() - g_t0;
    printf("decoded %u frames (%u access units in) %dx%d in %.2fs (%.1f fps), first after %.0f ms, checksum %08x%s\n",
           g_frames, g_in, g_w, g_h, el, g_frames / (el > 0 ? el : 1), g_tfirst * 1000, g_sum,
           g_err ? " (error)" : "");
    Stop(c);
    Destroy(c);
    return g_frames ? 0 : 1;
}
