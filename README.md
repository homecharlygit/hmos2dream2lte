# hmos2dream2lte

HarmonyOS 5 (OpenHarmony) userspace from a Huawei Pura 70 OTA, repackaged for the **Samsung Galaxy S8+ (SM-G955F,
dream2lte, Exynos 8895)** on a **mainline Linux 7.3 kernel**
([proshiv85-byte/dream2lte-mainline](https://github.com/proshiv85-byte/dream2lte-mainline)).

Forked from [MaddisHere/hmos2star2lte](https://github.com/MaddisHere/hmos2star2lte), which is a fork of
[tsryzenstech/hmos2sweet](https://github.com/tsryzenstech/hmos2sweet) (Apache-2.0, see NOTICE.md).

This is an early prototype. It boots to the lock screen and the launcher, but it is not stable and is not a daily
driver. Keep TWRP and a backup of your stock firmware.

## Status

| Feature | Status |
| --- | --- |
| Kernel (mainline 7.3 + dream2lte-mainline + OHOS patch) | ✅ Boots HarmonyOS |
| Boot to lock screen / launcher | ✅ Works (first boot takes a few minutes) |
| Display (DRM/KMS composer on exynos-drm) | ✅ Works, 1440x2960 at 60 Hz |
| GPU (Mesa panfrost, Mali-G71) | ✅ render_service draws on the GPU (OpenGL ES) |
| Touchscreen (STM FTS8), buttons | ✅ Works, including after sleep and double-tap-to-wake |
| Memory (4 GB) | ✅ zram swap from hmos-preinit, unneeded Huawei apps removed |
| WiFi (BCM4361, brcmfmac) | ✅ Scans and connects (2.4 and 5 GHz), survives sleep |
| Bluetooth (BCM4361, hci_bcm) | ✅ Finds devices, uses the phone's own address from EFS |
| Audio: loudspeaker, headphone jack | ✅ ABOX + CS47L93 + MAX98506, tinyalsa HAL, works after sleep |
| Battery level (MAX77865 fuel gauge) | ✅ Real level and charging state |
| Vibration (MAX77865 haptic) | ✅ `/sys/class/leds/vibrator` for the HarmonyOS vibrator HAL |
| Status bar / live-view capsule | ✅ Laid out for a screen without a camera hole |
| hdc (USB debugging) | ✅ `hdc shell`, `hdc file`, `uinput` from a PC; Developer Mode is on at every boot |
| Always-on display | 🔧 Panel stays on with the AOD screen, but the clock does not update yet (HarmonyOS expects Huawei's sensorhub `/dev/aod`) |
| Microphones, earpiece, calls, SMS | ❌ Not supported by the mainline kernel yet |
| Cameras, sensors, fingerprint, NFC, GPS | ❌ No |
| Hardware video decoding (MFC) | ❌ The kernel driver works, HarmonyOS has no codec HAL for it yet |

See [docs/PORTING_STATUS.md](docs/PORTING_STATUS.md) for the details of each part, and
[docs/KERNEL.md](docs/KERNEL.md) for the kernel side.

## How it works

- **Kernel**: mainline 7.3 with the dream2lte-mainline patches and `src/kernel-dream2lte/0001-ohos-support-mainline.patch`
  (ashmem, access token id, binder sender info, fs emulation, fs-verity stub, memcg v1 knobs, DRM auth, a `uname`
  release override, a touchscreen resume fix, bring-up switches). S-Boot starts it through the dream2lte boot shim
  (`kernel-out/shim.bin`). The command line is built into the kernel (`kernel_cmdline` in
  `devices/dream2lte/device.json`).
- **Images**: the HarmonyOS partitions are ext4 image files in `USERDATA/hmosimg/`. `hmos-preinit` (the ramdisk's
  `/init`) loop-mounts them, sets up zram and starts HarmonyOS init. USERDATA is also HarmonyOS's `/data`. SYSTEM
  (6.3 GB) is too small for the images, so it is not used.
- **Display**: a DRM/KMS composer on exynos-drm (`/dev/dri/card0`) and a buffer allocator that gives scanout buffers
  physically contiguous memory (the DECON has no IOMMU) and everything else dma-buf system heap memory (patch
  `10-display-drm`).
- **GPU**: Mesa panfrost for the Mali-G71 (`/dev/dri/renderD128`), with the dream2lte-mainline G71 derivative fix
  (patch `11-gpu-mesa`).
- **WiFi, Bluetooth, audio, video decoder**: kernel modules plus Samsung firmware taken from your phone's own VENDOR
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
scripts/build_kernel.sh                       # kernel + modules -> kernel-out/   (needs the ACPM DVFS firmware)
build/build_display.sh                        # display composer + allocator (needs the OTA sysroot + OH sources)
build/build_ohos.sh                           # audio HAL, Bluetooth library, ...
build/build_mesa.sh                           # Mesa panfrost (or GitHub Actions, docs/GITHUB_ACTIONS.md)
scripts/build_rom.sh --ota update_full_base.zip --stock-boot backup/boot_stock.img
```

Output in `out/`: `system.img`, `vendor.img`, `chip_prod.img`, `sys_prod.img`, `cust.img`, `patch.img`, `boot.img`,
plus `install_clean.sh`, `update_keep_data.sh` and `get_logs.sh`.

## Flashing

The images (about 9 GB) go into **USERDATA** (`hmosimg/`). The first install formats USERDATA and **erases all user
data**. After that, **never use TWRP's Wipe -> Format Data**: it deletes the images too. SYSTEM is not touched.

```
scripts/flash.sh check         # do the images fit, does boot.img fit in BOOT?
scripts/flash.sh install       # first time: formats USERDATA (asks for YES), pushes the images, writes BOOT
scripts/flash.sh update        # later builds: replaces the images and boot.img, keeps your data
scripts/flash.sh boot          # only boot.img
scripts/flash.sh restore-boot  # back to the stock kernel
```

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
