/*
 * Sensor VDI for HarmonyOS on the Galaxy S8/S8+ (dream2lte/dreamlte, Exynos 8895).
 *
 * The sensors sit behind the Broadcom BCM4774 sensor hub. bcm4774.ko (src/sensorhub) and Broadcom's lhd boot the
 * hub; this library speaks Samsung's SSP protocol to it through /dev/bbd_shmd:
 *
 *   AP -> hub: a 9-byte header {u8 cmd; u16 length; u16 options; u32 data}. For a command with a payload the hub
 *              answers with an AP2HUB_WRITE frame carrying the same options, then the AP writes the payload.
 *   hub -> AP: frames {u16 options; u16 length} + data (for AP2HUB_READ and HUB2AP_WRITE). HUB2AP_WRITE data is a
 *              list of messages: 0x37 = sensor data (type, values, u64 hub timestamp), 0x03 = hub log text.
 *
 * The hub can be reset by lhd at any time (crash, ESW:NOTREADY): a worker thread follows
 * /sys/class/bbd/bbd_control/mcu_ready, sets the hub up again and re-adds the sensors HarmonyOS has enabled.
 *
 * The HarmonyOS sensor host (libsensor_interface_service_2.1.z.so) loads this file as
 * /vendor/lib64/libhdi_sensor_impl.z.so (VDI, OpenHarmony 5.1 ABI, same interface as src/sensors/vdi).
 *
 * d2l_sensors_accel_listen() lets the motion VDI (d2l_motion_vdi.cpp, same sensor_host process) receive the
 * accelerometer for screen rotation; the hub accelerometer then stays on while a listener is set.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "isensor_interface_vdi.h"

using namespace OHOS;
using namespace OHOS::HDI::Sensor::V1_1;

namespace {
/* ------------------------------------------------------------------ log */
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
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fn) {
        fn(3 /* LOG_CORE */, level, 0xD002516, "D2L_SENSORS", "%{public}s", buf);
    }
    if (kmsg >= 0 && level >= 4) {
        char k[440];
        int n = snprintf(k, sizeof(k), "<%d>d2l-sensors: %s\n", level >= 6 ? 3 : 6, buf);
        (void)!write(kmsg, k, n > 0 ? n : 0);
    }
}
#define LOGD(...) Log(3, __VA_ARGS__)
#define LOGI(...) Log(4, __VA_ARGS__)
#define LOGE(...) Log(6, __VA_ARGS__)

int64_t BootNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int64_t MonoMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------ SSP protocol */
enum { AP2HUB_READ = 0, AP2HUB_WRITE, HUB2AP_WRITE, AP2HUB_READY };
constexpr uint8_t MSG2SSP_AP_WHOAMI = 0x0f;
constexpr uint8_t MSG2SSP_AP_SENSOR_FORMATION = 0xf1;
constexpr uint8_t MSG2SSP_AP_SENSOR_SCANNING = 0xf4;
constexpr uint8_t MSG2SSP_INST_BYPASS_SENSOR_ADD = 0xa1;
constexpr uint8_t MSG2SSP_INST_BYPASS_SENSOR_REMOVE = 0xa2;
constexpr uint8_t MSG2AP_INST_BYPASS_DATA = 0x37;
constexpr uint8_t MSG2AP_INST_DEBUG_DATA = 0x03;
constexpr uint8_t MSG2AP_INST_SENSOR_INIT_DONE = 0x0a;
constexpr uint8_t DEVICE_ID = 0x55;
constexpr const char *SHMD = "/dev/bbd_shmd";
constexpr const char *MCU_READY = "/sys/class/bbd/bbd_control/mcu_ready";

/* hub sensor types (Samsung sensor_list.h) and their value bytes in a 0x37 message */
constexpr int HUB_ACCEL = 0, HUB_PROXIMITY = 7, HUB_LIGHT = 9;
int HubValueSize(int type)
{
    switch (type) {
        case 0: return 6;     /* accelerometer: s16 x, y, z, 4096 per g */
        case 1: return 12;    /* gyroscope */
        case 2: return 12;    /* magnetometer, uncalibrated */
        case 3: return 6;     /* magnetometer, raw */
        case 4: return 8;     /* magnetometer */
        case 5: return 6;     /* pressure */
        case 7: return 3;     /* proximity: u8 detect, u16 adc */
        case 9: return 18;    /* light: u32 lux, s32 cct, u16 r, g, b, w, u8 atime, again */
        case 10: return 2;    /* proximity, raw */
        default: return -1;
    }
}

