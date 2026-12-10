#!/bin/bash
# Build the Galaxy S8+ (dream2lte) / S8 (dreamlte) mainline kernel for HarmonyOS (Exynos 8895).
#
#   scripts/build_kernel.sh                 # fetch, patch, configure, build -> kernel-out/shim.bin (+ Image, dtb)
#   DEVICE=dreamlte scripts/build_kernel.sh # Galaxy S8: same Image, its own DTB -> kernel-out/dreamlte/shim.bin
#   scripts/build_kernel.sh --configure     # stop after the configuration (fast check)
#
# The kernel is proshiv85-byte/dream2lte-mainline (Linux 7.3 + its patches/) with the OpenHarmony patch from
# src/kernel-dream2lte on top. S-Boot cannot boot a mainline Image directly: the result is the dream2lte boot shim
# (shim.bin) carrying the Image and the DTB. scripts/build_rom.sh puts it into boot.img as the "kernel", next to the
# HarmonyOS ramdisk and the Samsung DTBH table of the phone's own boot.img.
#
# Environment (all optional):
#   KERNEL_WORK   work directory                     (default: <repo>/kernel-build)
#   D2L_REPO      dream2lte-mainline git URL         (default: https://github.com/proshiv85-byte/dream2lte-mainline)
#   D2L_REV       its commit                         (default: the one the OHOS patch was made against)
#   ACPM_FW       exynos8895_acpm_dvfs.fw (Samsung's APM DVFS plugin, see docs/KERNEL.md). Without it CPU and GPU
#                 stay at the bootloader clocks. ACPM_FW=none builds without it on purpose.
#   DEVICE        devices/<name>/device.json: command line and DTB ("dtb"); default: dream2lte. Output goes to
#                 kernel-out/ for dream2lte and kernel-out/<name>/ for the others
#   DEV_RECOVERY  1 (default): every reset of the new kernel lands in TWRP (bring-up); 0: resets reboot normally
#   LZ4           1: carry the Image LZ4-compressed in the shim (smaller boot.img, ~15 s slower boot). Default: auto
#   CROSS_COMPILE aarch64 cross toolchain prefix     (default: aarch64-linux-gnu-)
#   JOBS          parallel jobs                      (default: all cores)
#
# Needs: git, make, gcc + aarch64-linux-gnu-gcc/binutils, bc, bison, flex, libssl-dev, libelf-dev, python3,
#        dtc + fdtput (device-tree-compiler), lz4.
set -euo pipefail

