# dream2lte (Galaxy S8+) porting status

HarmonyOS 5 userspace (Pura 70 OTA) on the Galaxy S8+ with mainline Linux 7.3 (dream2lte-mainline). "Reference"
code lives in `reference/` and is not built or loaded.

Legend: ✅ works on the phone · 🔧 written and built, being tested · 🆕 still to be written · ❌ not possible yet

## Kernel

| Piece | State |
|---|---|
| dream2lte-mainline + OHOS patch (`src/kernel-dream2lte/`) | ✅ boots HarmonyOS |
| ashmem, access token id, binder sender info, fs emu, fs-verity stub, memcg knobs, DRM auth | ✅ used by HarmonyOS |
| `uname` release 5.10.0 (`CONFIG_OHOS_UNAME_RELEASE`, `hmos.uname=`) | ✅ libuv in the apps uses io_uring on newer releases, which the app seccomp filter kills (SIGSYS) |
| ACPM DVFS firmware (built in) | ✅ CPU and GPU DVFS, needed by panfrost |
| touchscreen resume (stmfts) | ✅ sensing is switched back on after s2idle; with the input open the touch irq wakes the phone instead (double-tap-to-wake) |
| vibrator (MAX77865 haptic) | ✅ new LED driver `leds-max77865-haptic` ("vibrator", transient trigger), PWM channel 1 at 20.48 kHz, 75% duty |
| suspend (s2idle) | ✅ brcmfmac stays in D0, pd_abox stays powered, exynos-drm can keep the AOD frame on screen |
| firmware loading | ✅ PID 1 keeps its root when it unshares fs state (7.3 reset it to nullfs: every firmware load failed) |
| LSE atomics emulation (`lse_emulate.c`) | ✅ LDADD/LDCLR/LDEOR/LDSET/LD{S,U}{MAX,MIN}, SWP, CAS, CASP and LDAPR trapped at EL0 and redone with LDXR/STLXR loops; `src/tests/lse_test.c` passes (6 threads) |
| CMA | ✅ 256 MB (Kconfig). `cma=512M` does not fit below 4 GB between the firmware carve-outs: the kernel then reserves none (no display, no MFC) |
| modules (`kernel-out/modules`) | ✅ WiFi, Bluetooth, sound and MFC drivers, loaded from /vendor once their firmware is reachable |
| BCM4774 sensor hub (`src/sensorhub`, `bcm4774.ko`, out of tree) | ✅ SPI transport (LH framing) and `/dev/bbd_*` for Broadcom's `lhd`; S2MPS17 LDO38 supply, 22 MHz bus (USI08 clock set in the DT), 180° RX sampling delay. See docs/SENSORS_PLAN.md |
| AOD sensorhub emulation (`src/aod`, `aod_emu.ko`, out of tree) | ✅ `/dev/aod` for aod_service (ioctl protocol recovered from libaod_service), `aod_heap` dma-buf heap for its bitmaps, RTC alarm at every minute boundary while the AOD is up, `/dev/aod_display` for the composer (`aod_display.h`). Held awake about 70 ms per minute |

## Build pipeline

| Piece | State |
|---|---|
| OTA extraction, EROFS -> ext4 | ✅ |
| `devices/dream2lte/device.json` | ✅ partition names from the S8+ GPT (TWRP: `/dev/block/platform/11120000.ufs/by-name`) |
| boot.img: shim + ramdisk + stock DTBH | ✅ |
| hmos-preinit: loop images from USERDATA, zram, charger mode, EFS addresses, diagnostics snapshots | ✅ |
| Install scripts (TWRP + adb) | ✅ install, update, boot, logs |
| Patch hooks can edit chip_prod (`"edits"` in patch.json) | ✅ |

## Patches