constexpr float GRAVITY = 9.80665f;
constexpr float ACCEL_LSB_PER_G = 4096.f;
constexpr float PROX_FAR_CM = 5.f;

enum Kind { CONTINUOUS, ON_CHANGE, VIRTUAL_GRAVITY };
struct SensorDef {
    int32_t type;        /* HarmonyOS sensor type id */
    const char *name;
    int hubType;         /* -1: computed here */
    Kind kind;
    int floats;
    float maxRange;
    float resolution;
    float power;
};

const SensorDef SENSORS[] = {
    {1, "accelerometer", HUB_ACCEL, CONTINUOUS, 3, 8 * GRAVITY, GRAVITY / ACCEL_LSB_PER_G, 0.15f},
    {5, "ambient_light", HUB_LIGHT, ON_CHANGE, 3, 60000.f, 1.f, 0.1f},
    {12, "proximity", HUB_PROXIMITY, ON_CHANGE, 1, PROX_FAR_CM, PROX_FAR_CM, 0.75f},
    {257, "gravity", -1, VIRTUAL_GRAVITY, 3, 2 * GRAVITY, GRAVITY / ACCEL_LSB_PER_G, 0.15f},
};

constexpr int32_t DEFAULT_PERIOD_MS = 20;
constexpr int32_t ON_CHANGE_PERIOD_MS = 200;
constexpr int32_t MIN_PERIOD_MS = 5;

/* accelerometer listener of the motion VDI (any thread; read by the worker) */
using AccelListener = void (*)(void *ctx, const float *xyz, int64_t ts);
std::mutex g_listenMu;
AccelListener g_listener = nullptr;
void *g_listenerCtx = nullptr;
int32_t g_listenerPeriodMs = 0;
std::atomic<bool> g_listenDirty{false};

struct Stream {
    const SensorDef *def = nullptr;
    bool enabled = false;            /* asked by HarmonyOS */
    int32_t periodMs = DEFAULT_PERIOD_MS;
};

/* what the hub is running, per hub sensor type */
struct HubSensor {
    bool on = false;
    int32_t periodMs = 0;
};

class D2lSensors : public ISensorInterfaceVdi {
public:
    D2lSensors()
    {
        for (const auto &d : SENSORS) {
            streams_[d.type].def = &d;
            if (d.kind == ON_CHANGE) {
                streams_[d.type].periodMs = ON_CHANGE_PERIOD_MS;
            }
        }
    }
    ~D2lSensors() override
    {
        stop_ = true;
        if (worker_.joinable()) {
            worker_.join();
        }
        CloseHub();
    }

    int32_t Init() override
    {
        LOGI("sensor VDI for dream2lte (BCM4774 sensor hub, SSP over %s)", SHMD);
        worker_ = std::thread([this] { Run(); });
        return HDF_SUCCESS;
    }

    int32_t GetAllSensorInfo(std::vector<HdfSensorInformationVdi> &info) override
    {
        for (const auto &d : SENSORS) {
            HdfSensorInformationVdi i;
            i.sensorName = d.name;
            i.vendorName = "Broadcom BCM4774 sensor hub (hmos2dream2lte)";
            i.firmwareVersion = "1";
            i.hardwareVersion = "BCM4774";
            i.sensorTypeId = d.type;
            i.sensorId = d.type;
            i.maxRange = d.maxRange;
            i.accuracy = d.resolution;
            i.power = d.power;
            i.minDelay = d.kind == ON_CHANGE ? 0 : int64_t(MIN_PERIOD_MS) * 1000000;
            i.maxDelay = 1000000000;
            i.fifoMaxEventCount = 0;
            i.reserved = 0;
            info.push_back(i);
        }
        return HDF_SUCCESS;
    }

