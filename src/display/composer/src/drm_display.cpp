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

#include <cstdarg>
#include "drm_display.h"
#include <vector>
#include <string>
#include <cerrno>
#include <memory>
#include <sys/ioctl.h>
#include <dlfcn.h>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "idisplay_buffer_vdi.h"
using OHOS::HDI::Display::Buffer::V1_0::IDisplayBufferVdi;
extern "C" IDisplayBufferVdi* CreateDisplayBufferVdi();
#include "display_log.h"
#include "drm_device.h"
#include "drm_vsync_worker.h"
#include "hdi_drm_composition.h"
#include "hdi_gfx_composition.h"
#include "idisplay_buffer_vdi.h"

#include <atomic>
#include <thread>
#include <poll.h>
#include <sys/mman.h>
#include <linux/dma-buf.h>
#include "../../../aod/aod_display.h"
namespace OHOS {
namespace HDI {
namespace DISPLAY {
extern std::atomic<bool> g_hmosDisplayOff;
/* display power events also go to the kernel log: hilog flow control
 * drops composer lines when the system is busy */
static void HmosKlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void HmosKlog(const char *fmt, ...)
{
    char buf[200];
    int n = snprintf(buf, sizeof(buf), "<14>");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - n - 1, fmt, ap);
    va_end(ap);
    if (n > static_cast<int>(sizeof(buf)) - 2) {
        n = sizeof(buf) - 2;
    }
    buf[n++] = '\n';
    int fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        write(fd, buf, n);
        close(fd);
    }
    DISPLAY_LOGI("%{public}s", buf + 4);
}
static uint32_t g_hmosSavedLevel = 0;
extern std::atomic<int> g_hmosVirtualMode;
extern std::atomic<uint32_t> g_hmosPanelHz;
}
}

namespace HDI {
namespace DISPLAY {
using namespace OHOS::HDI::Display::Buffer::V1_0;
DrmDisplay::DrmDisplay(std::shared_ptr<DrmConnector> connector, std::shared_ptr<DrmCrtc> crtc,
    std::shared_ptr<DrmDevice> drmDevice)
    : mDrmDevice(drmDevice), mConnector(connector), mCrtc(crtc)
{}

DrmDisplay::~DrmDisplay()
{
    if (mCrtc != nullptr) {
        mCrtc->UnBindDisplay(GetId());
    }
}

int32_t DrmDisplay::Init()
{
    int ret;
    DISPLAY_CHK_RETURN((mCrtc == nullptr), DISPLAY_FAILURE, DISPLAY_LOGE("crtc is null"));
    DISPLAY_CHK_RETURN((mConnector == nullptr), DISPLAY_FAILURE, DISPLAY_LOGE("connector is null"));
    DISPLAY_CHK_RETURN((mDrmDevice == nullptr), DISPLAY_FAILURE, DISPLAY_LOGE("drmDevice is null"));

    ret = HdiDisplay::Init();
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("init failed"));
    auto preComp = std::make_unique<HdiGfxComposition>();
    DISPLAY_CHK_RETURN((preComp == nullptr), DISPLAY_FAILURE,
        DISPLAY_LOGE("can not new HdiGfxComposition errno %{public}d", errno));
    ret = preComp->Init();
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("can not init HdiGfxComposition"));

    auto postComp = std::make_unique<HdiDrmComposition>(mConnector, mCrtc, mDrmDevice);
    DISPLAY_CHK_RETURN((postComp == nullptr), DISPLAY_FAILURE,
        DISPLAY_LOGE("can not new HdiDrmComposition errno %{public}d", errno));
    ret = postComp->Init();
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("can not init HdiDrmComposition"));
    mComposer = std::make_unique<HdiComposer>(std::move(preComp), std::move(postComp));
    ret = mCrtc->BindToDisplay(GetId());
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("bind crtc failed"));

    ret = ChosePreferenceMode();
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("choose preference mode fialed"));
    return DISPLAY_SUCCESS;
}

