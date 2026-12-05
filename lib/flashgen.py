"""Install scripts written next to the generated images (Windows .bat and Linux .sh).

The phone has no Android "super" partition. Two layouts (device.json storage.mode):
  loop:       the partition images (system.img, vendor.img, ...) are plain files inside one big ext4 host
              partition (storage.host_partition) and hmos-preinit attaches them as loop devices at boot.
              Installing: recovery (TWRP/OrangeFox, adb) -> format the host partition -> push the images ->
              write boot.img.
  partitions: the phone was repartitioned (hmos-gpt, repartition TWRP zip): every image has its own GPT
              partition <prefix><NAME>. Installing: push each image to a staging folder in USERDATA, dd it to
              its partition, check it, write boot.img. The TWRP zips in flashable/ do the same without a PC.
No fastboot, no LP metadata.

The scripts are generated, not yet tested on a phone: read them before running them.
"""
import os
import shutil

from .util import REPO, die, info

HMOS_PARTS = ["system", "vendor", "chip_prod", "sys_prod", "cust", "patch", "version", "preload"]



def _find(var, name):
    return ['%s=$(adb shell "ls /dev/block/by-name/%s /dev/block/bootdevice/by-name/%s /dev/block/platform/*/by-name/%s 2>/dev/null | head -n 1" | tr -d \'\\r\')'
            % (var, name, name, name)]


def _sh_body_partitions(dev, parts, clean):
    ud, boot = dev.part_name("userdata"), dev.part_name("boot")
    s = _find("U", ud) + _find("B", boot) + _find("S", dev.image_partition("system")) + [
        '[ -n "$U" ] && [ -n "$B" ] || { echo "partitions %s/%s not found: is this the %s in recovery?"; exit 1; }'
        % (ud, boot, dev.name),
        '[ -n "$S" ] || { echo "%s not found: repartition first (flashable/hmos-repartition-%s.zip or scripts/flash.sh '
        'repartition), then reboot to recovery"; exit 1; }' % (dev.image_partition("system"), dev.name),
        'echo "userdata: $U   boot: $B"',
        # TWRP keeps /data (and /sdcard on top of it) mounted
        'adb shell "twrp unmount /data >/dev/null 2>&1; umount /sdcard /data /mnt/hmos 2>/dev/null; true"']
    if clean:
        s.append('adb shell "mke2fs -t ext4 -F -L data $U" || exit 1')
    s.append('adb shell "mkdir -p /mnt/hmos && mount -t ext4 $U /mnt/hmos && mkdir -p /mnt/hmos/hmos-staging" || '
             '{ echo "cannot mount %s: after the repartition it must be formatted once (install, or TWRP Format Data)"; exit 1; }' % ud)
    for p in parts:
        gp = dev.image_partition(p)
        s += _find("P", gp)
        s += ['[ -n "$P" ] || { echo "partition %s not found"; exit 1; }' % gp,
              'SZ=$(stat -c %%s "$OUT/%s.img"); SUM=$(md5sum < "$OUT/%s.img" | cut -d" " -f1)' % (p, p),
              'echo "%s.img -> $P"; adb push "$OUT/%s.img" /mnt/hmos/hmos-staging/%s.img || exit 1' % (p, p, p),
              'adb shell "dd if=/mnt/hmos/hmos-staging/%s.img of=$P bs=1048576 2>/dev/null && sync && '
              'rm /mnt/hmos/hmos-staging/%s.img" || exit 1' % (p, p),
              'GOT=$(adb shell "head -c $SZ $P | md5sum" | cut -d" " -f1)',
              '[ "$GOT" = "$SUM" ] || { echo "%s: checksum mismatch after writing"; exit 1; }' % gp]
    s += ['adb shell "rmdir /mnt/hmos/hmos-staging; sync; umount /mnt/hmos"',
          'adb push "$OUT/boot.img" /tmp/boot.img && adb shell "dd if=/tmp/boot.img of=$B bs=4096 && sync" || exit 1']
    return s


def _sh_body(dev, parts, clean):
    if dev.storage_mode == "partitions":
        return _sh_body_partitions(dev, parts, clean)
    host, d = dev.host_partition, dev.image_dir
    s = ['H=$(adb shell "ls /dev/block/by-name/%s /dev/block/bootdevice/by-name/%s /dev/block/platform/*/by-name/%s 2>/dev/null | head -n 1" | tr -d \'\\r\')'
         % (host, host, host),
         '[ -n "$H" ] || { echo "partition %s not found: list /dev/block/by-name from recovery and fix devices/%s/device.json"; exit 1; }'
         % (host, dev.name),
         'B=$(adb shell "ls /dev/block/by-name/%s /dev/block/bootdevice/by-name/%s /dev/block/platform/*/by-name/%s 2>/dev/null | head -n 1" | tr -d \'\\r\')'
         % (dev.part_name("boot"), dev.part_name("boot"), dev.part_name("boot")),
         '[ -n "$B" ] || { echo "boot partition not found"; exit 1; }',
         'echo "host partition: $H   boot partition: $B"']
    if dev.host_is_data:
        # TWRP keeps /data (and /sdcard on top of it) mounted: release it before formatting or mounting again
        s.append('adb shell "twrp unmount /data >/dev/null 2>&1; umount /sdcard /data 2>/dev/null; true"')
    if clean:
        s.append('adb shell "umount /mnt/hmos 2>/dev/null; mke2fs -t ext4 -F -L %s $H" || exit 1'
                 % ("data" if dev.host_is_data else "hmosimg"))
    s += ['adb shell "mkdir -p /mnt/hmos && mount -t %s $H /mnt/hmos && mkdir -p /mnt/hmos/%s" || exit 1' % (dev.host_fs, d)]
    for p in parts:
        s.append('echo "pushing %s.img"; adb push "$OUT/%s.img" /mnt/hmos/%s/%s.img.new && '
                 'adb shell "mv /mnt/hmos/%s/%s.img.new /mnt/hmos/%s/%s.img" || exit 1' % (p, p, d, p, d, p, d, p))
    s += ['adb shell "sync; umount /mnt/hmos"',
          'adb push "$OUT/boot.img" /tmp/boot.img && adb shell "dd if=/tmp/boot.img of=$B bs=4096 && sync" || exit 1']
    return s


