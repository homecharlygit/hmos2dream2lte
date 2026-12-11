/*
 * Copyright (c) 2021-2023 Huawei Device Co., Ltd.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "hdi_drm_layer.h"
#include <mutex>
#include <vector>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <cstring>
#include <linux/dma-buf.h>
#include <cinttypes>
#include <cerrno>
#include "display_log.h"
#include "drm_device.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {
DrmGemBuffer::DrmGemBuffer(int drmFd, HdiLayerBuffer &hdl, int acquireFence) : mDrmFd(drmFd), mAcquireFence(acquireFence)
{
    DISPLAY_LOGD();
    Init(mDrmFd, hdl);
}

/*
 * sweet: render_service cycles through the same 3-4 buffers. Importing every
 * frame (PRIME import + AddFB2, RmFB + GEM close two frames later) costs time
 * on the commit path, so framebuffers are cached by dma-buf identity and only
 * released when the cache is full.
 */
namespace {
struct FbCacheEntry {
    uint64_t ino;
    uint32_t w, h, stride, fmt;
    uint32_t gem, fb;
    int refs;
    uint64_t lastUse;
};
std::mutex g_fbCacheLock;
std::vector<FbCacheEntry> g_fbCache;
uint64_t g_fbUse;
constexpr size_t FB_CACHE_MAX = 8;

void ReleaseEntry(int drmFd, const FbCacheEntry &e)
{
    drmModeRmFB(drmFd, e.fb);
    struct drm_gem_close gemClose = { 0 };
    gemClose.handle = e.gem;
    drmIoctl(drmFd, DRM_IOCTL_GEM_CLOSE, &gemClose);
}

/* add a framebuffer to the cache, dropping the least recently used idle one when it is full; false if all are busy */
bool CacheInsert(int drmFd, const FbCacheEntry &entry)
{
    if (g_fbCache.size() >= FB_CACHE_MAX) {
        size_t victim = g_fbCache.size();
        for (size_t i = 0; i < g_fbCache.size(); i++) {
            if (g_fbCache[i].refs == 0 && (victim == g_fbCache.size() ||
                g_fbCache[i].lastUse < g_fbCache[victim].lastUse)) {
                victim = i;
            }
        }
        if (victim == g_fbCache.size()) {
            return false; /* everything busy: this one stays uncached */
        }
        if (g_fbCache[victim].gem != entry.gem) {
            ReleaseEntry(drmFd, g_fbCache[victim]);
        } else {
            drmModeRmFB(drmFd, g_fbCache[victim].fb);
        }
        g_fbCache.erase(g_fbCache.begin() + victim);
    }
    g_fbCache.push_back(entry);
    return true;
}

/*
 * dream2lte: fallback for buffers the DECON cannot scan out. The allocator puts full-screen composer buffers in the
 * 256 MB CMA pool (the DECON has no IOMMU), but render_service allocates every full-screen window with the same usage,
 * so the pool can run out; render_service's target then lands in the system heap and AddFB2 fails with EINVAL (the
 * panel froze on that frame). Two contiguous buffers are reserved at the first frame, while CMA is still free, and
 * such a frame is copied into the one not on screen.
 */
struct FallbackFb {
    uint32_t gem = 0, fb = 0, pitch = 0, w = 0, h = 0, fmt = 0;
    uint64_t size = 0;
    uint8_t *map = nullptr;
};
constexpr int FALLBACK_COUNT = 2;
constexpr uint32_t FALLBACK_W = 1440;
constexpr uint32_t FALLBACK_H = 2960;
FallbackFb g_fallback[FALLBACK_COUNT];
bool g_fallbackTried;
int g_fallbackNext;

void ReserveFallback(int drmFd)
{
    if (g_fallbackTried) {
        return;
    }
    g_fallbackTried = true;
    for (auto &f : g_fallback) {
        struct drm_mode_create_dumb cd = {};
        cd.width = FALLBACK_W;
        cd.height = FALLBACK_H;
        cd.bpp = 32;
        if (drmIoctl(drmFd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) != 0) {
            DISPLAY_LOGE("fallback: CREATE_DUMB failed errno %{public}d", errno);
            return;
        }
        struct drm_mode_map_dumb md = {};
        md.handle = cd.handle;
        if (drmIoctl(drmFd, DRM_IOCTL_MODE_MAP_DUMB, &md) != 0) {
            DISPLAY_LOGE("fallback: MAP_DUMB failed errno %{public}d", errno);
            return;
        }
        void *m = mmap(nullptr, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, drmFd, md.offset);
        if (m == MAP_FAILED) {
            DISPLAY_LOGE("fallback: mmap failed errno %{public}d", errno);
            return;
        }
        f.gem = cd.handle;
        f.pitch = cd.pitch;
        f.size = cd.size;
        f.map = static_cast<uint8_t *>(m);
    }
    DISPLAY_LOGI("fallback: %{public}d contiguous scanout buffers reserved", FALLBACK_COUNT);
}

/* copy a non-contiguous frame into the next reserved buffer; returns its fb id or 0 */
uint32_t CopyToFallback(int drmFd, HdiLayerBuffer &hdl, uint32_t drmFormat, int acquireFence)
{
    uint32_t w = static_cast<uint32_t>(hdl.GetWight());
    uint32_t h = static_cast<uint32_t>(hdl.GetHeight());
    uint32_t stride = static_cast<uint32_t>(hdl.GetStride());
    if (w == 0 || h == 0 || w > FALLBACK_W || h > FALLBACK_H || stride < w * 4) {
        return 0;
    }
    FallbackFb &f = g_fallback[g_fallbackNext];
    if (f.map == nullptr) {
        return 0;
    }
    g_fallbackNext = (g_fallbackNext + 1) % FALLBACK_COUNT;
    if (f.fb == 0 || f.w != w || f.h != h || f.fmt != drmFormat) {
        if (f.fb != 0) {
            drmModeRmFB(drmFd, f.fb);
            f.fb = 0;
        }
        uint32_t handles[4] = { f.gem }, pitches[4] = { f.pitch }, offsets[4] = { 0 };
        if (drmModeAddFB2(drmFd, w, h, drmFormat, handles, pitches, offsets, &f.fb, 0) != 0) {
            DISPLAY_LOGE("fallback: AddFB2 failed errno %{public}d", errno);
            f.fb = 0;
            return 0;
        }
        f.w = w;
        f.h = h;
        f.fmt = drmFormat;
    }
    if (acquireFence >= 0) { /* the CPU reads it: wait until render_service's GPU work is done */
        struct pollfd pfd = { acquireFence, POLLIN, 0 };
        (void)poll(&pfd, 1, 200);
    }
    size_t len = static_cast<size_t>(stride) * h;
    void *src = mmap(nullptr, len, PROT_READ, MAP_SHARED, hdl.GetFb(), 0);
    if (src == MAP_FAILED) {
        DISPLAY_LOGE("fallback: mmap source failed errno %{public}d", errno);
        return 0;
    }
    struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
    ioctl(hdl.GetFb(), DMA_BUF_IOCTL_SYNC, &sync);
    const uint8_t *s = static_cast<const uint8_t *>(src);
    size_t row = static_cast<size_t>(w) * 4;
    if (stride == f.pitch) {
        memcpy(f.map, s, len);
    } else {
        for (uint32_t y = 0; y < h; y++) {
            memcpy(f.map + static_cast<size_t>(y) * f.pitch, s + static_cast<size_t>(y) * stride, row);
        }
    }
    sync.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ;
    ioctl(hdl.GetFb(), DMA_BUF_IOCTL_SYNC, &sync);
    munmap(src, len);
    static int logged;
    if (logged++ < 5) {
        DISPLAY_LOGE("fallback: frame %{public}ux%{public}u is not contiguous, shown through a copy", w, h);
    }
    return f.fb;
}
} // namespace

