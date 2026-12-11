#!/bin/bash
# HarmonyOS userspace components, built with ohos-clang against the sysroot:
#   display composer + buffer VDI, audio VDI (tinyalsa), sensor VDI, user_auth CA stub, software HUKS.
# Needs: make_sysroot.sh and fetch_oh_sources.sh done first; clang/lld 15+, llvm-strip.
set -e
. "$(dirname "$0")/env.sh"
S=$REPO/src; P=$REPO/patches; B=$WORK/ohos; mkdir -p "$B"
O=$OH_SRC
CXX="ohos-clang++ -std=c++17 -O2 -fPIC -Wno-everything"
CC="ohos-clang -O2 -fPIC -Wno-everything"
BCF="$O/third_party_bounds_checking_function/include"

# ---- display: dma-heap/exynos-drm buffer allocator + DRM/KMS composer (exynos DECON + panfrost)
HAL_INC="-I$S/display/common -I$S/display/hdi-gen -I$S/display/hdi-gen/display -I$S/display/hdi-gen/display/buffer \
 -I$S/display/hdi-gen/display/composer -I$S/display/hdi-gen/display/graphic/common \
 -I$O/drivers_interface/display/composer/hdifd_parcelable -I$O/drivers_interface/display/composer \
 -I$O/drivers_interface/display -I$O/hiviewdfx_hitrace/interfaces/native/innerkits/include/hitrace_meter \
 -I$O/drivers_interface/display/composer/common/include -I$O/drivers_peripheral/display/buffer/hdi_service/include \
 -I$O/drivers_peripheral/display/composer/hdi_service/include -I$O/drivers_peripheral/display/utils/include \
 -I$O/graphic_graphic_surface/interfaces/inner_api/utils -I$O/hdf_core/interfaces/inner_api/utils \
 -I$O/hdf_core/interfaces/inner_api/osal/shared -I$O/hdf_core/interfaces/inner_api/osal/uhdf \
 -I$O/hdf_core/interfaces/inner_api/hdi -I$O/hdf_core/interfaces/inner_api/hdi/base -I$O/hdf_core/interfaces/inner_api/ipc \
 -I$O/hdf_core/interfaces/inner_api/core -I$O/communication_ipc/interfaces/innerkits/ipc_core/include \
 -I$O/commonlibrary_c_utils/base/include -I$O/hiviewdfx_hilog/interfaces/native/innerkits/include \
 -I$O/third_party_libdrm -I$O/third_party_libdrm/include/drm -I$BCF"
D=$B/display; mkdir -p "$D/obj"
$CXX $HAL_INC -shared -o "$D/libdisplay_buffer_vdi_impl.z.so" "$S/display/buffer/d2l_buffer_vdi.cpp" \
  -Wl,-soname,libdisplay_buffer_vdi_impl.z.so -ldrm -lhilog -lc++ -lc
