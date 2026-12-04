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
`backup/VENDOR_stock.img` (the stock VENDOR partition) is where patch `30-modules-firmware` takes the WiFi, Bluetooth,
audio and video decoder firmware from: Samsung's firmware is not redistributable. Which WiFi NVRAM and Bluetooth patch
file fit depends on the WiFi module of your unit (`WIFI` in `/efs/FactoryApp/HwPartInform`); set `wifi_nvram` and
`bt_hcd` in `devices/dream2lte/device.json` if yours is not semco r02j.
`backup/` holds your IMEI and MAC addresses (EFS): never publish it.

**Where the images go:** SYSTEM (about 6.3 GB) is too small for the roughly 11 GB of images, so they are stored as
files in **USERDATA** (`hmosimg/`), which HarmonyOS also uses as `/data`. hmos-preinit mounts USERDATA read-write
(`hmos.imghostrw=1`) to attach the images. init's later `/data` mount then shares that mount, so `/data` gets no
fsck at boot. No repartitioning is needed.

The clean install **formats USERDATA and erases all user data**, so copy off anything you want to keep first.
SYSTEM is not touched. Keep the stock firmware for your model so you can go back with Odin.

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

```
scripts/flash.sh check         # do the images fit in USERDATA, does boot.img fit in BOOT?
scripts/flash.sh install       # first time: formats USERDATA (asks for YES), pushes the images, writes BOOT
# then reboot. Do NOT use TWRP's Wipe -> Format Data: it deletes the images.
```

Later builds: `scripts/flash.sh update` writes the images and boot.img without formatting anything, and
`scripts/flash.sh boot` writes only boot.img (new kernel or ramdisk). To go back to the stock kernel, run
`scripts/flash.sh restore-boot`.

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
  `mapped <name> -> /dev/block/loopN` line per image.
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