uint32_t HmosAodCopyFrame(int drmFd, HdiLayerBuffer &hdl, uint32_t drmFormat, uint8_t **map, uint32_t *pitch)
{
    std::lock_guard<std::mutex> lock(g_fbCacheLock);
    ReserveFallback(drmFd);
    int used = g_fallbackNext;
    uint32_t fb = CopyToFallback(drmFd, hdl, drmFormat, -1);
    if (fb == 0) {
        return 0;
    }
    *map = g_fallback[used].map;
    *pitch = g_fallback[used].pitch;
    return fb;
}

void DrmGemBuffer::Init(int drmFd, HdiLayerBuffer &hdl)
{
    int ret;
    const int MAX_COUNT = 4;
    uint32_t pitches[MAX_COUNT] = {0};
    uint32_t gemHandles[MAX_COUNT] = {0};
    uint32_t offsets[MAX_COUNT] = {0};
    DISPLAY_CHK_RETURN_NOT_VALUE((drmFd < 0), DISPLAY_LOGE("can not init drmfd %{public}d", drmFd));
    mDrmFormat = DrmDevice::ConvertToDrmFormat(static_cast<PixelFormat>(hdl.GetFormat()));
    struct stat st;
    uint64_t ino = (fstat(hdl.GetFb(), &st) == 0) ? (uint64_t)st.st_ino : 0;

    std::lock_guard<std::mutex> lock(g_fbCacheLock);
    ReserveFallback(drmFd);
    if (ino != 0) {
        for (auto &e : g_fbCache) {
            if (e.ino == ino && e.w == (uint32_t)hdl.GetWight() && e.h == (uint32_t)hdl.GetHeight() &&
                e.stride == (uint32_t)hdl.GetStride() && e.fmt == mDrmFormat) {
                e.refs++;
                e.lastUse = ++g_fbUse;
                mGemHandle = e.gem;
                mFdId = e.fb;
                mCached = true;
                return;
            }
        }
    }
    ret = drmPrimeFDToHandle(drmFd, hdl.GetFb(), &mGemHandle);
    DISPLAY_CHK_RETURN_NOT_VALUE((ret != 0), DISPLAY_LOGE("can not get handle errno %{public}d", errno));

    pitches[0] = hdl.GetStride();
    gemHandles[0] = mGemHandle;
    offsets[0] = 0;
    ret = drmModeAddFB2(drmFd, hdl.GetWight(), hdl.GetHeight(), mDrmFormat, gemHandles, pitches, offsets, &mFdId, 0);
    if (ret != 0 && errno == EINVAL) {
        /* not physically contiguous (CMA ran out): show it through a reserved buffer */
        mFdId = CopyToFallback(drmFd, hdl, mDrmFormat, mAcquireFence);
        if (mFdId != 0) {
            mFallback = true;
            return;
        }
    }
    DISPLAY_CHK_RETURN_NOT_VALUE((ret != 0), DISPLAY_LOGE("can not add fb errno %{public}d", errno));
    if (ino == 0) {
        return;
    }
    mCached = CacheInsert(drmFd, FbCacheEntry { ino, (uint32_t)hdl.GetWight(), (uint32_t)hdl.GetHeight(),
        (uint32_t)hdl.GetStride(), mDrmFormat, mGemHandle, mFdId, 1, ++g_fbUse });
}