for f in "$S"/display/composer/src/*.cpp; do
  $CXX -I"$S/display/composer/include" $HAL_INC -c "$f" -o "$D/obj/$(basename "${f%.cpp}").o"
done
ohos-clang++ -shared -o "$D/libdisplay_composer_vdi_impl.z.so" "$D"/obj/*.o -Wl,-soname,libdisplay_composer_vdi_impl.z.so \
  -L"$D" -ldisplay_buffer_vdi_impl.z -ldrm -lhilog -lhdf_utils.z -lsec_shared.z -lhitrace_meter -lutils.z -lc++ -lc
llvm-strip "$D"/*.so
mkdir -p "$P/10-display-drm/files/lib64"
cp "$D"/libdisplay_buffer_vdi_impl.z.so "$D"/libdisplay_composer_vdi_impl.z.so "$P/10-display-drm/files/lib64/"

# ---- audio VDI on tinyalsa (BSD-3-Clause)
A=$B/audio; mkdir -p "$A/obj"
[ -d "$A/tinyalsa" ] || git clone -q https://github.com/tinyalsa/tinyalsa "$A/tinyalsa"
for f in mixer mixer_hw pcm pcm_hw limits snd_card_plugin; do
  $CC -fvisibility=hidden -I"$A/tinyalsa/include" -c "$A/tinyalsa/src/$f.c" -o "$A/obj/ta_$f.o"
done
$CXX -fvisibility=hidden -I"$S/audio/vdi" -I"$A/tinyalsa/include" -DD2L_DREAM2LTE -c "$S/audio/sweet_audio_vdi.cpp" -o "$A/obj/vdi.o"
ohos-clang++ -shared -o "$A/libaudio_primary_impl.z.so" "$A"/obj/*.o -Wl,-soname,libaudio_primary_impl.z.so \
  -Wl,--no-undefined -lc++ -lc -lm -ldl
llvm-strip "$A/libaudio_primary_impl.z.so"
cp "$A/libaudio_primary_impl.z.so" "$P/31-audio/files/lib64/"

# ---- Bluetooth vendor library (kernel hci0 through an HCI user channel)
ohos-clang -O2 -fPIC -shared -fvisibility=hidden -o "$B/libbt_vendor.z.so" "$S/bluetooth/d2l_bt_vendor.c" \
  -Wl,-soname,libbt_vendor.z.so -ldl -lpthread -lc
llvm-strip "$B/libbt_vendor.z.so"; cp "$B/libbt_vendor.z.so" "$P/35-bluetooth/files/lib64/"

# ---- sensor VDI: SSP to the BCM4774 sensor hub over /dev/bbd_shmd (needs lhd, patch 32-sensorhub)
SEN_INC="-I$S/sensors/vdi -I$O/hdf_core/interfaces/inner_api/host/uhdf -I$O/hdf_core/interfaces/inner_api/hdi \
 -I$O/hdf_core/interfaces/inner_api/hdi/base -I$O/hdf_core/interfaces/inner_api/utils -I$O/hdf_core/interfaces/inner_api/core \
 -I$O/hdf_core/interfaces/inner_api/osal/shared -I$O/hdf_core/interfaces/inner_api/osal/uhdf \
 -I$O/hdf_core/interfaces/inner_api/ipc -I$O/communication_ipc/interfaces/innerkits/ipc_core/include -I$O/commonlibrary_c_utils/base/include"
$CXX -fvisibility=hidden $SEN_INC -shared -o "$B/libhdi_sensor_impl.z.so" "$S/sensors/d2l_sensors_vdi.cpp" \
  -Wl,-soname,libhdi_sensor_impl.z.so -lutils.z -lc++ -lc
# motion VDI: screen rotation from that accelerometer (HarmonyOS rotates on the "rotation" motion, not on gravity)
$CXX -fvisibility=hidden -I"$S/sensors/motion_vdi" $SEN_INC -shared -o "$B/libhdi_motion_impl.z.so" \
  "$S/sensors/d2l_motion_vdi.cpp" -Wl,-soname,libhdi_motion_impl.z.so -lutils.z -lc++ -lc
llvm-strip "$B/libhdi_sensor_impl.z.so" "$B/libhdi_motion_impl.z.so"; mkdir -p "$P/32-sensorhub/files/lib64"
cp "$B/libhdi_sensor_impl.z.so" "$B/libhdi_motion_impl.z.so" "$P/32-sensorhub/files/lib64/"

# ---- touch boost daemon (patch 16-touch-boost): CPU/GPU minimum clocks while the touchscreen is in use
$CC -o "$B/d2l_touchboost" "$S/perf/d2l_touchboost.c"; llvm-strip "$B/d2l_touchboost"
mkdir -p "$P/16-touch-boost/files/bin"; cp "$B/d2l_touchboost" "$P/16-touch-boost/files/bin/"

# ---- battery level daemon (patch 33-battery-level): uevents for the fuel gauge, which has no interrupt
$CC -o "$B/d2l_battery" "$S/power/d2l_battery.c"; llvm-strip "$B/d2l_battery"
mkdir -p "$P/33-battery-level/files/bin"; cp "$B/d2l_battery" "$P/33-battery-level/files/bin/"

# ---- OpenCL stub (patch 53-opencl-stub): no vendor OpenCL on the Exynos, image processing falls back to the CPU
$CC -shared -o "$B/libGLES_mali.so" "$S/stubs/opencl_stub.c" -Wl,-soname,libGLES_mali.so; llvm-strip "$B/libGLES_mali.so"
mkdir -p "$P/53-opencl-stub/files/lib64/chipsetsdk"; cp "$B/libGLES_mali.so" "$P/53-opencl-stub/files/lib64/chipsetsdk/"

# ---- user_auth CA stub
$CXX -shared -o "$B/libuserauth_daemon.z.so" "$S/userauth/userauth_daemon_stub.cpp" -Wl,-soname,libuserauth_daemon.z.so -lc++ -lc
llvm-strip "$B/libuserauth_daemon.z.so"; cp "$B/libuserauth_daemon.z.so" "$P/20-userauth-no-tee/files/lib64/"

# ---- software HUKS (OpenHarmony security_huks core on OpenSSL)
# slow and rarely changed: rebuilt only when missing or with HUKS_REBUILD=1
if [ "${HUKS_REBUILD:-0}" = 1 ] || [ ! -f "$P/21-huks-software/files/lib64/chipsetsdk/libhuks_ca_hdi.z.so" ]; then
  H=$B/huks; mkdir -p "$H"
  HUKS_SRC=$O/security_huks OPENSSL_INC=$O/third_party_openssl/include BCF=$BCF HILOG_INC=$O/hiviewdfx_hilog/interfaces/native/innerkits/include \
    OUT=$H bash "$S/huks/build.sh"
  cp "$H/libhuks_ca_hdi.z.so" "$P/21-huks-software/files/lib64/chipsetsdk/"
fi

# ---- every shipped library must resolve all its symbols against its NEEDED libs:
#      iter31 shipped a composer with one undefined C++ symbol; the dynamic linker
#      refused to load it and the device stayed on the boot logo.
bad=0
# only what this script builds (prebuilt libraries such as patch 46's resolve against system libraries not in the sysroot)
for f in $(find "$P/10-display-drm" "$P/31-audio" "$P/32-sensorhub/files/lib64" "$P/35-bluetooth" "$P/20-userauth-no-tee" "$P/21-huks-software" -name '*.so'); do
  out=$("$REPO/build/check_syms.sh" "$f" "$(dirname "$f")")
  case "$out" in *" 0 missing;"*) ;; *) echo "$out"; bad=1;; esac
done
[ $bad = 0 ] || { echo "unresolved symbols, not shipping"; exit 1; }
echo "HarmonyOS userspace components rebuilt"
