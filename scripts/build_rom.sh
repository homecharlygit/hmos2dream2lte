#!/bin/bash
# Build the HarmonyOS images + boot.img for the Galaxy S8+ (dream2lte) from a Pura 70 OTA and the kernel from
# build_kernel.sh.
#
#   scripts/build_rom.sh --ota update_full_base.zip --stock-boot backup/boot_stock.img [--out out] [-- extra args]
#   scripts/build_rom.sh --device dreamlte --ota ... --stock-boot backup/dreamlte/boot_stock.img   (Galaxy S8)
#
# Needs kernel-out/shim.bin (scripts/build_kernel.sh), Linux/WSL, e2fsprogs >= 1.43,
# aarch64-linux-gnu-gcc (for hmos-preinit), about 25 GB free. Extra args after "--" go to hmos2dream2lte.py
# (for example --no-setup-wizard or --patches ...).
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
OTA=""; STOCK=""; OUT="$REPO/out"; EXTRA=(); DEVICE=dream2lte
while [ $# -gt 0 ]; do
  case "$1" in
    --ota) OTA=$2; shift 2;;
    --stock-boot) STOCK=$2; shift 2;;
    --out) OUT=$2; shift 2;;
    --device) DEVICE=$2; shift 2;;
    --) shift; EXTRA=("$@"); break;;
    *) echo "unknown argument: $1" >&2; exit 1;;
  esac
done
die() { echo "error: $*" >&2; exit 1; }
[ -f "$OTA" ]   || die "--ota <full OTA zip> is required"
[ -f "$STOCK" ] || die "--stock-boot <the phone's boot.img> is required (see docs/BUILD_AND_FLASH.md, step 3)"
KOUT="$REPO/kernel-out"; [ "$DEVICE" = dream2lte ] || KOUT="$REPO/kernel-out/$DEVICE"
[ -f "$KOUT/shim.bin" ] || die "run DEVICE=$DEVICE scripts/build_kernel.sh first ($KOUT/shim.bin)"
for t in mke2fs e2fsck debugfs python3; do command -v "$t" >/dev/null || die "missing tool: $t (apt install e2fsprogs python3)"; done

cd "$REPO"
[ -x tools/extract.erofs ] || [ -x tools/bin/extract.erofs ] || { echo "==> fetching erofs tools"; bash tools/fetch_tools.sh; }
if true; then   # always rebuild: it takes seconds and a stale init is hard to notice
  command -v aarch64-linux-gnu-gcc >/dev/null || die "aarch64-linux-gnu-gcc missing (apt install gcc-aarch64-linux-gnu)"
  echo "==> building hmos-preinit"; bash build/build_preinit.sh
  echo "==> building hmos-gpt (repartition tool)"; bash build/build_repart.sh
fi

echo "==> building images"
python3 hmos2dream2lte.py --device "$DEVICE" --ota "$OTA" --kernel "$KOUT/shim.bin" \
    --stock-boot "$STOCK" --out "$OUT" "${EXTRA[@]}"
echo
echo "Output in $OUT (TWRP zips in $OUT/flashable). Next: scripts/flash.sh backup, then repartition + install"