/*
 * dream2lte: can this buffer be scanned out as it is (physically contiguous, so AddFB2 takes it)? Asked before each
 * frame for render_service's display buffer (direct scanout, hdi_drm_composition.cpp). The answer is kept per
 * dma-buf: a good one stays in the framebuffer cache, ready for DrmGemBuffer, a refused one in a short list.
 */
bool HmosScanoutOk(int drmFd, HdiLayerBuffer &hdl)
{
    static std::vector<uint64_t> refused;
    struct stat st;
    if (drmFd < 0 || fstat(hdl.GetFb(), &st) != 0) {
        return false;
    }
    uint64_t ino = (uint64_t)st.st_ino;
    uint32_t fmt = DrmDevice::ConvertToDrmFormat(static_cast<PixelFormat>(hdl.GetFormat()));
    uint32_t w = (uint32_t)hdl.GetWight(), h = (uint32_t)hdl.GetHeight(), stride = (uint32_t)hdl.GetStride();
    std::lock_guard<std::mutex> lock(g_fbCacheLock);
    for (auto &e : g_fbCache) {
        if (e.ino == ino && e.w == w && e.h == h && e.stride == stride && e.fmt == fmt) {
            return true;
        }
    }
    for (auto r : refused) {
        if (r == ino) {
            return false;
        }
    }
    uint32_t gem = 0, fb = 0;
    if (drmPrimeFDToHandle(drmFd, hdl.GetFb(), &gem) != 0) {
        return false;
    }
    uint32_t handles[4] = { gem }, pitches[4] = { stride }, offsets[4] = { 0 };
    if (drmModeAddFB2(drmFd, w, h, fmt, handles, pitches, offsets, &fb, 0) != 0) {
        bool shared = false; /* the same GEM handle may belong to a cached framebuffer */
        for (auto &e : g_fbCache) {
            shared = shared || e.gem == gem;
        }
        if (!shared) {
            struct drm_gem_close gemClose = { 0 };
            gemClose.handle = gem;
            drmIoctl(drmFd, DRM_IOCTL_GEM_CLOSE, &gemClose);
        }
        if (refused.size() >= 16) {
            refused.erase(refused.begin());
        }
        refused.push_back(ino);
        return false;
    }
    if (!CacheInsert(drmFd, FbCacheEntry { ino, w, h, stride, fmt, gem, fb, 0, ++g_fbUse })) {
        drmModeRmFB(drmFd, fb); /* cache full of busy entries: DrmGemBuffer will import it again */
    }
    return true;
}