int32_t DrmDisplay::GetDisplayCapability(DisplayCapability *info)
{
    mConnector->GetDisplayCap(*info);
    return DISPLAY_SUCCESS;
}

/*
 * sweet: the panel exposes one DRM mode (1080x2400@120).  The HarmonyOS frame
 * rate manager (HGM) wants to drop to 60 Hz when idle or when the screen goes
 * off; when that switch fails its vsync model stays at 60 Hz while the
 * hardware vsync keeps arriving every 8.3 ms, every period is rejected
 * ("UpdatePeriodLocked: update period failed") and apps stop getting frames.
 * So offer a second, virtual 60 Hz mode (id 1): the panel stays at 120 Hz and
 * the vsync worker hands out every other vblank.
 */
int32_t DrmDisplay::GetDisplaySupportedModes(uint32_t *num, DisplayModeInfo *modes)
{
    uint32_t n = 0;
    mConnector->GetDisplaySupportedModes(&n, nullptr);
    /* the real modes, also when the caller only asks for the count: the virtual mode exists only for a
     * single 120 Hz mode (sweet). dream2lte's panel has one 60 Hz mode and gets no virtual one. */
    std::vector<DisplayModeInfo> real(n);
    if (n > 0) {
        mConnector->GetDisplaySupportedModes(&n, real.data());
        g_hmosPanelHz.store(real[0].freshRate > 0 ? static_cast<uint32_t>(real[0].freshRate) : 60);
    }
    bool addVirtual60 = (n == 1 && real[0].freshRate == 120);
    if (modes != nullptr) {
        for (uint32_t i = 0; i < n; i++) {
            modes[i] = real[i];
        }
        if (addVirtual60) {
            modes[1] = real[0];
            modes[1].id = 1;
            modes[1].freshRate = 60;
        }
    }
    *num = addVirtual60 ? 2 : n;
    return DISPLAY_SUCCESS;
}

