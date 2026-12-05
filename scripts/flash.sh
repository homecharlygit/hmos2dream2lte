#!/bin/bash
# Flash helper for the Galaxy S8+ (dream2lte) and S8 (DEVICE=dreamlte) in TWRP (adb). Wraps the scripts generated
# next to the images. DEVICE=dreamlte scripts/flash.sh ... for the S8 (backups then go to backup/dreamlte/).
#
#   scripts/flash.sh backup               pull the stock boot.img (and EFS) to ./backup/   <- do this first
#   scripts/flash.sh repartition          storage.mode partitions: add the HMOS_* partitions at the end of USERDATA
#                                         (hmos-gpt; same as flashable/hmos-repartition-dream2lte.zip)
#   scripts/flash.sh check  [out]         compare the image sizes with their partitions
#   scripts/flash.sh install [out]        CLEAN install: formats USERDATA (ALL user data), pushes images, writes boot.img
#   scripts/flash.sh update [out]         replace images + boot.img, keep user data
#   scripts/flash.sh boot [out]           only write boot.img (after changing the kernel)
#   scripts/flash.sh restore-boot         write backup/boot_stock.img back to BOOT
#   scripts/flash.sh logs                 pull the boot log (CACHE partition) with get_logs.sh
#   scripts/flash.sh gpt                  print the partition table (start sectors, for storage.shrink in device.json)
#
# The phone must be in recovery with adb working. Partition names come from devices/$DEVICE/device.json.
set -euo pipefail
REPO=$(cd "$(dirname "$0")/.." && pwd)
CMD=${1:-help}; OUT=${2:-$REPO/out}
DEVICE=${DEVICE:-dream2lte}
BK="$REPO/backup"; [ "$DEVICE" = dream2lte ] || BK="$REPO/backup/$DEVICE"
die() { echo "error: $*" >&2; exit 1; }
[ "$CMD" = help ] || command -v adb >/dev/null || die "adb not found"
dev() { python3 -I -c "import sys; sys.path.insert(0, '$REPO'); from lib.device import Device; d = Device('$DEVICE'); print(d.$1)"; }
MODE=$(dev storage_mode); HOST=$(dev host_partition); BOOT=$(dev "part_name('boot')")
part() { adb shell "ls /dev/block/by-name/$1 /dev/block/bootdevice/by-name/$1 /dev/block/platform/*/by-name/$1 2>/dev/null | head -n 1" | tr -d '\r'; }
need_recovery() {
  adb wait-for-recovery; [ -n "$(part "$BOOT")" ] || die "partition $BOOT not found: is this the phone in recovery?"
  local want bl; want=$(dev "data.get('bootloader_prefix', 'G955')"); bl=$(adb shell getprop ro.boot.bootloader | tr -d '\r')
  case "$bl" in "$want"*) ;; *) die "DEVICE=$DEVICE expects a $want bootloader, the phone has '$bl' (set DEVICE=...)";; esac
}