DrmGemBuffer::~DrmGemBuffer()
{
    DISPLAY_LOGD();
    if (mCached) {
        std::lock_guard<std::mutex> lock(g_fbCacheLock);
        for (auto &e : g_fbCache) {
            if (e.fb == mFdId) {
                e.refs--;
                break;
            }
        }
        return;
    }
    if (mFallback) {
        mFdId = 0; /* the reserved framebuffer stays; only the imported handle goes */
    }
    if (mFdId) {
        if (drmModeRmFB(mDrmFd, mFdId)) {
            DISPLAY_LOGE("can not free fdid %{public}d errno %{public}d", mFdId, errno);
        }
    }

    if (mGemHandle) {
        struct drm_gem_close gemClose = { 0 };
        gemClose.handle = mGemHandle;
        if (drmIoctl(mDrmFd, DRM_IOCTL_GEM_CLOSE, &gemClose)) {
            DISPLAY_LOGD("can not free gem handle %{public}d errno : %{public}d", mGemHandle, errno);
        }
    }
}

bool DrmGemBuffer::IsValid()
{
    DISPLAY_LOGD();
    return (mGemHandle != INVALID_DRM_ID) && (mFdId != INVALID_DRM_ID);
}

DrmGemBuffer *HdiDrmLayer::GetGemBuffer()
{
    DISPLAY_LOGD();
    std::unique_ptr<DrmGemBuffer> ptr = std::make_unique<DrmGemBuffer>(DrmDevice::GetDrmFd(), *GetCurrentBuffer(),
        GetAcquireFenceFd());
    mLastBuffer = std::move(mCurrentBuffer);
    mCurrentBuffer = std::move(ptr);
    return mCurrentBuffer.get();
}
} // namespace OHOS
} // namespace HDI
} // namespace DISPLAY
