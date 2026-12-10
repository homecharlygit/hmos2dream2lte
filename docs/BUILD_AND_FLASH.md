# Build and flash (Galaxy S8+ / dream2lte)

Status: boots HarmonyOS to the lock screen and launcher on an SM-G955F. Read each script before you run it,
because they write to partitions. The build needs Linux. The phone is flashed from TWRP with adb.

## 0. What you need

| For | Packages (Debian/Ubuntu names) |
|---|---|
| kernel | `git make gcc gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu bc bison flex libssl-dev libelf-dev python3 device-tree-compiler lz4` |
| images | `e2fsprogs` (>= 1.43), `python3`, `gcc-aarch64-linux-gnu` (hmos-preinit), `curl` |
| flashing | `adb`, TWRP on the phone |
| disk | about 25 GB for the images, 8 GB for the kernel tree and build |
| OTA | the Huawei Pura 70 full OTA zip (`update_full_base.zip`, see `fetchfw.py`) |
| firmware | `exynos8895_acpm_dvfs.fw` from Samsung's S8/S8+ kernel source (see docs/KERNEL.md) |

## 1. Kernel (`scripts/build_kernel.sh`)

```
mkdir -p kernel-build/firmware
aarch64-linux-gnu-objcopy -I ihex -O binary <samsung-src>/firmware/exynos8895_acpm_dvfs.fw.ihex \
    kernel-build/firmware/exynos8895_acpm_dvfs.fw
scripts/build_kernel.sh --configure      # quick check: clone, patch, configure
scripts/build_kernel.sh                  # full build -> kernel-out/shim.bin (+ Image, dtb, kernel.config)
```

The script clones dream2lte-mainline at a fixed revision, fetches the mainline base, applies the device patches and
`src/kernel-dream2lte/0001-ohos-support-mainline.patch`, then merges `defconfig`, `dream2lte.fragment`,
`src/kernel-dream2lte/ohos.fragment` and the command line from `devices/dream2lte/device.json`. It checks the
result, builds Image and DTB, and wraps them in the boot shim. A rebuild reuses the tree in `kernel-build/`.

- `ACPM_FW=none` builds without the DVFS firmware. It boots, but at bootloader clocks only.
- `DEV_RECOVERY=1` (the default) makes every reset of this kernel land in TWRP. Use `DEV_RECOVERY=0` once it
  boots reliably.
- To change kernel options (`loglevel`, `enforcing`, ...), edit `kernel_cmdline` in device.json and rebuild. S-Boot's
  command line never reaches the kernel.

## 2. Prepare the phone and back up

Boot TWRP, enable adb, then:

```
scripts/flash.sh backup        # boot_stock.img (+ EFS, PERSISTENT, VENDOR_stock.img) -> ./backup/
```

`backup/boot_stock.img` is needed in step 3, because S-Boot requires the Samsung DTBH table that it contains.
`backup/VENDOR_stock.img` is where patch `30-modules-firmware` takes the WiFi, Bluetooth, audio and video decoder
firmware from.

Sensors (patch `32-sensorhub`) also need Broadcom's `lhd` (taken from `backup/VENDOR_stock.img`), an Android bionic
runtime for it, and the hub's RAM patch. The runtime comes from any Android 16 arm64 system image (ext4):

```
src/sensorhub/tools/make_lhd_runtime.sh <system.img>   # -> backup/lhd-runtime.tgz
```

The RAM patch is converted from Samsung's S8 kernel source (`ref/s8-kernel`, see docs/SENSORS_PLAN.md) or taken
from a ready file named by device.json `bcm4774_patch`. None of these files may be published.

