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

#include "hdi_device_interface.h"
#include <vector>
#include "display_log.h"
#include "drm_device.h"

namespace OHOS {
namespace HDI {
namespace DISPLAY {
std::vector<std::shared_ptr<HdiDeviceInterface>> HdiDeviceInterface::DiscoveryDevice()
{
    DISPLAY_LOGD();
    std::vector<std::shared_ptr<HdiDeviceInterface>> devices;
    /* dream2lte mainline: exynos-drm (DECON-F) on /dev/dri/card0 */
    std::shared_ptr<HdiDeviceInterface> device = DrmDevice::Create();
    if (device->Init() == DISPLAY_SUCCESS) {
        DISPLAY_LOGD("DRM device init success");
        devices.push_back(std::move(device));
    } else {
        DISPLAY_LOGE("DRM device init failed");
    }
    return devices;
}
}
}
}
