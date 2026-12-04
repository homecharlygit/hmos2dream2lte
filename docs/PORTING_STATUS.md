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
| modules (`kernel-out/modules`) | ✅ WiFi, Bluetooth, sound and MFC drivers, loaded from /vendor once their firmware is reachable |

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
| 10-display-drm | ✅ | DRM/KMS composer on exynos-drm, allocator with CMA scanout buffers. The acquire fence fd is taken over from the composer service (a `dup()` leaked one fd per frame) |
| 11-gpu-mesa | ✅ | Mesa panfrost + G71 derivative fix, `persist.sys.graphic.GpuApitype 0` (no Vulkan driver) |
| 15-no-crash-reboot, 20-userauth-no-tee, 21-huks-software, 46-pin-lock | ✅ | userspace only |
| 37-kirin-daemons-off, 41-chipset-vsync-stub | ✅ | userspace only |
| 50-remove-setup-wizard | ✅ | the setup wizard needs a network |
| 51-trim-huawei-apps | ✅ | 4 GB RAM: Huawei cloud, AI, health, wallet, music, games... removed |
| 30-modules-firmware | ✅ | modules + Samsung firmware from the phone's VENDOR dump, WiFi MAC from EFS |
| 31-audio | ✅ | tinyalsa HAL for the dream2lte card: loudspeaker / headphones, 48 kHz, 2 periods of 1920 frames, no capture |
| 35-bluetooth | ✅ | hci0 through an HCI user channel, bridged to H4; address from EFS |
| 12-no-cutout | ✅ | removes the Pura 70 camera hole from display_manager_config.xml: status bar and capsule laid out for the S8+ |
| 38-hdc | ✅ | configfs gadget on the DWC3 (10c00000.usb) for hdcd, Developer Mode set at boot (HarmonyOS's own switch reboots into the updater, which is TWRP here). PC side: the OpenHarmony SDK's `toolchains/hdc` plus `tools/51-hdc.rules` |
| 60-debug-tools | ✅ | off by default |
| 14-boot-performance, 16-performance, 36-thermal | 🆕 | mainline cpufreq/devfreq/thermal paths |
| 38-usb | 🆕 | mainline dwc3 gadget: hdc over configfs |
| media codec HAL for s5p-mfc | 🆕 | the kernel decodes H.264/HEVC/VP8/VP9, HarmonyOS needs a codec HDI on V4L2 |
| microphones, earpiece, calls, cameras, sensors, fingerprint, NFC, GPS | ❌ | not supported by the mainline kernel for this phone yet |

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