    int32_t Enable(int32_t sensorId) override
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(sensorId);
        if (it == streams_.end()) {
            return HDF_ERR_NOT_SUPPORT;
        }
        it->second.enabled = true;
        dirty_ = true;
        LOGI("enable %s (%d ms)", it->second.def->name, it->second.periodMs);
        return HDF_SUCCESS;
    }

    int32_t Disable(int32_t sensorId) override
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(sensorId);
        if (it == streams_.end()) {
            return HDF_ERR_NOT_SUPPORT;
        }
        it->second.enabled = false;
        dirty_ = true;
        LOGI("disable %s", it->second.def->name);
        return HDF_SUCCESS;
    }

    int32_t SetBatch(int32_t sensorId, int64_t samplingInterval, int64_t reportInterval) override
    {
        (void)reportInterval;
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(sensorId);
        if (it == streams_.end()) {
            return HDF_ERR_NOT_SUPPORT;
        }
        if (it->second.def->kind == ON_CHANGE) {
            return HDF_SUCCESS;
        }
        int64_t ms = samplingInterval > 0 ? samplingInterval / 1000000 : DEFAULT_PERIOD_MS;
        it->second.periodMs = int32_t(std::max<int64_t>(MIN_PERIOD_MS, std::min<int64_t>(1000, ms)));
        dirty_ = true;
        return HDF_SUCCESS;
    }

    int32_t SetMode(int32_t sensorId, int32_t mode) override { (void)sensorId; (void)mode; return HDF_SUCCESS; }
    int32_t SetOption(int32_t sensorId, uint32_t option) override { (void)sensorId; (void)option; return HDF_SUCCESS; }

    int32_t Register(int32_t groupId, const sptr<ISensorCallbackVdi> &callbackObj) override
    {
        std::lock_guard<std::mutex> l(cbMu_);
        if (callbackObj == nullptr) {
            return HDF_ERR_INVALID_PARAM;
        }
        for (auto &c : cbs_[groupId]) {
            if (c == callbackObj) {
                return HDF_SUCCESS;
            }
        }
        cbs_[groupId].push_back(callbackObj);
        LOGI("callback registered for group %d", groupId);
        return HDF_SUCCESS;
    }

    int32_t Unregister(int32_t groupId, const sptr<ISensorCallbackVdi> &callbackObj) override
    {
        std::lock_guard<std::mutex> l(cbMu_);
        auto &v = cbs_[groupId];
        v.erase(std::remove(v.begin(), v.end(), callbackObj), v.end());
        return HDF_SUCCESS;
    }

    int32_t SetSaBatch(int32_t sensorId, int64_t samplingInterval, int64_t reportInterval) override
    {
        return SetBatch(sensorId, samplingInterval, reportInterval);
    }

