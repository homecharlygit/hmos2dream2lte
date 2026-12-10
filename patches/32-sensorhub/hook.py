"""Broadcom's lhd and its Android runtime in /vendor/lhd, and the RAM patch of the BCM4774 sensor hub.

None of it is redistributable, so it is assembled at build time from local files:
  bin/lhd           the phone's own VENDOR dump (device.json "stock_vendor", bin/hw/lhd)
  etc/lhd.conf      the same dump's etc/sensor/lhd.conf, with the power switches of bcm4774.ko (@SPI@, filled in by
                    d2l_lhd.sh) and the data directory /data/vendor/lhd
  bin/linker64, lib64/*.so
                    a minimal bionic runtime (device.json "lhd_runtime", default backup/lhd-runtime.tgz), made from an
                    Android 16 arm64 system image by src/sensorhub/tools/make_lhd_runtime.sh
  lib64/libhardware_legacy.so
                    src/sensorhub/lhd-shim, built here against that runtime's libc (clang + lld)
  /vendor/firmware/bcm4774_patch.txt
                    the RAM patch bcm4774.ko serves on /dev/bbd_patch (device.json "bcm4774_patch": a ready file, or
                    Samsung's bbd_patch_file_dream_p.h from the S8 kernel source, converted by
                    tools/bcm4774_patch.py)
"""
import os
import subprocess
import tarfile
import tempfile

from lib.util import REPO

PATCH_HEADER = "ref/s8-kernel/drivers/sensorhub/brcm/bbdpl/bbd_patch_file_dream_p.h"


def _stock_vendor(ctx):
    """The VENDOR dump extracted by patch 30 (or here, if 30 is not selected)."""
    dev = ctx._b.dev.data
    tree = os.path.join(ctx.work, "stock_vendor")
    if os.path.isdir(os.path.join(tree, "etc")):
        return tree
    img = os.path.join(REPO, dev.get("stock_vendor", "backup/VENDOR_stock.img"))
    if not os.path.isfile(img):
        return None
    os.makedirs(tree, exist_ok=True)
    subprocess.run(["fsck.erofs", "--extract=" + tree, img], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return tree if os.path.isdir(os.path.join(tree, "etc")) else None


def _conf(src):
    out = []
    for line in open(src, encoding="latin-1").read().splitlines():
        k = line.split("=", 1)[0].strip()
        if k == "GpioNPowerPath":
            line = "GpioNPowerPath=@SPI@/mcu_power"
        elif k == "GpioNStdbyPath":
            line = "GpioNStdbyPath=@SPI@/gps_pwr_en"
        elif k == "Log":
            line = "Log=stdout"           # d2l_lhd.sh keeps it in /data/vendor/lhd/lhd.log
        elif k == "LogDirectory":
            line = "LogDirectory=@DATA@/log"
        elif k == "NvStorageDir":
            line = "NvStorageDir=@DATA@/nv/"
        out.append(line)
    return ("\n".join(out) + "\n").encode("latin-1")


def _shim(ctx, libc, outdir):
    build = os.path.join(REPO, "src", "sensorhub", "lhd-shim", "build.sh")
    r = subprocess.run(["sh", build, libc, outdir], capture_output=True, text=True)
    lib = os.path.join(outdir, "libhardware_legacy.so")
    if r.returncode != 0 or not os.path.isfile(lib):
        ctx.warn("  libhardware_legacy stand-in did not build: %s" % (r.stderr.strip() or r.stdout.strip()))
        return None
    return lib


def _patch_file(ctx, dev, tmp):
    src = os.path.join(REPO, dev.get("bcm4774_patch", PATCH_HEADER))
    if not os.path.isfile(src):
        return None
    if not src.endswith(".h"):
        return src
    out = os.path.join(tmp, "bcm4774_patch.txt")
    r = subprocess.run(["python3", os.path.join(REPO, "tools", "bcm4774_patch.py"), src, out],
                       capture_output=True, text=True)
    return out if r.returncode == 0 and os.path.isfile(out) else None


def apply(ctx):
    v = ctx.vendor
    dev = ctx._b.dev.data
    tmp = tempfile.mkdtemp(dir=ctx.work)

    fw = _patch_file(ctx, dev, tmp)
    if fw:
        if not v.exists("firmware"):
            v.add_dir("firmware", "0755")
        v.add_file(fw, "firmware/bcm4774_patch.txt", "0644", label_from="firmware")
        ctx.info("  sensor hub RAM patch: %d bytes" % os.path.getsize(fw))
    else:
        ctx.warn("  no sensor hub RAM patch (device.json bcm4774_patch / %s): the hub cannot boot" % PATCH_HEADER)

    sv = _stock_vendor(ctx)
    lhd = sv and os.path.join(sv, "bin", "hw", "lhd")
    conf = sv and os.path.join(sv, "etc", "sensor", "lhd.conf")
    rt = os.path.join(REPO, dev.get("lhd_runtime", "backup/lhd-runtime.tgz"))
    if not (lhd and os.path.isfile(lhd) and os.path.isfile(conf)):
        ctx.warn("  no lhd in the stock VENDOR dump (device.json stock_vendor): no sensors")
        return
    if not os.path.isfile(rt):
        ctx.warn("  no lhd runtime %s (src/sensorhub/tools/make_lhd_runtime.sh <Android 16 system.img>): no sensors"
                 % rt)
        return
    rtdir = os.path.join(tmp, "runtime")
    with tarfile.open(rt) as t:
        t.extractall(rtdir, filter="data")
    shim = _shim(ctx, os.path.join(rtdir, "lib64", "libc.so"), tmp)
    if not shim:
        return

    v.add_dir("lhd/bin", "0755", label_from="bin")
    v.add_dir("lhd/lib64", "0755", label_from="lib64")
    v.add_dir("lhd/etc", "0755", label_from="etc")
    v.add_file(lhd, "lhd/bin/lhd", "0755", label_from="bin")
    v.add_file(os.path.join(rtdir, "bin", "linker64"), "lhd/bin/linker64", "0755", label_from="bin")
    libs = sorted(f for f in os.listdir(os.path.join(rtdir, "lib64")) if f.endswith(".so"))
    for f in libs:
        v.add_file(os.path.join(rtdir, "lib64", f), "lhd/lib64/" + f, "0644", label_from="lib64")
    v.add_file(shim, "lhd/lib64/libhardware_legacy.so", "0644", label_from="lib64")
    v.write("lhd/etc/lhd.conf", _conf(conf))
    ctx.info("  lhd + bionic runtime (%d libraries) in /vendor/lhd" % (len(libs) + 1))
