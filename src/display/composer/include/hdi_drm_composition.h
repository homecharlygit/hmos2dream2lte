/*
 * Copyright (c) 2021 Huawei Device Co., Ltd.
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

#ifndef HDI_DRM_COMPOSITION_H
#define HDI_DRM_COMPOSITION_H
#include <mutex>
#include <vector>
#include <memory>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include "drm_device.h"
#include "hdi_composer.h"
#include "hdi_device_common.h"
#include "hdi_drm_layer.h"

struct aod_disp_info;

namespace OHOS {
namespace HDI {
namespace DISPLAY {
class AtomicReqPtr {
public:
    explicit AtomicReqPtr(drmModeAtomicReqPtr ptr) : mPtr(ptr) {}
    virtual ~AtomicReqPtr()
    {
        if (mPtr != nullptr)
            drmModeAtomicFree(mPtr);
    }
    drmModeAtomicReqPtr Get() const
    {
        return mPtr;
    }

private:
    drmModeAtomicReqPtr mPtr;
};

class HdiDrmComposition : public HdiComposition {
public:
    HdiDrmComposition(const std::shared_ptr<DrmConnector> &connector,
                                      const std::shared_ptr<DrmCrtc> &crtc,
                                      const std::shared_ptr<DrmDevice> &drmDevice);
    ~HdiDrmComposition() override {}
    int32_t Init() override;
    int32_t SetLayers(std::vector<HdiLayer *> &layers, HdiLayer &clientLayer) override;
    int32_t Apply(bool modeSet) override;
    int32_t ApplyLocked(bool modeSet);
    void DiagnoseCommit(uint32_t fbId, int w, int h);
    int32_t CommitMinimal(uint64_t *outFence);
    void BlankScreen();
    /* dream2lte AOD: redraw the clock digits over the frame on the panel (aod_display.h); false if not shown */
    bool AodShowClock(const struct aod_disp_info &info, const uint8_t *font, size_t fontLen, const uint8_t *wallpaper,
        size_t wallpaperLen);
    bool AddOverlayPlane(drmModeAtomicReqPtr pset, uint32_t fb, int w, int h);
    int32_t AddRelight(drmModeAtomicReqPtr pset, std::unique_ptr<DrmModeBlock> &block);
    void VerboseKeepAlive();
    int32_t UpdateMode(std::unique_ptr<DrmModeBlock> &modeBlock);

private:
    int32_t ApplyPlane(HdiDrmLayer &layer, HdiLayer &hlayer, DrmPlane &drmPlane, drmModeAtomicReqPtr pset);
    int32_t SetSrcProperty(DrmPlane &drmPlane, drmModeAtomicReqPtr pset, int32_t bufferW, int32_t bufferH);
    int32_t SetCrtcProperty(DrmPlane &drmPlane, drmModeAtomicReqPtr pset, int32_t bufferW, int32_t bufferH);
    int32_t RemoveUnusePlane(drmModeAtomicReqPtr pset);
    int32_t FindPlaneAndApply(drmModeAtomicReqPtr pset);
    /* show one full-screen framebuffer on our plane alone (mApplyMutex held) */
    int CommitSingleFbLocked(uint32_t fb, int w, int h);
    std::shared_ptr<DrmDevice> mDrmDevice;
    std::shared_ptr<DrmConnector> mConnector;
    std::shared_ptr<DrmCrtc> mCrtc;
    std::vector<std::shared_ptr<DrmPlane>> mPrimPlanes;
    std::vector<std::shared_ptr<DrmPlane>> mOverlayPlanes;
    std::vector<std::shared_ptr<DrmPlane>> mPlanes;
    std::mutex mApplyMutex;
    int64_t mLastApplyMs = 0;
    uint32_t mLastPlaneFb = 0;
    bool mKeepAliveStarted = false;
    /* this frame scans out render_service's own buffer (HmosDirectLayer), not the client target */
    bool mDirect = false;
    HdiLayer *mClient = nullptr;
};
} // OHOS
} // HDI
} // DISPLAY

#endif // HDI_DRM_COMPOSITION_H