| Patch | State | Notes |
|---|---|---|
| 00-core | ✅ | fstab from device.json, `/dev/block/by-name` through `default_boot_device` |
| 10-display-drm | ✅ | DRM/KMS composer on exynos-drm, allocator with CMA scanout buffers. The acquire fence fd is taken over from the composer service (a `dup()` leaked one fd per frame). render_service's full-screen buffers go to CMA (384 MB pool, `cma=384M`; the 96 MB reserve applies only to the old 256 MB pool, where CmaFree still means something). A single full-screen, unrotated, opaque layer (render_service's uni-render buffer) is scanned out directly instead of being redrawn into the client target: animations went from ~25-30 fps (the redraw queued on the GPU behind the next frame, each flip came late) to a steady 60 fps. A buffer that is not contiguous falls back to client composition for that frame; a non-contiguous client target is shown through a copy into two buffers the composer reserves at its first frame. On AOD minute ticks the composer redraws the clock digits from aod_service's bitmaps over a copy of the frame on the panel |
| 11-gpu-mesa | ✅ | Mesa panfrost + G71 derivative fix, `persist.sys.graphic.GpuApitype 0` (no Vulkan driver). EGL skips context attributes it does not know (the browser's robustness ones gave black pages) and holds each dequeued window buffer until it is queued (the browser crashed in `ProducerSurface::FlushBuffer` after a resize) |
| 15-no-crash-reboot, 20-userauth-no-tee, 21-huks-software, 46-pin-lock | ✅ | userspace only |
| 37-kirin-daemons-off, 41-chipset-vsync-stub | ✅ | userspace only |
| 50-remove-setup-wizard | ✅ | the setup wizard needs a network |
| 51-trim-huawei-apps | ✅ | 4 GB RAM: Huawei cloud, AI, health, wallet, music, games... removed |
| 30-modules-firmware | ✅ | modules + Samsung firmware from the phone's VENDOR dump, WiFi MAC from EFS |
| 31-audio | ✅ | tinyalsa HAL for the dream2lte card: loudspeaker / headphones, 48 kHz, 2 periods of 1920 frames, no capture |
| 32-sensorhub | ✅ | BCM4774 sensor hub: lhd from /vendor/lhd (bionic runtime), SSP sensor VDI (accelerometer, gravity, light, proximity) and a motion VDI for screen rotation. Auto-rotate and auto-brightness user-confirmed (installed in place on HMOS_VENDOR, not yet from a full ROM build); proximity not tested yet |
| 35-bluetooth | ✅ | hci0 through an HCI user channel, bridged to H4; address from EFS |
| 12-no-cutout | ✅ | removes the Pura 70 camera hole from display_manager_config.xml: status bar and capsule laid out for the S8+ |
| 38-hdc | ✅ | configfs gadget on the DWC3 (10c00000.usb) for hdcd, Developer Mode set at boot (HarmonyOS's own switch reboots into the updater, which is TWRP here). PC side: the OpenHarmony SDK's `toolchains/hdc` plus `tools/51-hdc.rules` |
| 53-opencl-stub | ✅ | stub `libGLES_mali.so` for libopencl_wrapper (it called a NULL `clGetPlatformIDs`: the photo viewer crashed). It exports every `cl*` symbol of Huawei's OpenCL loader and `libOpenCL_impl.so` points to it: a missing symbol crashed Settings > Home screen & style |
| 54-mfc-access | ✅ | `/dev/video0/1` for the codec service (0666 for now: the decoder runs in av_codec_service, uid 1013). `d2l_modules.sh` (30) already hands them over when s5p-mfc loads: the boot animation video is decoded on the MFC before boot completes, and it was skipped when the nodes were still closed |
| 55-no-kirin-npu | ✅ | stub `libneural_network_runtime_ext.so`: NNRt no longer loads the HiAI plugin (FP16 code, SIGILL) |
| 56-hdr-photos-off | ✅ | `const.display.hdr_picture_support=false` (sys_prod hook), `rosen.hdrimage.enable=0`, `const.theme.cammover.enabled=false` (the wallpaper depth effect searched for a Kirin NPU and crashed) |
| 57-mfc-omx | ✅ | OMX core with MFC H.264/HEVC decoders replacing Huawei's `libOMX_Core.z.so`, see docs/MFC_CODEC_PLAN.md. It offers no hardware decoder when `/dev/video0` cannot be opened (the software decoder is used), and reports the real visible crop after the first frame |
| 60-debug-tools | ✅ | off by default |
| 16-touch-boost | 🔧 | `d2l_touchboost` (root) raises the minimum clocks from the first touch until 1.5 s after the last: little 1248 MHz, big 1469 MHz, Mali-G71 546 MHz (its top step). App open/close animations are GPU-bound (about 18 ms of GPU work per frame at 1440x2960) and panfrost's simple_ondemand (upthreshold 45) kept the GPU at 260 MHz during them, at 20-28 fps. Scrolling user-confirmed smoother with the first version (455 MHz, 1 s). HarmonyOS's own boosts go to Huawei's perfgenius, which fails on the Exynos (rewriting socperf's resource files for the Exynos did not help). With direct scanout (patch 10) animations are at 60 fps, user-confirmed smooth |
| 33-battery-level | 🔧 | The MAX17050 fuel gauge has no interrupt in the device tree, so the kernel announced battery changes only on charger changes and the status bar percentage stood still on battery. `d2l_battery` (root) checks level and status every 20 s and writes `change` to the battery's uevent file when either moved. Installed in place; not confirmed on battery yet |
| 14-boot-performance, 36-thermal | 🆕 | mainline cpufreq/devfreq/thermal paths |
| 38-usb | 🆕 | mainline dwc3 gadget: hdc over configfs |
| MFC: VP9/VP8, encoders, zero-copy output | 🆕 | the MFC can do them; the OMX core has H.264/HEVC decoding with a CPU copy for now |
| proximity | 🔧 | reported by the sensor VDI, not tested in a call yet |
| gyroscope, compass, barometer, step counter | 🆕 | the hub has them; their data scales are still to be worked out |
| GPS | 🆕 | same BCM4774 chip; needs Broadcom's `gpsd` and a GNSS HDI |
| microphones, earpiece, calls, cameras, fingerprint, NFC | ❌ | not supported by the mainline kernel for this phone yet |

## Findings

- The display has no IOMMU: buffers that exynos-drm scans out must be physically contiguous (CMA). AddFB2 returns
  EINVAL for anything else.
- panfrost probes only after the ACPM firmware is up (`firmware:power-management`), so the DVFS firmware is built in.
- The libuv in HarmonyOS apps uses io_uring when the kernel release is 5.10.186 or newer; the app seccomp filter does
  not allow it and every app died with SIGSYS. The kernel reports 5.10.0.
- HarmonyOS's memory manager never enables zram here; without swap the 4 GB phone ran out of memory after ~20 min.
- HarmonyOS suspends to s2idle about a minute after the screen goes off. Drivers must restore their state on resume
  (the touchscreen did not).
- The non-community composer service moves the acquire fence fd into the composer VDI and does not take ownership of
  the release fences it gets back.
- The OTA `libEGL_impl.so`/`libGLESv*_impl.so` are symlinks to Huawei's Maleoon driver. Patch 11 replaces them.
- The `boot`-triggered `stop watchdog_service` job reboots the phone, so 00-core removes it.
- CACHE is small: preinit caps its log copy at the free space.
- render_service allocates every window's buffers (the buffer queues live there) with the same usage as its own
  framebuffer target, so the allocator cannot tell which buffer will be scanned out; the CMA pool filled up during
  boot and the panel froze when the target fell back to the heap.
- render_service switches the framebuffer to RGBA_1010102 for HDR photos; the DECON scans out only 8-bit RGB formats.
- Huawei's libraries are built for ARMv8.2 (LSE atomics, FP16); the Exynos 8895 is ARMv8.0.
- The browser's web engine (`libarkweb_engine.so`, in the arkwebcore app) has 7 ARMv8.3 pointer-authentication
  instructions outside the hint space, which trap here (SIGILL when the browser loads a page). Replacing them with
  their hint forms, `ret`, `nop` or `eor` makes it work; this is done by hand on the phone and not yet in the ROM
  build. The engine also has ARMv8.2 dot-product and two ARMv8.4 `ldapurh` instructions that no page has hit yet.
- The OMX core is loaded by av_codec_service (passthrough codec HDI), not by codec_host.