private:
    /* ------------------------------------------------------------ worker */
    static bool McuReady()
    {
        int fd = open(MCU_READY, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        char c = 0;
        bool ok = read(fd, &c, 1) == 1 && c == '1';
        close(fd);
        return ok;
    }

    void Sleep(int ms)
    {
        for (int64_t end = MonoMs() + ms; !stop_ && MonoMs() < end;) {
            usleep(50000);
        }
    }

    void Run()
    {
        bool warned = false;
        while (!stop_) {
            if (fd_ < 0) {
                if (!McuReady()) {
                    if (!warned) {
                        LOGI("waiting for the sensor hub (lhd, %s)", MCU_READY);
                        warned = true;
                    }
                    Sleep(1000);
                    continue;
                }
                /* the hub answers a few seconds after lhd reports it ready */
                Sleep(3000);
                if (!SetUpHub()) {
                    CloseHub();
                    Sleep(2000);
                    continue;
                }
                warned = false;
            }
            Apply();
            if (Pump(-1, 0, nullptr, 0, 250) < 0 && fd_ >= 0) {
                LOGE("sensor hub link lost");
                CloseHub();
            }
            if (fd_ >= 0 && MonoMs() - lastReadyCheck_ > 1000) {
                lastReadyCheck_ = MonoMs();
                if (!McuReady()) {
                    LOGI("sensor hub reset by lhd: setting it up again when it is back");
                    CloseHub();
                }
            }
        }
    }

    bool SetUpHub()
    {
        fd_ = open(SHMD, O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) {
            LOGE("open %s: %s", SHMD, strerror(errno));
            return false;
        }
        rxLen_ = 0;
        Pump(-1, 0, nullptr, 0, 200);
        uint8_t id = 0;
        int ret = -1;
        for (int i = 0; i < 5 && ret != 0 && !stop_; i++) {
            ret = HubRead(MSG2SSP_AP_WHOAMI, &id, 1);
        }
        if (ret != 0 || id != DEVICE_ID) {
            LOGE("sensor hub WHOAMI: %s, 0x%02x", ret ? strerror(-ret) : "ok", id);
            return false;
        }
        uint8_t scan[8] = {};
        if (HubRead(MSG2SSP_AP_SENSOR_SCANNING, scan, sizeof(scan)) == 0) {
            memcpy(&present_, scan, sizeof(present_));
        }
        /* mounting of the accelerometer/gyroscope and the magnetometer, from the vendor DT (rev 10) */
        const uint8_t pos[3] = {5, 5, 6};
        ret = HubWrite(MSG2SSP_AP_SENSOR_FORMATION, pos, sizeof(pos));
        if (ret) {
            LOGE("sensor formation: %s", strerror(-ret));
        }
        hub_.clear();
        {
            std::lock_guard<std::mutex> l(mu_);
            dirty_ = true;
        }
        lastReadyCheck_ = MonoMs();
        LOGI("sensor hub ready, sensors present 0x%016llx", (unsigned long long)present_);
        return true;
    }

    void CloseHub()
    {
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
        hub_.clear();
        gravInit_ = false;
    }

    /* bring the hub's sensors in line with what HarmonyOS asked for */
    void Apply()
    {
        std::map<int, int32_t> want; /* hub type -> period */
        {
            std::lock_guard<std::mutex> l(mu_);
            if (g_listenDirty.exchange(false)) {
                dirty_ = true;
            }
            if (!dirty_) {
                return;
            }
            dirty_ = false;
            for (auto &it : streams_) {
                const Stream &s = it.second;
                if (!s.enabled) {
                    continue;
                }
                int ht = s.def->kind == VIRTUAL_GRAVITY ? HUB_ACCEL : s.def->hubType;
                auto w = want.find(ht);
                want[ht] = w == want.end() ? s.periodMs : std::min(w->second, s.periodMs);
            }
        }
        {
            std::lock_guard<std::mutex> l(g_listenMu);
            if (g_listener) {
                auto w = want.find(HUB_ACCEL);
                want[HUB_ACCEL] = w == want.end() ? g_listenerPeriodMs : std::min(w->second, g_listenerPeriodMs);
            }
        }
        for (auto &w : want) {
            HubSensor &h = hub_[w.first];
            if (h.on && h.periodMs == w.second) {
                continue;
            }
            if (AddSensor(w.first, w.second) == 0) {
                h.on = true;
                h.periodMs = w.second;
            }
        }
        for (auto &h : hub_) {
            if (h.second.on && want.find(h.first) == want.end()) {
                RemoveSensor(h.first, h.second.periodMs);
                h.second.on = false;
            }
        }
    }

    int AddSensor(int hubType, int32_t periodMs)
    {
        uint8_t b[10] = {uint8_t(hubType)};
        int32_t batch = 0;
        memcpy(b + 1, &periodMs, 4);
        memcpy(b + 5, &batch, 4);
        int ret = HubWrite(MSG2SSP_INST_BYPASS_SENSOR_ADD, b, sizeof(b));
        LOGI("hub sensor %d on every %d ms: %s", hubType, periodMs, ret ? strerror(-ret) : "ok");
        return ret;
    }

    void RemoveSensor(int hubType, int32_t periodMs)
    {
        uint8_t b[5] = {uint8_t(hubType)};
        memcpy(b + 1, &periodMs, 4);
        int ret = HubWrite(MSG2SSP_INST_BYPASS_SENSOR_REMOVE, b, sizeof(b));
        LOGI("hub sensor %d off: %s", hubType, ret ? strerror(-ret) : "ok");
    }

    /* ------------------------------------------------------------ SSP I/O */
    int SendHeader(uint8_t cmd, uint16_t length, uint16_t options)
    {
        const uint8_t h[9] = {cmd, uint8_t(length), uint8_t(length >> 8), uint8_t(options), uint8_t(options >> 8),
                              0, 0, 0, 0};
        for (int tries = 0; tries < 20 && !stop_; tries++) {
            if (write(fd_, h, sizeof(h)) == sizeof(h)) {
                return 0;
            }
            if (errno != EAGAIN) {
                break;
            }
            usleep(100000); /* lhd has not opened /dev/bbd_sensor (yet) */
        }
        return -errno;
    }

    int HubRead(uint8_t cmd, uint8_t *buf, uint16_t len)
    {
        int ret = SendHeader(cmd, len, AP2HUB_READ);
        return ret ? ret : Pump(AP2HUB_READ, AP2HUB_READ, buf, len, 1000);
    }

    int HubWrite(uint8_t cmd, const uint8_t *payload, uint16_t len)
    {
        int ret = SendHeader(cmd, len, AP2HUB_WRITE);
        if (ret || !len) {
            return ret;
        }
        ret = Pump(AP2HUB_WRITE, AP2HUB_WRITE, nullptr, 0, 1000);
        if (ret) {
            return ret;
        }
        return write(fd_, payload, len) == len ? 0 : -errno;
    }

    /* read and handle what the hub sends for up to `ms`; with want >= 0, return at the first frame of that type
     * and options (0) or -ETIMEDOUT. Returns < 0 (not -ETIMEDOUT) when the link is broken. */
    int Pump(int want, uint16_t opt, uint8_t *out, size_t outLen, int ms)
    {
        int64_t end = MonoMs() + ms;
        for (;;) {
            while (rxLen_ >= 4) {
                uint16_t o = uint16_t(rx_[0] | rx_[1] << 8);
                uint16_t len = uint16_t(rx_[2] | rx_[3] << 8);
                int type = o & 3;
                size_t total = 4 + ((type == AP2HUB_READ || type == HUB2AP_WRITE) ? len : 0);
                if (total > sizeof(rx_)) {
                    LOGE("hub frame too long (%u), resynchronising", len);
                    rxLen_ = 0;
                    break;
                }
                if (rxLen_ < total) {
                    break;
                }
                bool match = type == want && o == opt;
                if (type == HUB2AP_WRITE) {
                    HubData(rx_ + 4, len);
                } else if (match && out) {
                    memcpy(out, rx_ + 4, std::min<size_t>(len, outLen));
                }
                memmove(rx_, rx_ + total, rxLen_ - total);
                rxLen_ -= total;
                if (match) {
                    return 0;
                }
            }
            int left = int(end - MonoMs());
            if (left <= 0 || stop_) {
                return want < 0 ? 0 : -ETIMEDOUT;
            }
            struct pollfd pfd = {fd_, POLLIN, 0};
            int pr = poll(&pfd, 1, left);
            if (pr < 0 && errno != EINTR) {
                return -errno;
            }
            if (pr <= 0) {
                continue;
            }
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                return -EIO;
            }
            ssize_t r = read(fd_, rx_ + rxLen_, sizeof(rx_) - rxLen_);
            if (r < 0 && errno != EAGAIN && errno != EINTR) {
                return -errno;
            }
            if (r > 0) {
                rxLen_ += size_t(r);
            }
        }
    }

    void HubData(const uint8_t *p, size_t n)
    {
        size_t i = 0;
        while (i < n) {
            uint8_t inst = p[i++];
            if (inst == MSG2AP_INST_BYPASS_DATA && i < n) {
                int type = p[i++];
                int sz = HubValueSize(type);
                if (sz < 0 || i + size_t(sz) + 8 > n) {
                    LOGD("hub data for sensor %d: unknown layout", type);
                    return;
                }
                Deliver(type, p + i);
                i += size_t(sz) + 8; /* values, u64 hub timestamp */
            } else if (inst == MSG2AP_INST_DEBUG_DATA && i + 2 <= n) {
                size_t len = p[i] | p[i + 1] << 8;
                i += 2;
                len = std::min(len, n - i);
                std::string s(reinterpret_cast<const char *>(p + i), strnlen(reinterpret_cast<const char *>(p + i), len));
                std::replace(s.begin(), s.end(), '\n', ' ');
                LOGD("hub: %s", s.c_str());
                i += len;
            } else if (inst == MSG2AP_INST_SENSOR_INIT_DONE) {
                LOGI("hub: sensor init done");
            } else {
                LOGD("hub message 0x%02x (%zu bytes) not handled", inst, n - i + 1);
                return;
            }
        }
    }

    static int16_t S16(const uint8_t *p) { return int16_t(p[0] | p[1] << 8); }
    static uint32_t U32(const uint8_t *p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }

    bool Enabled(int32_t type)
    {
        std::lock_guard<std::mutex> l(mu_);
        auto it = streams_.find(type);
        return it != streams_.end() && it->second.enabled;
    }

    void Deliver(int hubType, const uint8_t *v)
    {
        int64_t ts = BootNs();
        if (hubType == HUB_ACCEL) {
            const float k = GRAVITY / ACCEL_LSB_PER_G;
            float a[3] = {S16(v) * k, S16(v + 2) * k, S16(v + 4) * k};
            if (Enabled(1)) {
                Send(1, 1, ts, a, 3);
            }
            {
                std::lock_guard<std::mutex> l(g_listenMu);
                if (g_listener) {
                    g_listener(g_listenerCtx, a, ts);
                }
            }
            if (Enabled(257)) {
                /* low-pass filter: what is left of the acceleration when the phone is not shaken is gravity */
                const float alpha = 0.85f;
                for (int i = 0; i < 3; i++) {
                    grav_[i] = gravInit_ ? alpha * grav_[i] + (1.f - alpha) * a[i] : a[i];
                }
                gravInit_ = true;
                Send(257, 1, ts, grav_, 3);
            }
        } else if (hubType == HUB_LIGHT && Enabled(5)) {
            /* lux, colour temperature, infrared */
            float l[3] = {float(U32(v)), float(int32_t(U32(v + 4))), 0.f};
            Send(5, 2, ts, l, 3);
        } else if (hubType == HUB_PROXIMITY && Enabled(12)) {
            /* HarmonyOS: distance 0 = something near */
            float d = v[0] ? 0.f : PROX_FAR_CM;
            Send(12, 2, ts, &d, 1);
        }
    }

    void Send(int32_t type, int32_t mode, int64_t ts, const float *vals, int count)
    {
        HdfSensorEventsVdi e;
        e.sensorId = type;
        e.version = 1;
        e.timestamp = ts;
        e.option = 0;
        e.mode = mode;
        e.dataLen = uint32_t(count * sizeof(float));
        const uint8_t *b = reinterpret_cast<const uint8_t *>(vals);
        e.data.assign(b, b + e.dataLen);
        std::vector<sptr<ISensorCallbackVdi>> cbs;
        {
            std::lock_guard<std::mutex> l(cbMu_);
            cbs = cbs_[0]; /* traditional sensors group */
        }
        for (auto &cb : cbs) {
            if (cb != nullptr) {
                cb->OnDataEventVdi(e);
            }
        }
    }

    std::mutex mu_;                          /* streams_, dirty_ */
    std::map<int32_t, Stream> streams_;
    bool dirty_ = false;
    std::mutex cbMu_;
    std::map<int32_t, std::vector<sptr<ISensorCallbackVdi>>> cbs_;

    /* worker thread only */
    std::thread worker_;
    std::atomic<bool> stop_{false};
    int fd_ = -1;
    uint8_t rx_[65536];
    size_t rxLen_ = 0;
    std::map<int, HubSensor> hub_;
    uint64_t present_ = 0;
    int64_t lastReadyCheck_ = 0;
    float grav_[3] = {};
    bool gravInit_ = false;
};