case "$CMD" in
  backup)
    need_recovery; mkdir -p "$BK"
    adb shell "dd if=$(part "$BOOT") of=/tmp/boot_stock.img bs=4096 && sync"
    adb pull /tmp/boot_stock.img "$BK/boot_stock.img"
    for p in EFS PERSISTENT; do                 # IMEI / sensor calibration: small, worth keeping
      [ -n "$(part $p)" ] && adb shell "dd if=$(part $p) of=/tmp/$p.img bs=4096" && adb pull "/tmp/$p.img" "$BK/$p.img" || true
    done
    # the stock VENDOR partition (EROFS, ~600 MB): source of the WiFi/Bluetooth/audio/MFC firmware (patch 30),
    # pulled straight from the block device
    [ -n "$(part VENDOR)" ] && adb pull "$(part VENDOR)" "$BK/VENDOR_stock.img" || echo "VENDOR not found: no firmware"
    ls -l "$BK"
    echo "SYSTEM is NOT backed up (it is overwritten by the install). To go back to the stock ROM, keep the"
    echo "firmware for your model and flash it with Odin."
    ;;
  repartition)
    [ "$MODE" = partitions ] || die "storage.mode is $MODE in device.json, not partitions"
    need_recovery
    GPT="$REPO/prebuilt/repart/hmos-gpt"; [ -f "$GPT" ] || die "$GPT missing: run build/build_repart.sh"
    U=$(part "$(dev "part_name('userdata')")"); DISK=$(adb shell "readlink -f $U" | tr -d '\r' | sed 's/[0-9]*$//')
    read -r -a ARGS <<< "$(dev "gpt_args()" | tr -d "[]',")"
    adb push "$GPT" /tmp/hmos-gpt >/dev/null && adb shell chmod 755 /tmp/hmos-gpt
    adb shell /tmp/hmos-gpt "$DISK" check "${ARGS[@]}" || die "layout not as expected: nothing changed"
    adb shell /tmp/hmos-gpt "$DISK" check "${ARGS[@]}" | grep -q "already partitioned" && exit 0
    mkdir -p "$BK"
    adb shell "mount /cache 2>/dev/null; /tmp/hmos-gpt $DISK backup /cache/hmos-gpt-backup.bin && cp /tmp/hmos-gpt /cache/" \
      && adb pull /cache/hmos-gpt-backup.bin "$BK/gpt_before_hmos.bin" || die "cannot save the old partition table"
    printf "USERDATA is shrunk and must be formatted afterwards (ALL user data). Type YES to write the partition table: "
    read -r OK; [ "$OK" = YES ] || exit 1
    adb shell /tmp/hmos-gpt "$DISK" apply "${ARGS[@]}"
    echo "Now reboot to recovery (adb reboot recovery), then: scripts/flash.sh install <out> (formats USERDATA)."
    echo "Undo before installing: adb push backup/gpt_before_hmos.bin /tmp/ && adb shell /cache/hmos-gpt $DISK restore /tmp/gpt_before_hmos.bin"
    ;;
  check)
    need_recovery
    if [ "$MODE" = partitions ]; then
      for f in "$OUT"/*.img; do
        p=$(basename "$f" .img); [ "$p" = boot ] && continue
        n=$(dev "image_partition('$p')"); dp=$(part "$n")
        [ -n "$dp" ] || die "$n not found: scripts/flash.sh repartition first (then reboot to recovery)"
        SZ=$(adb shell "blockdev --getsize64 $dp" | tr -d '\r'); IS=$(stat -c %s "$f")
        echo "$p.img: $((IS/1048576)) MiB    $n: $((SZ/1048576)) MiB"
        [ "$IS" -le "$SZ" ] || die "$p.img does not fit into $n"
      done
    else
      SZ=$(adb shell "blockdev --getsize64 $(part "$HOST")" | tr -d '\r')
      TOT=$(du -cb "$OUT"/*.img 2>/dev/null | tail -n 1 | cut -f1)
      echo "images: $((TOT/1048576)) MiB    $HOST partition: $((SZ/1048576)) MiB"
      [ "$TOT" -lt "$SZ" ] || die "the images do not fit into $HOST"
    fi
    BS=$(adb shell "blockdev --getsize64 $(part "$BOOT")" | tr -d '\r'); BI=$(stat -c %s "$OUT/boot.img")
    echo "boot.img: $BI bytes    $BOOT partition: $BS bytes"
    [ "$BI" -le "$BS" ] || die "boot.img is larger than the $BOOT partition"
    echo "sizes ok"
    ;;
  install|update)
    [ -f "$OUT/boot.img" ] && [ -f "$OUT/system.img" ] || die "no images in $OUT (run scripts/build_rom.sh)"
    [ -f "$BK/boot_stock.img" ] || die "no stock boot backup: run scripts/flash.sh backup first"
    "$0" check "$OUT" </dev/null   # adb shell would eat the answer to the YES prompt
    if [ "$CMD" = install ]; then bash "$OUT/install_clean.sh"; else bash "$OUT/update_keep_data.sh"; fi
    echo
    if [ "$MODE" = partitions ]; then
      :
    elif [ "$CMD" = install ] && [ "$HOST" != "$(dev "part_name('userdata')")" ]; then
      echo "Now in the recovery: Wipe -> Format Data (ext4) so USERDATA is fresh, then reboot."
    elif [ "$CMD" = install ]; then
      echo "The images are in $HOST: never use Wipe -> Format Data in the recovery, it deletes them."
    fi
    echo "If it does not boot: scripts/flash.sh logs (read CACHE), or scripts/flash.sh restore-boot."
    ;;
  boot)
    need_recovery; [ -f "$OUT/boot.img" ] || die "$OUT/boot.img missing"
    adb push "$OUT/boot.img" /tmp/boot.img
    adb shell "dd if=/tmp/boot.img of=$(part "$BOOT") bs=4096 && sync" && echo "boot.img written"
    ;;
  restore-boot)
    need_recovery; [ -f "$BK/boot_stock.img" ] || die "$BK/boot_stock.img missing"
    adb push "$BK/boot_stock.img" /tmp/boot_stock.img
    adb shell "dd if=/tmp/boot_stock.img of=$(part "$BOOT") bs=4096 && sync" && echo "stock boot restored"
    ;;
  gpt)
    need_recovery
    GPT="$REPO/prebuilt/repart/hmos-gpt"; [ -f "$GPT" ] || die "$GPT missing: run build/build_repart.sh"
    U=$(part "$(dev "part_name('userdata')")"); DISK=$(adb shell "readlink -f $U" | tr -d '\r' | sed 's/[0-9]*$//')
    adb push "$GPT" /tmp/hmos-gpt >/dev/null && adb shell chmod 755 /tmp/hmos-gpt && adb shell /tmp/hmos-gpt "$DISK" show
    ;;
  logs)
    need_recovery; bash "$OUT/get_logs.sh"
    ;;
  *) sed -n 2,16p "$0";;
esac
