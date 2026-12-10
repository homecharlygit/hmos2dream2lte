"""Kernel modules (with their dependencies) and the Samsung firmware for them.

Modules: the roots below plus everything modules.dep says they need, copied flat to /vendor/modules and listed in
modules.load in an order where every module comes after its dependencies (insmod has no dependency handling).

Firmware: from the phone's own VENDOR partition (EROFS dump, device.json "stock_vendor"), renamed for mainline:
  brcmfmac: brcm/brcmfmac4361-pcie.{bin,txt,clm_blob}  (Samsung bcmdhd_sta.bin_b0, the module's NVRAM, CLM blob)
  btbcm:    brcm/BCM4347B0.hcd                         (bcm4361B0_<module vendor>.hcd)
  ABOX:     calliope_{sram,dram,iva}.bin, abox/<DSP parameter files>
  s5p-mfc:  s5p-mfc-v11.fw                             (mfc_fw.bin)
Which NVRAM and Bluetooth patch fit depends on the WiFi module ("WIFI" in /efs/FactoryApp/HwPartInform, e.g.
semco_sem_r02j_e32_b0 -> nvram.txt_r02j_b0 + bcm4361B0_semco.hcd): device.json "wifi_nvram" / "bt_hcd".
"""
import os
import shutil
import subprocess

from lib.util import REPO

ROOTS = [
    "brcmfmac", "brcmfmac-wcc", "brcmfmac-cyw", "brcmfmac-bca",   # WiFi (vendor parts exist on newer kernels)
    "hci_uart",                                                    # Bluetooth (BCM protocol built in)
    "snd-soc-dream2lte", "snd-soc-cs47l92", "snd-soc-max98506",    # sound card + its codecs (bound by device)
    "s5p-mfc",                                                     # video decoder
    "aod-emu",                                                     # always-on display clock (src/aod, out of tree)
    "bcm4774",                                                     # sensor hub transport (src/sensorhub, out of tree)
]

ABOX_FILES = ["SoundBoosterParam.bin", "dsm.bin", "dsm_tune.bin", "APBargeIn_AUDIO_SLSI.bin",
              "APBiBF_AUDIO_SLSI.bin", "AP_AUDIO_SLSI.bin"]


def _modules_dir():
    base = os.path.join(REPO, "kernel-out", "modules")
    if not os.path.isdir(base):
        return None
    if os.path.isfile(os.path.join(base, "modules.dep")):
        return base
    vers = [d for d in os.listdir(base) if os.path.isfile(os.path.join(base, d, "modules.dep"))]
    return os.path.join(base, sorted(vers)[-1]) if vers else None


def _name(path):
    return os.path.basename(path)[:-3].replace("_", "-")


def _load_order(mdir, ctx):
    dep = {}
    with open(os.path.join(mdir, "modules.dep")) as fh:
        for line in fh:
            if ":" not in line:
                continue
            mod, deps = line.split(":", 1)
            dep[mod.strip()] = deps.split()
    by_name = {_name(m): m for m in dep}
    order, seen = [], set()

    def visit(m):
        if m in seen:
            return
        seen.add(m)
        for d in dep.get(m, []):
            visit(d)
        order.append(m)

    for r in ROOTS:
        m = by_name.get(r.replace("_", "-"))
        if m:
            visit(m)
        elif r == "bcm4774":
            ctx.warn("  bcm4774 not built (scripts/build_kernel.sh builds src/sensorhub): no sensors")
        elif r == "aod-emu":
            ctx.warn("  aod_emu not built (scripts/build_kernel.sh builds src/aod): the AOD clock will not update")
        elif not r.startswith("brcmfmac-"):
            ctx.warn("  module %s not built (check kernel-out/kernel.config)" % r)
    return order


def _stock_vendor(ctx):
    dev = ctx._b.dev.data
    img = os.path.join(REPO, dev.get("stock_vendor", "backup/VENDOR_stock.img"))
    tree = os.path.join(ctx.work, "stock_vendor")
    if os.path.isdir(os.path.join(tree, "firmware")):
        return tree
    if not os.path.isfile(img):
        return None
    os.makedirs(tree, exist_ok=True)
    subprocess.run(["fsck.erofs", "--extract=" + tree, img], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return tree if os.path.isdir(os.path.join(tree, "firmware")) else None


def apply(ctx):
    v = ctx.vendor
    dev = ctx._b.dev.data

    mdir = _modules_dir()
    if not mdir:
        ctx.warn("  no kernel-out/modules: run scripts/build_kernel.sh (WiFi, Bluetooth and audio stay off)")
    else:
        order = _load_order(mdir, ctx)
        v.add_dir("modules", "0755")
        for m in order:
            v.add_file(os.path.join(mdir, m), "modules/" + os.path.basename(m), "0644")
        v.write("modules/modules.load", ("\n".join(os.path.basename(m) for m in order) + "\n").encode())
        ctx.info("  %d modules from %s" % (len(order), mdir))

    sv = _stock_vendor(ctx)
    if not sv:
        ctx.warn("  no stock VENDOR dump (device.json stock_vendor): no WiFi/Bluetooth/audio firmware")
        return
    fw = os.path.join(sv, "firmware")
    pairs = [
        ("bcmdhd_sta.bin_b0", "brcm/brcmfmac4361-pcie.bin"),
        (dev.get("wifi_nvram", "nvram.txt_r02j_b0"), "brcm/brcmfmac4361-pcie.txt"),
        ("bcmdhd_clm.blob", "brcm/brcmfmac4361-pcie.clm_blob"),
        (dev.get("bt_hcd", "bcm4361B0_semco.hcd"), "brcm/BCM4347B0.hcd"),
        ("calliope_sram.bin", "calliope_sram.bin"),
        ("calliope_dram.bin", "calliope_dram.bin"),
        ("calliope_iva.bin", "calliope_iva.bin"),
        ("mfc_fw.bin", "s5p-mfc-v11.fw"),
    ] + [(f, "abox/" + f) for f in ABOX_FILES]
    if not v.exists("firmware"):
        v.add_dir("firmware", "0755")
    for d in ("firmware/brcm", "firmware/abox"):
        if not v.exists(d):
            v.add_dir(d, "0755", label_from="firmware")
    n = 0
    for src, dst in pairs:
        p = os.path.join(fw, src)
        if not os.path.isfile(p):
            ctx.warn("  firmware %s missing in the VENDOR dump" % src)
            continue
        v.add_file(p, "firmware/" + dst, "0644", label_from="firmware")
        n += 1
    ctx.info("  %d firmware files from %s" % (n, sv))