int32_t CreateVdi(struct HdfVdiBase *base)
{
    if (base == nullptr) {
        return HDF_FAILURE;
    }
    auto *w = reinterpret_cast<WrapperSensorVdi *>(base);
    w->sensorModule = new D2lSensors();
    return HDF_SUCCESS;
}

int32_t DestroyVdi(struct HdfVdiBase *base)
{
    if (base == nullptr) {
        return HDF_FAILURE;
    }
    auto *w = reinterpret_cast<WrapperSensorVdi *>(base);
    delete static_cast<D2lSensors *>(w->sensorModule);
    w->sensorModule = nullptr;
    return HDF_SUCCESS;
}

struct WrapperSensorVdi g_sensorVdi = {
    .base = {
        .moduleVersion = 1,
        .moduleName = "sensor_Service",
        .CreateVdiInstance = CreateVdi,
        .DestoryVdiInstance = DestroyVdi,
    },
    .sensorModule = nullptr,
};
} // namespace

/* set (fn != nullptr) or clear the accelerometer listener; periodMs: sampling period while it is set */
extern "C" __attribute__((visibility("default"))) void d2l_sensors_accel_listen(AccelListener fn, void *ctx,
                                                                               int32_t periodMs)
{
    {
        std::lock_guard<std::mutex> l(g_listenMu);
        g_listener = fn;
        g_listenerCtx = ctx;
        g_listenerPeriodMs = std::max(MIN_PERIOD_MS, periodMs);
    }
    g_listenDirty = true;
    LOGI("accelerometer listener %s (%d ms)", fn ? "set" : "cleared", periodMs);
}

extern "C" __attribute__((visibility("default"))) struct HdfVdiBase *hdfVdiDesc =
    reinterpret_cast<struct HdfVdiBase *>(&g_sensorVdi);