Without a phone backup, take both from the
[dream2lte-bases-1 release](https://github.com/homecharlygit/hmos2dream2lte/releases/tag/dream2lte-bases-1) (S8+ only).
They are the images this project was built with: a boot image based on ivanmeler's LineageOS 20, with the kernel
blanked out so only the header and DTBH table are left, and hlong's EROFS vendor (from UN1CA):

```
cp boot-base-dream2lte.img backup/boot_stock.img
cp vendor-hlong-dream2lte.img backup/VENDOR_stock.img
```
 Which WiFi NVRAM and Bluetooth patch
file fit depends on the WiFi module of your unit (`WIFI` in `/efs/FactoryApp/HwPartInform`); set `wifi_nvram` and
`bt_hcd` in `devices/dream2lte/device.json` if yours is not semco r02j.
`backup/` holds your IMEI and MAC addresses (EFS): never publish it.

**Where the images go:** SYSTEM (about 6.3 GB) is too small for the roughly 9 GB of images. The default layout
(`storage.mode: "partitions"` in `devices/dream2lte/device.json`) carves six partitions out of the end of
**USERDATA**: HMOS_SYSTEM 5120 MiB, HMOS_SYS_PROD 2816, HMOS_VENDOR 1280, HMOS_CHIP_PROD 1024, HMOS_CUST 256 and
HMOS_PATCH 128, about 10.4 GiB in all. USERDATA keeps its start sector and shrinks from about 51 GB to 41 GB.
Nothing else moves. hmos-preinit finds the partitions by GPT name (`hmos.partprefix=HMOS_`).

The repartition is done by `src/repart/hmos-gpt.c`, a small static GPT editor (TWRP has no sgdisk). It only acts
when the last partition is USERDATA starting at sector 2357888 (4 KiB sectors), the layout of the unit this was
made on. On any other layout it changes nothing. It rewrites the primary and backup GPT with fresh CRCs and saves
the old table to `/cache/hmos-gpt-backup.bin` first. If the partitions already exist, it does nothing.

The old layout (`storage.mode: "loop"`: image files in `USERDATA/hmosimg`, loop-mounted by hmos-preinit) still
works for phones that are not repartitioned. See `_note_loop` in device.json.

After the repartition, USERDATA has to be formatted once, which **erases all user data**. Copy off anything you
want to keep first. SYSTEM is not touched. Keep the stock firmware for your model: Odin with the stock PIT puts the
original partition table back.

## 3. Build the images (`scripts/build_rom.sh`)

```
scripts/build_rom.sh --ota /path/update_full_base.zip --stock-boot backup/boot_stock.img
```

This extracts the OTA, converts the EROFS partitions to ext4 and applies the active patches. It then builds
hmos-preinit and writes `boot.img` from your stock header and DTBH, with `kernel-out/shim.bin` as the kernel.
`lib/builder.py` checks the 16 MiB ramdisk limit and the 40 MiB BOOT size. Output in `out/`: `system.img`,
`vendor.img`, ... `boot.img`, plus the install and log scripts.

Patches `10-display-drm` and `11-gpu-mesa` need libraries you build separately:
- `build/build_display.sh` (or `build/build_ohos.sh`) for the composer and allocator. It needs the OTA sysroot
  (`build/make_sysroot.sh`) and the OpenHarmony sources (`build/fetch_oh_sources.sh`).
- `build/build_mesa.sh` for Mesa panfrost, or the GitHub Actions workflow (docs/GITHUB_ACTIONS.md).

## 4. Flash

**With TWRP only (no PC needed after copying the zips).** `out/flashable/` holds:
- `hmos-repartition-dream2lte.zip`: adds the HMOS_* partitions (once per phone).
- `HarmonyOS-dream2lte-<build>-<i>of<n>.zip`: writes the images (in parts below 4 GiB, no zip64 since TWRP here cannot read it, and they fit on
  FAT32), and the last part writes boot.img. Every chunk is checked with md5 after writing. The zips never touch
  /data.

First time:
1. Flash `hmos-repartition-dream2lte.zip`, then keep a copy of the old table on the PC:
   `adb pull /cache/hmos-gpt-backup.bin`.
2. Reboot > Recovery. The kernel only sees the new partitions after a reboot.
3. Wipe > Format Data, type yes. USERDATA is smaller now, so its old file system is invalid.
4. Copy the HarmonyOS zips to the phone (MTP or `adb push`) and flash all parts in order, in one recovery session.
   TWRP can queue them.
5. Reboot.

Later builds: flash only the HarmonyOS zips. User data is kept.

**From the PC over adb:**

```
scripts/flash.sh repartition   # once: same as the repartition zip (asks for YES, saves backup/gpt_before_hmos.bin)
adb reboot recovery
scripts/flash.sh check         # does every image fit its HMOS_* partition, does boot.img fit BOOT?
scripts/flash.sh install       # formats USERDATA (asks for YES), writes the images and BOOT
```

`install` pushes each image to a staging folder on USERDATA, dd's it to its partition and compares md5. Later
builds: `scripts/flash.sh update` does the same without formatting, and `scripts/flash.sh boot` writes only
boot.img. To go back to the stock kernel, run `scripts/flash.sh restore-boot`.

Undo the repartition before installing:
`adb push backup/gpt_before_hmos.bin /tmp/ && adb shell /cache/hmos-gpt /dev/block/sda restore /tmp/gpt_before_hmos.bin`,
reboot to recovery, then Format Data.

## Galaxy S8 (SM-G950F, dreamlte)

Not yet tested on a phone. The S8 has the S8+ board: same SoC, PMIC, charger, fuel gauge, haptic chip, Wi-Fi and
Bluetooth, audio codec, and a 1440×2960 panel that S-Boot sets up. `devices/dreamlte/device.json` and the kernel
DTB `exynos8895-dreamlte.dts` cover the differences, taken from Samsung's dreamlte device tree:

| | S8+ | S8 |
|---|---|---|
| Touchscreen | STM FTS8 at 0x49 | Samsung S6SY761 at 0x48 (some units: STM FTS9 at 0x49; both nodes are present, the missing chip fails its probe) |
| Touch AVDD (LDO35) | 3.3 V | 3.0 V |
| Battery | 3500 mAh | 3000 mAh |
| Haptic PWM period | 48828 ns | 42317 ns |
| Panel | 69 × 142 mm | 64 × 132 mm |

Double tap to wake works the same way as on the S8+: the S6SY761 driver keeps sensing and wakes the system.

Every command takes the device:

```
DEVICE=dreamlte scripts/build_kernel.sh           # -> kernel-out/dreamlte/shim.bin (same Image, S8 DTB)
DEVICE=dreamlte scripts/flash.sh backup           # S8 in TWRP -> backup/dreamlte/ (boot, EFS, VENDOR)
DEVICE=dreamlte scripts/flash.sh gpt              # prints the partition table
scripts/build_rom.sh --device dreamlte --ota <OTA> --stock-boot backup/dreamlte/boot_stock.img --out out_s8
```

The scripts refuse a phone whose bootloader is not a G950. Before the first repartition, set
`storage.shrink.start` in `devices/dreamlte/device.json` to USERDATA's first sector, as printed by `flash.sh gpt`.
USERDATA has to be the last partition. Until that value is set, the build makes the HarmonyOS zips but no
repartition zip. Check the Wi-Fi module too (`WIFI` in `/efs/FactoryApp/HwPartInform`); if it is not semco
r02j like the S8+ unit, set `wifi_nvram` and `bt_hcd` to match.

## 5. First boot and logs

What a healthy first stage looks like:

1. The shim starts the mainline kernel. Kernel messages appear on the panel (`console=tty0`, through the exynos-drm
   fbdev).
2. hmos-preinit maps the images and starts HarmonyOS init.
3. With `DEV_RECOVERY=1`, any panic or reset brings you back to TWRP.

In TWRP:

```
scripts/flash.sh logs          # runs out/get_logs.sh, files appear in ./logs/
```

What to look for:
- In the CACHE log: `starting (HarmonyOS userspace, stage 1)`, `images from ... (ext4)`, and one
  `mapped <name> -> /dev/block/sdaNN (HMOS_<NAME>)` line per partition (`/dev/block/loopN` in the loop layout).
- `/sys/fs/pstore`: the kernel log of the previous boot, for a panic or a reset.

Quick fixes
- Back in TWRP right away with nothing in pstore: the shim or the kernel did not start. Check that boot.img was
  built with your own `--stock-boot` (DTBH), and that the ramdisk is under 16 MiB.
- `image partition USERDATA not found`: the partition names differ, so fix `devices/dream2lte/device.json`.
- `Can't mount, would change RO state` for `/data` in kmsg: preinit mounted USERDATA read-only, which means
  `hmos.imghostrw=1` is missing from `/hmos.conf`.
- No `/dev/block/by-name` in HarmonyOS: `default_boot_device=` does not match the UFS path in sysfs
  (`ls /sys/devices/platform/soc@0/`).
- Black screen with init running: boot once with `hmos.fbtest=1` (`tools/repack_boot.py --set hmos.fbtest=1`). Colour
  bars prove that exynos-drm, the panel and the backlight work. If they do, the problem is in the composer or Mesa.