def write(out, parts, summary, dev):
    parts = [p for p in HMOS_PARTS if p in parts]
    ud = dev.part_name("userdata")
    ud_fs = (dev.parts.get("userdata") or {}).get("fs", "ext4")

    if dev.storage_mode == "partitions":
        sizes = dev.part_sizes
        for p in parts:
            if p not in sizes:
                die("%s.img has no partition: add %s to storage.sizes_mib in devices/%s/device.json" % (p, p, dev.name))
            sz = os.path.getsize(os.path.join(out, p + ".img"))
            if sz > sizes[p] * 1048576:
                die("%s.img (%d MiB) is larger than %s (%d MiB)" % (p, sz >> 20, dev.image_partition(p), sizes[p]))
        head = ["# CLEAN INSTALL: formats %s (ALL user data), writes the images to the %s* partitions and boot.img."
                % (ud, dev.part_prefix),
                "# Phone repartitioned (hmos-gpt) and in recovery (TWRP) with adb."]
        warn = "This ERASES ALL USER DATA on %s (internal storage, photos, apps)." % ud
        done = 'echo "Done. Reboot the phone."'
    elif dev.host_is_data:
        head = ["# CLEAN INSTALL: formats '%s' (user data AND image host, %s), pushes the images, writes boot.img."
                % (dev.host_partition, dev.host_fs),
                "# Phone in recovery (TWRP/OrangeFox) with adb. Do NOT use Format Data afterwards: it deletes the images."]
        warn = "This ERASES ALL USER DATA on %s (internal storage, photos, apps)." % dev.host_partition
        done = 'echo "Done. Reboot the phone (do not format data in the recovery)."'
    else:
        head = ["# CLEAN INSTALL: formats the '%s' partition (%s) and writes boot.img." % (dev.host_partition, dev.host_fs),
                "# Phone in recovery (TWRP/OrangeFox) with adb. Afterwards wipe/format DATA in the recovery",
                "# (%s must be a fresh %s) before the first boot." % (ud, ud_fs)]
        warn = "This ERASES the %s partition (Android system)." % dev.host_partition
        done = 'echo "Done. Format data in the recovery now, then reboot."'
    sh = ["#!/bin/sh", "# GENERATED for %s - not yet tested on a phone." % dev.title] + head + [
          'OUT=$(dirname "$0")',
          'printf "%s Type YES to continue: "; read OK; [ "$OK" = YES ] || exit 1' % warn,
          "adb wait-for-recovery"] + _sh_body(dev, parts, True) + [done]
    open(os.path.join(out, "install_clean.sh"), "w").write("\n".join(sh) + "\n")

    up = ["#!/bin/sh", "# GENERATED for %s - not yet tested on a phone." % dev.title,
          "# UPDATE: replaces the images and boot.img, keeps user data (%s is not formatted)."
          % (ud if dev.storage_mode == "partitions" else "host partition"),
          'OUT=$(dirname "$0")', "adb wait-for-recovery"] + _sh_body(dev, parts, False) + ['echo Done.']
    open(os.path.join(out, "update_keep_data.sh"), "w").write("\n".join(up) + "\n")

    # Windows: a thin wrapper that runs the .sh through WSL/Git Bash, so there is one place to maintain.
    for name in ("install_clean", "update_keep_data"):
        open(os.path.join(out, name + ".bat"), "w", newline="").write(
            "@echo off\r\nREM Runs the shell script with Git Bash or WSL (adb must be in PATH there).\r\n"
            "where bash >nul 2>&1 || (echo bash not found: install Git for Windows or WSL & exit /b 1)\r\n"
            "bash \"%~dp0" + name + ".sh\"\r\n")

    for f in ("get_logs.sh", "get_logs.bat"):
        text = open(os.path.join(REPO, "flash", f), newline="").read()
        text = text.replace("by-name/cache", "by-name/" + (dev.part_name("cache") or "cache"))
        text = text.replace("by-name/userdata", "by-name/" + ud)
        text = text.replace("-t f2fs", "-t " + ud_fs)
        open(os.path.join(out, f), "w", newline="").write(text)
    for f in os.listdir(out):
        if f.endswith(".sh"):
            os.chmod(os.path.join(out, f), 0o755)

    with open(os.path.join(out, "BUILD_INFO.txt"), "w") as fh:
        fh.write(summary)
    info("install_clean.(sh|bat), update_keep_data.(sh|bat), get_logs.(sh|bat), BUILD_INFO.txt")
    if dev.storage_mode == "partitions":
        from . import twrpzip
        twrpzip.write(out, parts, dev)