int32_t DrmDisplay::GetDisplayMode(uint32_t *modeId)
{
    DISPLAY_CHK_RETURN((modeId == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("the in modeId is nullptr"));
    /* sweet: the panel runs its only mode (1080x2400@120) from boot; before
     * anyone sets a mode report it instead of -1, otherwise render_service
     * assumes 60 Hz and its vsync model rejects the real 8.3 ms period
     * ("UpdatePeriodLocked: update period failed"), freezing app frames */
    (void)mCrtc;
    *modeId = static_cast<uint32_t>(g_hmosVirtualMode.load());
    return DISPLAY_SUCCESS;
}

int32_t DrmDisplay::SetDisplayMode(uint32_t modeId)
{
    if (modeId == 1) {
        g_hmosVirtualMode.store(1); /* virtual 60 Hz: same scanout, half the vsyncs */
        DISPLAY_LOGI("display mode 1 (60 Hz, virtual)");
        return DISPLAY_SUCCESS;
    }
    int32_t ret = mCrtc->SetActivieMode(modeId);
    if (ret == DISPLAY_SUCCESS) {
        g_hmosVirtualMode.store(static_cast<int>(modeId));
        DISPLAY_LOGI("display mode %{public}u", modeId);
    }
    return ret;
}

int32_t DrmDisplay::GetDisplayPowerStatus(DispPowerStatus *status)
{
    DISPLAY_CHK_RETURN((status == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("status is nullptr"));
    *status = mPowerStatus;
    return DISPLAY_SUCCESS;
}

/*
 * dream2lte AOD clock: while the panel is kept on for the always-on screen, aod_emu signals /dev/aod_display at every
 * minute boundary (it has woken the phone for it) and the digits are redrawn over the frame (aod_clock.cpp).
 */
namespace {
std::atomic<bool> g_aodClockRun{false};
std::thread g_aodClockThread;

struct AodMap {
    int fd = -1;
    void *p = MAP_FAILED;
    size_t len = 0;
    bool Get(int dev, uint32_t index)
    {
        aod_disp_fb_req req = {};
        req.index = index;
        if (ioctl(dev, AOD_DISP_GET_FB, &req) != 0) {
            return false;
        }
        fd = req.fd;
        len = req.len;
        p = mmap(nullptr, len, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            return false;
        }
        struct dma_buf_sync sync = { DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ };
        ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
        return true;
    }
    ~AodMap()
    {
        if (p != MAP_FAILED) {
            struct dma_buf_sync sync = { DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ };
            ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync);
            munmap(p, len);
        }
        if (fd >= 0) {
            close(fd);
        }
    }
};

void AodClockLoop(HdiDrmComposition *comp)
{
    int dev = open("/dev/aod_display", O_RDWR | O_CLOEXEC);
    if (dev < 0) {
        HmosKlog("composer: aod clock: /dev/aod_display: errno %d", errno);
        return;
    }
    HmosKlog("composer: aod clock running");
    while (g_aodClockRun.load()) {
        struct pollfd p = { dev, POLLIN, 0 };
        if (poll(&p, 1, 500) <= 0 || !(p.revents & POLLIN)) {
            continue;
        }
        aod_disp_info info = {};
        if (ioctl(dev, AOD_DISP_INFO, &info) == 0 && info.active && g_aodClockRun.load() && comp != nullptr) {
            AodMap font, wall;
            bool ok = font.Get(dev, AOD_FB_FONT) && wall.Get(dev, AOD_FB_WALLPAPER) &&
                comp->AodShowClock(info, static_cast<const uint8_t *>(font.p), font.len,
                    static_cast<const uint8_t *>(wall.p), wall.len);
            HmosKlog("composer: aod clock %02u:%02u %s", info.hour, info.minute, ok ? "shown" : "failed");
        }
        ioctl(dev, AOD_DISP_DONE);
    }
    close(dev);
    HmosKlog("composer: aod clock stopped");
}

void AodClockStart(HdiDrmComposition *comp)
{
    if (g_aodClockRun.exchange(true)) {
        return;
    }
    if (g_aodClockThread.joinable()) {
        g_aodClockThread.join();
    }
    g_aodClockThread = std::thread(AodClockLoop, comp);
}

void AodClockStop()
{
    if (!g_aodClockRun.exchange(false)) {
        return;
    }
    if (g_aodClockThread.joinable()) {
        g_aodClockThread.join();
    }
}
} // namespace

int32_t DrmDisplay::SetDisplayPowerStatus(DispPowerStatus status)
{
    static int32_t fb_fd  = -1;
    int32_t err = -1;
    const uint32_t FBIOBLANK = 0x4611; /* arg: 0 or vesa level + 1 */
    const uint32_t FB_BLANK_UNBLANK = 0;  /* screen: unblanked, hsync: on,  vsync: on */
    const uint32_t FB_BLANK_POWERDOWN = 4; /* screen: blanked,   hsync: off, vsync: off */

    DISPLAY_LOGD("SetDisplayPowerStatus power state %{public}u", status);
    if (fb_fd < 0) {
        fb_fd = open("/dev/graphics/fb0", O_RDWR);
        if (fb_fd < 0) {
            /* msm drm (sweet) has no fbdev node. Switching the CRTC off and on
             * again from here left the panel lit but frozen after the first
             * screen-off (the CRTC/plane state did not come back). Keep the
             * pipeline running and only blank the OLED: backlight 0, no
             * commits, quiet vsync. When the system suspends, the msm DRM
             * driver powers the panel down itself and restores it on resume. */
            /* 4 = OFF_FAKE, 5 = PRE_ON, 6 = PRE_OFF (display composer 1.2) */
            uint32_t st = static_cast<uint32_t>(status);
            bool off = (status == POWER_STATUS_OFF || status == POWER_STATUS_STANDBY ||
                status == POWER_STATUS_SUSPEND || st == 4);
            HmosKlog("composer: SetDisplayPowerStatus %u (was %u, panel %s)", st,
                static_cast<uint32_t>(mPowerStatus), g_hmosDisplayOff.load() ? "off" : "on");
            if (!off && status != POWER_STATUS_ON) {
                /* PRE_ON / PRE_OFF and unknown hints: keep the current state */
                return DISPLAY_SUCCESS;
            }
            if (off) {
                uint32_t cur = 0;
                mConnector->GetBrightness(cur);
                if (cur != 0 && !g_hmosDisplayOff.load()) {
                    g_hmosSavedLevel = cur;
                }
                if (GetDrmComposition() != nullptr) {
                    GetDrmComposition()->BlankScreen();
                }
                g_hmosDisplayOff.store(true);
                mConnector->SetBrightness(0);
            } else {
                g_hmosDisplayOff.store(false);
                uint32_t cur = 0;
                mConnector->GetBrightness(cur);
                if (cur == 0 && g_hmosSavedLevel != 0) {
                    mConnector->SetBrightness(g_hmosSavedLevel);
                }
            }
            mPowerStatus = status;
            DISPLAY_LOGI("power state %{public}u (panel %{public}s)", status, off ? "blanked" : "on");
            return DISPLAY_SUCCESS;
        }
    }
    /*
     * AOD (dream2lte). HarmonyOS draws the always-on screen itself, then sends OFF and suspends: on Huawei phones a
     * display co-processor keeps showing it (aod_service hands it over through /dev/aod, which this phone lacks).
     * Here the panel's own frame memory does that job: while aod_service runs (it is started for AOD), OFF leaves
     * the panel on with the last frame, and exynos-drm keep_on_suspend leaves the display path running through the
     * suspend. Without aod_service, OFF blanks as before.
     */
    static const char *keepPath = "/sys/module/exynosdrm/parameters/keep_on_suspend";
    static bool blanked = false;
    auto keepOn = [](bool on) {
        int k = open(keepPath, O_WRONLY | O_CLOEXEC);
        if (k >= 0) {
            if (write(k, on ? "Y" : "N", 1) < 0) {
            }
            close(k);
        }
    };
    /* /proc hides other users' processes from composer_host: ask init instead. Every service has a public
     * startup.service.ctl.<name>.pid parameter, 0 when it is not running. */
    auto aodRunning = []() {
        using GetParamFn = int (*)(const char *, const char *, char *, unsigned int);
        static GetParamFn getParam = nullptr;
        static bool looked = false;
        if (!looked) {
            looked = true;
            void *h = dlopen("libbegetutil.z.so", RTLD_NOW);
            getParam = h ? reinterpret_cast<GetParamFn>(dlsym(h, "GetParameter")) : nullptr;
            if (getParam == nullptr) {
                HmosKlog("composer: GetParameter not found, AOD detection off");
            }
        }
        if (getParam == nullptr) {
            return false;
        }
        char pid[16] = {0};
        int n = getParam("startup.service.ctl.aod_service.pid", "0", pid, sizeof(pid));
        HmosKlog("composer: aod_service pid param: %d \"%s\"", n, pid);
        return n > 0 && pid[0] >= '1' && pid[0] <= '9';
    };
    uint32_t st = static_cast<uint32_t>(status);
    bool off = (status == POWER_STATUS_OFF || status == POWER_STATUS_STANDBY || status == POWER_STATUS_SUSPEND);
    if (off) {
        if (aodRunning()) {
            keepOn(true);
            err = 0;
            AodClockStart(GetDrmComposition());
            HmosKlog("composer: SetDisplayPowerStatus %u (was %u): AOD, panel kept on", st,
                static_cast<uint32_t>(mPowerStatus));
        } else {
            AodClockStop();
            keepOn(false);
            err = ioctl(fb_fd, FBIOBLANK, FB_BLANK_POWERDOWN);
            blanked = err >= 0;
            HmosKlog("composer: SetDisplayPowerStatus %u (was %u): blank", st, static_cast<uint32_t>(mPowerStatus));
        }
    } else if (status == POWER_STATUS_ON) {
        AodClockStop();
        keepOn(false);
        err = 0;
        /* an fbdev unblank re-commits the fbdev client's own mode set: only when the panel really was blanked */
        if (blanked) {
            err = ioctl(fb_fd, FBIOBLANK, FB_BLANK_UNBLANK);
            blanked = !(err >= 0);
        }
        HmosKlog("composer: SetDisplayPowerStatus %u (was %u)", st, static_cast<uint32_t>(mPowerStatus));
    } else {
        /* OFF_FAKE, PRE_ON, PRE_OFF and newer hints: keep the current state */
        HmosKlog("composer: SetDisplayPowerStatus %u (was %u): ignored", st, static_cast<uint32_t>(mPowerStatus));
        return DISPLAY_SUCCESS;
    }
    if (err >= 0) {
        mPowerStatus = status;
    }
    if (err < 0) {
        DISPLAY_LOGE("ioctl fb0 failed\n");
        return DISPLAY_FAILURE;
    }

    return DISPLAY_SUCCESS;
}

int32_t DrmDisplay::ConvertToHdiPowerState(uint32_t drmPowerState, DispPowerStatus &hdiPowerState)
{
    int32_t ret = DISPLAY_SUCCESS;
    switch (drmPowerState) {
        case DRM_MODE_DPMS_OFF:
            hdiPowerState = POWER_STATUS_OFF;
            break;
        case DRM_MODE_DPMS_ON:
            hdiPowerState = POWER_STATUS_ON;
            break;
        case DRM_MODE_DPMS_STANDBY:
            hdiPowerState = POWER_STATUS_STANDBY;
            break;
        case DRM_MODE_DPMS_SUSPEND:
            hdiPowerState = POWER_STATUS_SUSPEND;
            break;
        default:
            hdiPowerState = POWER_STATUS_BUTT;
            ret = DISPLAY_FAILURE;
            break;
    }
    DISPLAY_LOGD("hdi power state %{public}u", hdiPowerState);
    return ret;
}

int32_t DrmDisplay::ConvertToDrmPowerState(DispPowerStatus hdiPowerState, uint32_t &drmPowerState)
{
    int32_t ret = DISPLAY_SUCCESS;
    switch (hdiPowerState) {
        case POWER_STATUS_OFF:
            drmPowerState = DRM_MODE_DPMS_OFF;
            break;
        case POWER_STATUS_ON:
            drmPowerState = DRM_MODE_DPMS_ON;
            break;
        case POWER_STATUS_STANDBY:
            drmPowerState = DRM_MODE_DPMS_STANDBY;
            break;
        case POWER_STATUS_SUSPEND:
            drmPowerState = DRM_MODE_DPMS_SUSPEND;
            break;
        default:
            ret = DISPLAY_FAILURE;
            break;
    }
    return ret;
}

std::unique_ptr<HdiLayer> DrmDisplay::CreateHdiLayer(LayerType type)
{
    DISPLAY_LOGD();
    return std::make_unique<HdiDrmLayer>(type);
}

int32_t DrmDisplay::WaitForVBlank(uint64_t *ns)
{
    int ret;
    constexpr uint64_t nPerS = 1000000000;
    constexpr uint64_t nPerUS = 1000;
    drmVBlank vbl = {
        .request.type = DRM_VBLANK_RELATIVE,
        .request.sequence = 0,
        .request.signal = 0,
    };
    DISPLAY_CHK_RETURN((ns == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("in ns is nullptr"));
    ret = drmWaitVBlank(mDrmDevice->GetDrmFd(), &vbl);
    DISPLAY_CHK_RETURN((ret != 0), DISPLAY_FAILURE, DISPLAY_LOGE("wait vblank failed errno %{public}d", errno));
    *ns = static_cast<uint64_t>(vbl.reply.tval_sec * nPerS + vbl.reply.tval_usec * nPerUS);
    return DISPLAY_SUCCESS;
}

bool DrmDisplay::IsConnected()
{
    DISPLAY_LOGD("conneted %{public}d", mConnector->IsConnected());
    return mConnector->IsConnected();
}

int32_t DrmDisplay::PushFirstFrame()
{
    std::shared_ptr<IDisplayBufferVdi> hdiImpl(CreateDisplayBufferVdi());
    int ret = DISPLAY_SUCCESS;
    DrmMode mode;
    ret = mConnector->GetModeFromId(mCrtc->GetActiveModeId(), mode);
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE,
        DISPLAY_LOGE("can not get the mode from id %{public}d", mCrtc->GetActiveModeId()));
    const AllocInfo info = {
        .width = mode.GetModeInfoPtr()->hdisplay,
        .height = mode.GetModeInfoPtr()->vdisplay,
        .usage = HBM_USE_MEM_DMA | HBM_USE_CPU_READ | HBM_USE_CPU_WRITE,
        .format = PIXEL_FMT_BGRA_8888
    };

    BufferHandle *buffer = nullptr;
    ret = hdiImpl->AllocMem(info, buffer);
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("can not alloc memory"));
    mClientLayer->SetLayerBuffer(buffer, -1);

    std::vector<HdiLayer *> layers;
    HdiDrmComposition *drmComp = static_cast<HdiDrmComposition *>(mComposer->GetPostCompostion());
    drmComp->SetLayers(layers, *mClientLayer);
    drmComp->Apply(true);
    return DISPLAY_SUCCESS;
}