say() { printf '\n==> %s\n' "$*"; }
die() { echo "error: $*" >&2; exit 1; }
REPO=$(cd "$(dirname "$0")/.." && pwd)
W=${KERNEL_WORK:-$REPO/kernel-build}
case "$W" in /mnt/[a-z]/*) die "KERNEL_WORK=$W is on a Windows drive: use a Linux filesystem (e.g. \$HOME/hmos2dream2lte-kernel)";; esac
D2L_REPO=${D2L_REPO:-https://github.com/proshiv85-byte/dream2lte-mainline}
D2L_REV=${D2L_REV:-01355fe5e10c2be963154aeddc28d20fef0e9e12}
DEVICE=${DEVICE:-dream2lte}
CROSS=${CROSS_COMPILE:-aarch64-linux-gnu-}
JOBS=${JOBS:-$(nproc)}
PATCH="$REPO/src/kernel-dream2lte/0001-ohos-support-mainline.patch"
FRAG="$REPO/src/kernel-dream2lte/ohos.fragment"
OUT="$REPO/kernel-out"
[ "$DEVICE" = dream2lte ] || OUT="$REPO/kernel-out/$DEVICE"
D2L="$W/dream2lte-mainline"
SRC="$D2L/linux"
B="$W/build"
CONFIGURE_ONLY=0
[ "${1:-}" = "--configure" ] && CONFIGURE_ONLY=1

for t in git make gcc "${CROSS}gcc" bc python3 dtc fdtput; do command -v "$t" >/dev/null || die "missing tool: $t"; done
[ -f "$PATCH" ] || die "patch not found: $PATCH"

# ---- sources ------------------------------------------------------------------------------------------------
if [ ! -d "$D2L/.git" ]; then
  say "cloning $D2L_REPO"
  mkdir -p "$W"
  git clone "$D2L_REPO" "$D2L"
fi
git -C "$D2L" checkout -q "$D2L_REV" 2>/dev/null || { git -C "$D2L" fetch -q origin; git -C "$D2L" checkout -q "$D2L_REV"; }
BASE=$(cat "$D2L/patches/BASE")
# git am needs a committer identity; use a local one so the user's git config is not touched
GITID=(-c user.name="hmos2dream2lte build" -c user.email=build@localhost)
if [ ! -d "$SRC/.git" ]; then
  say "fetching mainline $BASE (shallow)"
  git init -q "$SRC"
  git -C "$SRC" fetch --depth 1 https://github.com/torvalds/linux.git "$BASE"
  git -C "$SRC" checkout -q -b dream2lte FETCH_HEAD
  say "applying dream2lte-mainline patches ($(ls "$D2L"/patches/*.patch | wc -l))"
  git -C "$SRC" "${GITID[@]}" am -q "$D2L"/patches/*.patch
  git -C "$SRC" tag -f dream2lte-base >/dev/null
fi
cd "$SRC"
if git apply -R --check "$PATCH" 2>/dev/null; then
  say "OpenHarmony patch already applied"
else
  git diff --quiet && git diff --cached --quiet || die "$SRC has local changes: commit or stash them first"
  git apply --check "$PATCH" || die "$(basename "$PATCH") does not apply (dream2lte-mainline at another revision?)"
  say "applying $(basename "$PATCH")"
  git "${GITID[@]}" am -q "$PATCH"
fi

# ---- command line (built in: S-Boot's is ignored, CONFIG_CMDLINE_FORCE) --------------------------------------
devjson() {
  python3 - "$REPO" "$DEVICE" "$1" <<'PY'
import json, sys, os
d = json.load(open(os.path.join(sys.argv[1], "devices", sys.argv[2], "device.json")))
v = d.get(sys.argv[3], "exynos8895-" + sys.argv[2] if sys.argv[3] == "dtb" else None)
if not v:
    sys.exit("device.json has no " + sys.argv[3])
print(v)
PY
}
CMDLINE=$(devjson kernel_cmdline) || die "could not read kernel_cmdline from devices/$DEVICE/device.json"
DTBNAME=$(devjson dtb) || die "could not read dtb from devices/$DEVICE/device.json"
[ ${#CMDLINE} -lt 2000 ] || die "kernel_cmdline is ${#CMDLINE} bytes (COMMAND_LINE_SIZE is 2048)"

# ---- ACPM DVFS plugin (built into the kernel: exynos-acpm loads it before any filesystem exists) ------------
ACPM_FW=${ACPM_FW:-$W/firmware/exynos8895_acpm_dvfs.fw}
FWFRAG=""
if [ "$ACPM_FW" = none ]; then
  echo "warning: ACPM_FW=none: CPU and GPU frequency scaling will not work (bootloader clocks only)"
else
  [ -f "$ACPM_FW" ] || die "ACPM plugin not found at $ACPM_FW.
  Extract it from Samsung's S8/S8+ kernel source (opensource.samsung.com):
    ${CROSS}objcopy -I ihex -O binary <src>/firmware/exynos8895_acpm_dvfs.fw.ihex $W/firmware/exynos8895_acpm_dvfs.fw
  or set ACPM_FW=none to build without it."
  FWFRAG="CONFIG_EXTRA_FIRMWARE=\"exynos8895_acpm_dvfs.fw\"
CONFIG_EXTRA_FIRMWARE_DIR=\"$(dirname "$(realpath "$ACPM_FW")")\""
fi

# ---- configure ------------------------------------------------------------------------------------------------
mkdir -p "$B"
M=(make -C "$SRC" O="$B" ARCH=arm64 CROSS_COMPILE="$CROSS" LOCALVERSION= -j"$JOBS")
{
  printf 'CONFIG_CMDLINE="%s"\nCONFIG_CMDLINE_FORCE=y\nCONFIG_INITRAMFS_SOURCE=""\n' "$CMDLINE"
  [ -n "$FWFRAG" ] && echo "$FWFRAG"
} > "$B/local.fragment"
say "configuring: defconfig + dream2lte.fragment + ohos.fragment"
"${M[@]}" defconfig >/dev/null
"$SRC/scripts/kconfig/merge_config.sh" -m -O "$B" "$B/.config" "$D2L/config/dream2lte.fragment" "$FRAG" \
  "$B/local.fragment" >"$B/merge.log" 2>&1
"${M[@]}" olddefconfig >/dev/null
for o in OHOS OHOS_ASHMEM ACCESS_TOKENID BINDER_SENDER_INFO OHOS_FS_EMU OHOS_FSVERITY_STUB OHOS_MEMCG_KNOBS \
         OHOS_DRM_AUTH_ALL OHOS_BRINGUP_NOREBOOT OHOS_BRINGUP_PERMISSIVE ANDROID_BINDER_IPC MEMCG_V1 \
         SECURITY_SELINUX_DEVELOP BLK_DEV_LOOP EXT4_FS DRM_EXYNOS DRM_EXYNOS8895_DECON DRM_PANFROST ZRAM PSI \
         BLK_DEV_INITRD CMDLINE_FORCE; do
  grep -q "^CONFIG_$o=y" "$B/.config" || die "CONFIG_$o is not enabled after merging (see $B/merge.log)"
done
! grep -q '^CONFIG_ANDROID_BINDERFS=y' "$B/.config" || die "binderfs is on: HarmonyOS init expects /dev/binder misc devices"
echo "config ok"
[ $CONFIGURE_ONLY = 1 ] && exit 0

# ---- build ----------------------------------------------------------------------------------------------------
say "building Image + dtb (this takes a while)"
"${M[@]}" Image "exynos/$DTBNAME.dtb"
IMG="$B/arch/arm64/boot/Image"
DTB="$B/arch/arm64/boot/dts/exynos/$DTBNAME.dtb"
[ -f "$IMG" ] || die "Image was not produced"
# modules: the drivers that load firmware from /vendor/firmware at probe (WiFi, Bluetooth, audio, MFC) are
# modules, loaded by an init job once /vendor is mounted (patch 30-modules picks the ones it needs)
say "building modules"
"${M[@]}" modules
rm -rf "$B/modinst" && "${M[@]}" INSTALL_MOD_PATH="$B/modinst" INSTALL_MOD_STRIP=1 modules_install >/dev/null
# out of tree: aod_emu (src/aod), the always-on display's /dev/aod in place of Huawei's sensorhub, and bcm4774
# (src/sensorhub), the SPI transport and bridge for the Broadcom location/sensor hub
for x in aod sensorhub; do
  rm -rf "$B/$x" && cp -r "$REPO/src/$x" "$B/$x" && rm -f "$B/$x/"*.o "$B/$x/"*.ko "$B/$x/"*.mod*
  "${M[@]}" M="$B/$x" modules
  "${M[@]}" M="$B/$x" INSTALL_MOD_PATH="$B/modinst" INSTALL_MOD_STRIP=1 INSTALL_MOD_DIR=extra modules_install >/dev/null
done

# ---- shim -----------------------------------------------------------------------------------------------------
# BOOT is 40 MiB and also holds the HarmonyOS ramdisk and the DTBH: LZ4 the Image when it would not leave
# room for them (the shim unpacks it, ~15 s with the caches off).
if [ -z "${LZ4:-}" ]; then
  if [ "$(stat -c %s "$IMG")" -gt $((30 * 1024 * 1024)) ]; then LZ4=1; else LZ4=0; fi
fi
[ "$LZ4" = 0 ] || command -v lz4 >/dev/null || die "lz4 is needed for LZ4=1"
say "boot shim (DEV_RECOVERY=${DEV_RECOVERY:-1}, LZ4=$LZ4)"
rm -rf "$B/shim" && cp -r "$D2L/shim" "$B/shim" && rm -f "$B"/shim/shim.{elf,bin,dtb} "$B/shim/Image.lz4"
make -s -C "$B/shim" CROSS_COMPILE="$CROSS" DEV_RECOVERY="${DEV_RECOVERY:-1}" LZ4="$LZ4" IMAGE="$IMG" DTB="$DTB"

mkdir -p "$OUT"
cp "$B/shim/shim.bin" "$OUT/shim.bin"
cp "$IMG" "$OUT/Image"
cp "$DTB" "$OUT/$DTBNAME.dtb"
cp "$B/.config" "$OUT/kernel.config"
rm -rf "$OUT/modules" && cp -r "$B/modinst/lib/modules/"* "$OUT/modules"
say "done"
ls -l "$OUT"
echo
echo "Next: scripts/build_rom.sh --device $DEVICE --ota <update.zip> --stock-boot <your BOOT backup>  ($OUT/shim.bin is the kernel)"
