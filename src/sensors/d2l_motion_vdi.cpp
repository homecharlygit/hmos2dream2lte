/*
 * Motion VDI for HarmonyOS on the Galaxy S8/S8+: screen rotation from the accelerometer.
 *
 * HarmonyOS does not rotate the screen from the gravity sensor: the display manager subscribes to the "rotation"
 * motion of the msdp motion service, which comes from the motion HDI (on Huawei phones, computed by the sensor hub,
 * /dev/motionhub). This library replaces Huawei's /vendor/lib64/libhdi_motion_impl.z.so. It runs in sensor_host next
 * to the sensor VDI (d2l_sensors_vdi.cpp) and takes the accelerometer from it (d2l_sensors_accel_listen), works out
 * which edge of the phone points up, and reports HDF_MOTION_TYPE_ROTATION with
 *   0 portrait, 1 landscape (top edge to the left), 2 portrait upside down, 3 landscape (top edge to the right)
 * in result, status and data[0].
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "imotion_interface_vdi.h"

using namespace OHOS;
using namespace OHOS::HDI::Motion::V1_1;

/* declared (not pure) in the VDI header without a body */
int32_t IMotionInterfaceVdi::InitMotion()
{
    return HDF_SUCCESS;
}

namespace {
using LogFn = int (*)(int, int, unsigned int, const char *, const char *, ...);
void Log(int level, const char *fmt, ...)
{
    static LogFn fn = reinterpret_cast<LogFn>(-1);
    static int kmsg = -2;
    if (fn == reinterpret_cast<LogFn>(-1)) {
        void *h = dlopen("libhilog.so", RTLD_NOW);
        fn = h ? reinterpret_cast<LogFn>(dlsym(h, "HiLogPrint")) : nullptr;
    }
    if (kmsg == -2) {
        kmsg = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    char buf[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fn) {
        fn(3 /* LOG_CORE */, level, 0xD002516, "D2L_MOTION", "%{public}s", buf);
    }
    if (kmsg >= 0 && level >= 4) {
        char k[340];
        int n = snprintf(k, sizeof(k), "<%d>d2l-motion: %s\n", level >= 6 ? 3 : 6, buf);
        (void)!write(kmsg, k, n > 0 ? n : 0);
    }
}
#define LOGI(...) Log(4, __VA_ARGS__)
#define LOGE(...) Log(6, __VA_ARGS__)

constexpr int32_t MOTION_ROTATION = 4; /* HDF_MOTION_TYPE_ROTATION */
constexpr int32_t ACCEL_PERIOD_MS = 60;
constexpr float G = 9.80665f;
constexpr float MIN_TILT = 0.35f * G;   /* below this the phone lies flat: keep the current rotation */
constexpr float MAX_OFF_AXIS_DEG = 30.f; /* accept a new rotation within +-30 degrees of its axis */
constexpr int64_t SETTLE_NS = 400000000; /* it must hold that long */

using AccelListener = void (*)(void *ctx, const float *xyz, int64_t ts);
using ListenFn = void (*)(AccelListener fn, void *ctx, int32_t periodMs);

class D2lMotion : public IMotionInterfaceVdi {
public:
    ~D2lMotion() override
    {
        Listen(false);
        {
            std::lock_guard<std::mutex> l(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    int32_t InitMotion() override
    {
        LOGI("motion VDI for dream2lte: screen rotation from the accelerometer");
        worker_ = std::thread([this] { Run(); });
        return HDF_SUCCESS;
    }

    int32_t EnableMotion(int32_t motionType) override
    {
        LOGI("enable motion %d", motionType);
        if (motionType != MOTION_ROTATION) {
            return HDF_ERR_NOT_SUPPORT;
        }
        {
            std::lock_guard<std::mutex> l(mu_);
            enabled_ = true;
            reported_ = -1; /* report the current rotation as soon as it is known */
        }
        return Listen(true) ? HDF_SUCCESS : HDF_FAILURE;
    }

    int32_t DisableMotion(int32_t motionType) override
    {
        LOGI("disable motion %d", motionType);
        if (motionType != MOTION_ROTATION) {
            return HDF_ERR_NOT_SUPPORT;
        }
        {
            std::lock_guard<std::mutex> l(mu_);
            enabled_ = false;
        }
        Listen(false);
        return HDF_SUCCESS;
    }

    int32_t RegisterMotionCallback(const sptr<IMotionCallbackVdi> cb) override
    {
        if (cb == nullptr) {
            return HDF_ERR_INVALID_PARAM;
        }
        std::lock_guard<std::mutex> l(mu_);
        if (std::find(cbs_.begin(), cbs_.end(), cb) == cbs_.end()) {
            cbs_.push_back(cb);
        }
        return HDF_SUCCESS;
    }

    int32_t UnregisterMotionCallback(const sptr<IMotionCallbackVdi> cb) override
    {
        std::lock_guard<std::mutex> l(mu_);
        cbs_.erase(std::remove(cbs_.begin(), cbs_.end(), cb), cbs_.end());
        return HDF_SUCCESS;
    }

    int32_t SetMotionConfig(int32_t motionType, const std::vector<uint8_t> &data) override
    {
        (void)motionType;
        (void)data;
        return HDF_SUCCESS;
    }

private:
    bool Listen(bool on)
    {
        if (!listen_) {
            /* the sensor VDI is already loaded in sensor_host; load it otherwise */
            void *h = dlopen("libhdi_sensor_impl.z.so", RTLD_NOW | RTLD_NOLOAD);
            if (!h) {
                h = dlopen("libhdi_sensor_impl.z.so", RTLD_NOW);
            }
            listen_ = h ? reinterpret_cast<ListenFn>(dlsym(h, "d2l_sensors_accel_listen")) : nullptr;
            if (!listen_) {
                LOGE("no accelerometer: d2l_sensors_accel_listen not found (%s)", dlerror());
                return false;
            }
        }
        listen_(on ? OnAccel : nullptr, on ? this : nullptr, ACCEL_PERIOD_MS);
        return true;
    }

    static void OnAccel(void *ctx, const float *a, int64_t ts)
    {
        static_cast<D2lMotion *>(ctx)->Accel(a, ts);
    }

    /* called by the sensor VDI's worker thread: decide, never call back into HarmonyOS here */
    void Accel(const float *a, int64_t ts)
    {
        float x = a[0], y = a[1];
        if (std::sqrt(x * x + y * y) < MIN_TILT) {
            candidate_ = -1;
            return;
        }
        /* angle of "up" in the screen plane: 0 = top edge up, 90 = top edge to the left */
        float deg = std::atan2(x, y) * 180.f / float(M_PI);
        int rot = -1;
        for (int r = 0; r < 4; r++) {
            float axis = r == 0 ? 0.f : r == 1 ? 90.f : r == 2 ? 180.f : -90.f;
            float d = std::fabs(std::remainder(deg - axis, 360.f));
            if (d <= MAX_OFF_AXIS_DEG) {
                rot = r;
            }
        }
        if (rot < 0) {
            candidate_ = -1;
            return;
        }
        if (rot != candidate_) {
            candidate_ = rot;
            since_ = ts;
            return;
        }
        if (ts - since_ < SETTLE_NS) {
            return;
        }
        std::lock_guard<std::mutex> l(mu_);
        if (enabled_ && rot != reported_ && rot != pending_) {
            pending_ = rot;
            cv_.notify_all();
        }
    }

    void Run()
    {
        std::unique_lock<std::mutex> l(mu_);
        while (!stop_) {
            cv_.wait(l, [this] { return stop_ || pending_ >= 0; });
            if (stop_) {
                break;
            }
            int rot = pending_;
            pending_ = -1;
            if (!enabled_ || rot == reported_) {
                continue;
            }
            reported_ = rot;
            auto cbs = cbs_;
            l.unlock();
            HdfMotionEventVdi e;
            e.motion = MOTION_ROTATION;
            e.result = rot;
            e.status = rot;
            e.datalen = 1;
            e.data = {rot};
            LOGI("rotation %d", rot);
            for (auto &cb : cbs) {
                if (cb != nullptr) {
                    cb->OnDataEventVdi(e);
                }
            }
            l.lock();
        }
    }

    std::mutex mu_;
    std::condition_variable cv_;
    std::thread worker_;
    bool stop_ = false;
    bool enabled_ = false;
    int reported_ = -1;
    int pending_ = -1;
    std::vector<sptr<IMotionCallbackVdi>> cbs_;
    ListenFn listen_ = nullptr;
    /* sensor VDI worker thread only */
    int candidate_ = -1;
    int64_t since_ = 0;
};

int32_t CreateVdi(struct HdfVdiBase *base)
{
    if (base == nullptr) {
        return HDF_FAILURE;
    }
    auto *w = reinterpret_cast<WrapperMotionVdi *>(base);
    w->motionModule = new D2lMotion();
    return HDF_SUCCESS;
}

int32_t DestroyVdi(struct HdfVdiBase *base)
{
    if (base == nullptr) {
        return HDF_FAILURE;
    }
    auto *w = reinterpret_cast<WrapperMotionVdi *>(base);
    delete static_cast<D2lMotion *>(w->motionModule);
    w->motionModule = nullptr;
    return HDF_SUCCESS;
}

struct WrapperMotionVdi g_motionVdi = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "motion_service",
        .CreateVdiInstance = CreateVdi,
        .DestoryVdiInstance = DestroyVdi,
    },
    .motionModule = nullptr,
};
} // namespace

extern "C" __attribute__((visibility("default"))) struct HdfVdiBase *hdfVdiDesc =
    reinterpret_cast<struct HdfVdiBase *>(&g_motionVdi);
