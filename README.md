# hmos2dream2lte

HarmonyOS 5 (OpenHarmony) userspace from a Huawei Pura 70 OTA, repackaged for the **Samsung Galaxy S8+ (SM-G955F,
dream2lte, Exynos 8895)** on a **mainline Linux 7.3 kernel**
([proshiv85-byte/dream2lte-mainline](https://github.com/proshiv85-byte/dream2lte-mainline)).

Forked from [MaddisHere/hmos2star2lte](https://github.com/MaddisHere/hmos2star2lte), which is a fork of
[tsryzenstech/hmos2sweet](https://github.com/tsryzenstech/hmos2sweet) (Apache-2.0, see NOTICE.md).

This is an early prototype. It boots to the lock screen and the launcher, but it is not stable and is not a daily
driver. Keep TWRP and a backup of your stock firmware.

**Galaxy S8 (SM-G950F, dreamlte): untested.** The S8 shares the S8+ board, so it reuses everything with its own
device tree (`exynos8895-dreamlte.dts` includes the S8+ one). The overrides cover the S6SY761 touchscreen, a 3000 mAh
battery, the haptic period and the panel size. Build with `DEVICE=dreamlte` / `--device dreamlte`, see
docs/BUILD_AND_FLASH.md, "Galaxy S8".

## Status

| Feature | Status |
| --- | --- |
| Kernel (mainline 7.3 + dream2lte-mainline + OHOS patch) | ✅ Boots HarmonyOS |
| Boot to lock screen / launcher | ✅ Works (first boot takes a few minutes) |
| Display (DRM/KMS composer on exynos-drm) | ✅ Works, 1440x2960 at 60 Hz; no more frozen screens at boot when the contiguous memory pool runs low (the composer shows such frames through a copy) |
| GPU (Mesa panfrost, Mali-G71) | ✅ render_service draws on the GPU (OpenGL ES) |
| Touchscreen (STM FTS8), buttons | ✅ Works, including after sleep and double-tap-to-wake; 400 kHz bus, one 8-byte read per event (was 256 bytes at 100 kHz) |
| Memory (4 GB) | ✅ 4 GB zram swap, MGLRU, THP on madvise only, no app warm-start or web preload, unneeded Huawei apps removed |
| WiFi (BCM4361, brcmfmac) | ✅ Scans and connects (2.4 and 5 GHz), survives sleep |
| Bluetooth (BCM4361, hci_bcm) | ✅ Finds devices, uses the phone's own address from EFS |
| Audio: loudspeaker, headphone jack | ✅ ABOX + CS47L93 + MAX98506, tinyalsa HAL, works after sleep |
| Battery level (MAX77865 fuel gauge) | ✅ Real level and charging state |
| Vibration (MAX77865 haptic) | ✅ `/sys/class/leds/vibrator` for the HarmonyOS vibrator HAL; PWM clocked from OSCCLK, so the motor runs at its 160 Hz |
| HarmonyOS libraries built for ARMv8.1/8.2 | ✅ The kernel emulates the LSE atomic instructions the Exynos 8895 (ARMv8.0) lacks; the Kirin NPU plugin (FP16 code) is not loaded, AI models run on the CPU |
| Gallery: thumbnails, photo viewer | ✅ Works; HDR photo display is off (the display cannot scan out the 10-bit framebuffer HarmonyOS uses for it) |
| Thread QoS (UI and render threads first) | ✅ OpenHarmony's qos_ctrl/auth_ctrl ported to 7.3, with uclamp; autogroup off |
| Torch LED | 🔧 Kernel LED `white:torch` works; the Control Center toggle needs a camera HDI service |
| Status bar / live-view capsule | ✅ Laid out for a screen without a camera hole |
| hdc (USB debugging) | ✅ `hdc shell`, `hdc file`, `uinput` from a PC; Developer Mode is on at every boot |
| Always-on display | ✅ HarmonyOS's own AOD screen and clock style; the clock updates every minute (`aod_emu` stands in for Huawei's sensorhub `/dev/aod`, the composer redraws the digits). The burn-in shift is not applied yet |
| Microphones, earpiece, calls, SMS | ❌ Not supported by the mainline kernel yet |
| Sensors (BCM4774 sensor hub) | ✅ Auto-rotate and auto-brightness work: accelerometer, gravity, ambient light. Proximity is reported but not tested yet; gyroscope, compass and barometer not yet. The hub runs Broadcom's `lhd` from the stock vendor |
| Cameras, fingerprint, NFC, GPS | ❌ No (GPS uses the same chip as the sensors, through Broadcom's closed `gpsd`: possible later) |
| Hardware video decoding (MFC) | ✅ H.264 and HEVC on the Exynos MFC (1080p: 154 / 189 fps); other formats and encoding use the software codecs |
| Wallpaper picker | 🔧 The depth effect that crashed it is off, still to be confirmed |

See [docs/PORTING_STATUS.md](docs/PORTING_STATUS.md) for the details of each part, and
[docs/KERNEL.md](docs/KERNEL.md) for the kernel side.

## How it works

- **Kernel**: mainline 7.3 with the dream2lte-mainline patches and `src/kernel-dream2lte/0001-ohos-support-mainline.patch`
  (ashmem, access token id, binder sender info, fs emulation, fs-verity stub, memcg v1 knobs, DRM auth, a `uname`
  release override, a touchscreen resume fix, bring-up switches). S-Boot starts it through the dream2lte boot shim
  (`kernel-out/shim.bin`). The command line is built into the kernel (`kernel_cmdline` in
  `devices/dream2lte/device.json`).
- **Images**: the HarmonyOS partitions are ext4 images written to their own GPT partitions (HMOS_SYSTEM,
  HMOS_VENDOR, ...), which are carved out of the end of USERDATA by `src/repart/hmos-gpt.c`. `hmos-preinit` (the
  ramdisk's `/init`) finds them by name, sets up zram and starts HarmonyOS init. SYSTEM (6.3 GB) is too small for
  the images, so it is not used. The older layout, with image files in `USERDATA/hmosimg/` loop-mounted at boot,
  still works (`storage.mode: "loop"`).
- **Display**: a DRM/KMS composer on exynos-drm (`/dev/dri/card0`) and a buffer allocator that gives scanout buffers
  physically contiguous memory (the DECON has no IOMMU) and everything else dma-buf system heap memory (patch
  `10-display-drm`).
- **GPU**: Mesa panfrost for the Mali-G71 (`/dev/dri/renderD128`), with the dream2lte-mainline G71 derivative fix
  (patch `11-gpu-mesa`).
- **Video decoding**: an OMX core (`src/omx-mfc`, patch `57-mfc-omx`) in place of Huawei's Kirin one, whose H.264 and
  HEVC components run on the MFC through the mainline s5p-mfc V4L2 driver. HarmonyOS's codec service picks them as
  its hardware decoders.
- **Older CPU**: Huawei's libraries use ARMv8.1 LSE atomics; the kernel emulates them when they trap (EL0 undefined
  instruction, `arch/arm64/kernel/lse_emulate.c` in the OHOS patch).
- **WiFi, Bluetooth, audio, video decoder firmware**: kernel modules plus Samsung firmware taken from your phone's own VENDOR
  partition (patch `30-modules-firmware`), a tinyalsa audio HAL (`31-audio`) and a Bluetooth vendor library that
  hands the kernel's `hci0` to the HarmonyOS stack (`35-bluetooth`). The phone's own Bluetooth and WiFi addresses are
  read from EFS at boot.
- **Charger mode** is detected from the S-Boot boot mode that the shim passes in `/chosen/dream2lte,sboot-mode`.

## Building

Step-by-step guide: [docs/BUILD_AND_FLASH.md](docs/BUILD_AND_FLASH.md). You need Linux, about 40 GB of free disk,
the Huawei Pura 70 full OTA zip (`fetchfw.py`), and files from your own phone (made in TWRP, see below). Samsung's
firmware is not redistributable, so it is never shipped here: the build takes it from your phone.

```
tools/fetch_tools.sh                          # erofs tools (reads the OTA)
scripts/flash.sh backup                       # phone in TWRP: stock BOOT, EFS, PERSISTENT, VENDOR -> backup/
#   (or boot_stock.img + VENDOR_stock.img from the dream2lte-bases-1 release, see docs/BUILD_AND_FLASH.md)
scripts/build_kernel.sh                       # kernel + modules -> kernel-out/   (needs the ACPM DVFS firmware)
build/build_display.sh                        # display composer + allocator (needs the OTA sysroot + OH sources)
build/build_omx_mfc.sh                        # MFC video decoder OMX core (needs the Khronos OMX IL 1.1.2 headers)
build/build_ohos.sh                           # audio HAL, Bluetooth library, ...
build/build_mesa.sh                           # Mesa panfrost (or GitHub Actions, docs/GITHUB_ACTIONS.md)
scripts/build_rom.sh --ota update_full_base.zip --stock-boot backup/boot_stock.img
```

Output in `out/`: `system.img`, `vendor.img`, `chip_prod.img`, `sys_prod.img`, `cust.img`, `patch.img`, `boot.img`,
plus `install_clean.sh`, `update_keep_data.sh` and `get_logs.sh`.

## Flashing

The images (about 9 GB) go into six HMOS_* partitions at the end of USERDATA (about 10.4 GiB in all; USERDATA
shrinks from 51 to 41 GB). Setting them up formats USERDATA once and **erases all user data**. SYSTEM is not
touched.

With TWRP only, using `out/flashable/`:
1. Flash `hmos-repartition-dream2lte.zip` (once). It saves the old table to `/cache/hmos-gpt-backup.bin`.
2. Reboot > Recovery.
3. Wipe > Format Data.
4. Flash `HarmonyOS-dream2lte-<build>-1ofN.zip` ... `NofN.zip`, in order.

Later builds need only step 4.

From the PC (adb):

```
scripts/flash.sh repartition   # once, then: adb reboot recovery
scripts/flash.sh check         # does every image fit its partition, does boot.img fit in BOOT?
scripts/flash.sh install       # first time: formats USERDATA (asks for YES), writes the images and BOOT
scripts/flash.sh update        # later builds: replaces the images and boot.img, keeps your data
scripts/flash.sh boot          # only boot.img
scripts/flash.sh restore-boot  # back to the stock kernel
```

Details and how to undo it: docs/BUILD_AND_FLASH.md, section 4.

TWRP on the S8+ has no `/dev/block/by-name`, so the scripts use `/dev/block/platform/11120000.ufs/by-name/`. The boot
shim is built with `DEV_RECOVERY=1`, so a crash or reset of the new kernel lands in TWRP.

## Getting logs

hmos-preinit keeps the kernel log, decoded hilog and periodic snapshots (processes, devices, input, GPU, open files of
the display services) on the CACHE partition. The kernel log of a crashed boot is in pstore. From TWRP:

```
scripts/flash.sh logs          # runs out/get_logs.sh, files appear in out/logs_<date>/
```

## Credits
- tsryzenstech (hmos2sweet)
- duhansysl, MaddisHere (hmos2star2lte)
- proshiv85-byte (dream2lte-mainline: kernel, boot shim, Mesa G71 fix, hardware notes)
- hlong (vendor image, from UN1CA)
- ivanmeler (LineageOS 20 for dream2lte: the boot image whose header and DTBH table are used)
- WollyDev24 (S2MPB02 torch LED driver)
- OpenHarmony (kernel_linux_common_modules qos_auth: thread QoS and authority control, GPL-2.0)
