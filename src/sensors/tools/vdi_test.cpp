/*
 * vdi_test: load a sensor VDI (libhdi_sensor_impl.z.so) the way the HarmonyOS sensor host does, enable sensors and
 * print their events. Bring-up tool for hmos2dream2lte.
 * usage: vdi_test <path of the VDI .so> [seconds] [sensor type ids... (default 1 5 12 257)]
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <unistd.h>
#include "isensor_interface_vdi.h"

using namespace OHOS;
using namespace OHOS::HDI::Sensor::V1_1;

class Cb : public ISensorCallbackVdi {
public:
    int32_t OnDataEventVdi(const HdfSensorEventsVdi &e) override
    {
        const float *v = reinterpret_cast<const float *>(e.data.data());
        int n = int(e.dataLen / sizeof(float));
        printf("type %3d t %lld.%03lld:", e.sensorId, (long long)(e.timestamp / 1000000000),
               (long long)(e.timestamp / 1000000 % 1000));
        for (int i = 0; i < n; i++) {
            printf(" %9.3f", v[i]);
        }
        printf("\n");
        return 0;
    }
    int32_t OnDataEvent(const OHOS::HDI::Sensor::V2_0::HdfSensorEvents &) override { return 0; }
    sptr<IRemoteObject> HandleCallbackDeath() override { return nullptr; }
};

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: %s <vdi.so> [seconds] [types...]\n", argv[0]);
        return 1;
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    void *h = dlopen(argv[1], RTLD_NOW);
    if (!h) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    auto **desc = reinterpret_cast<HdfVdiBase **>(dlsym(h, "hdfVdiDesc"));
    if (!desc || !*desc) {
        fprintf(stderr, "no hdfVdiDesc\n");
        return 1;
    }
    auto *w = reinterpret_cast<WrapperSensorVdi *>(*desc);
    if (w->base.CreateVdiInstance(&w->base) != 0 || !w->sensorModule) {
        fprintf(stderr, "CreateVdiInstance failed\n");
        return 1;
    }
    ISensorInterfaceVdi *s = w->sensorModule;
    s->Init();
    std::vector<HdfSensorInformationVdi> info;
    s->GetAllSensorInfo(info);
    for (auto &i : info) {
        printf("sensor %3d %-16s range %g, resolution %g, min delay %lld ns\n", i.sensorTypeId, i.sensorName.c_str(),
               i.maxRange, i.accuracy, (long long)i.minDelay);
    }
    sptr<ISensorCallbackVdi> cb = new Cb();
    s->Register(0, cb);
    int secs = argc > 2 ? atoi(argv[2]) : 10;
    std::vector<int> types;
    for (int i = 3; i < argc; i++) {
        types.push_back(atoi(argv[i]));
    }
    if (types.empty()) {
        types = {1, 5, 12, 257};
    }
    for (int t : types) {
        s->SetBatch(t, 200000000, 0);
        s->Enable(t);
    }
    sleep(secs);
    for (int t : types) {
        s->Disable(t);
    }
    sleep(1);
    s->Unregister(0, cb);
    w->base.DestoryVdiInstance(&w->base);
    return 0;
}