HdiDrmComposition *DrmDisplay::GetDrmComposition()
{
    if (mComposer == nullptr) {
        return nullptr;
    }
    return static_cast<HdiDrmComposition *>(mComposer->GetPostCompostion());
}

int32_t DrmDisplay::ChosePreferenceMode()
{
    int32_t ret;
    int32_t modeId = mConnector->GetPreferenceId();
    if (modeId == INVALID_MODE_ID) {
        uint32_t num = 0;
        ret = GetDisplaySupportedModes(&num, nullptr);
        DISPLAY_CHK_RETURN((num == 0) && (ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("can not get modes"));
        modeId = 0;
    }
    ret = SetDisplayMode(modeId);
    // Push first frame to the drm, for that the vblank must init all the componet.
    DISPLAY_CHK_RETURN((ret != DISPLAY_SUCCESS), DISPLAY_FAILURE, DISPLAY_LOGE("set display mode failed"));
    return PushFirstFrame();
}

int32_t DrmDisplay::RegDisplayVBlankCallback(VBlankCallback cb, void *data)
{
    (void)data;
    std::shared_ptr<VsyncCallBack> vsyncCb = std::make_shared<VsyncCallBack>(cb, data, mCrtc->GetPipe());
    DrmVsyncWorker::GetInstance().ReqesterVBlankCb(vsyncCb);
    return DISPLAY_SUCCESS;
}

int32_t DrmDisplay::SetDisplayVsyncEnabled(bool enabled)
{
    DISPLAY_LOGD("enable %{public}d", enabled);
    DrmVsyncWorker::GetInstance().EnableVsync(enabled);
    return DISPLAY_SUCCESS;
}

int32_t DrmDisplay::GetDisplayBacklight(uint32_t *value)
{
    DISPLAY_CHK_RETURN((value == nullptr), DISPLAY_NULL_PTR, DISPLAY_LOGE("value is nullptr"));
    return mConnector->GetBrightness(*value);
}

int32_t DrmDisplay::SetDisplayBacklight(uint32_t value)
{
    if (g_hmosDisplayOff.load()) {
        /* panel is off: powermgr may still animate the brightness (dim /
         * off transition, light sensor). Remember the level for the wake-up
         * but keep the OLED dark. */
        if (value != 0) {
            g_hmosSavedLevel = value;
        }
        HmosKlog("composer: backlight %u held (panel off)", value);
        return DISPLAY_SUCCESS;
    }
    static uint32_t lastLogged = 1;
    if ((value == 0) != (lastLogged == 0)) {
        HmosKlog("composer: backlight %u", value);
    }
    lastLogged = value;
    return mConnector->SetBrightness(value);
}
} // namespace OHOS
} // namespace HDI
} // namespace DISPLAY
