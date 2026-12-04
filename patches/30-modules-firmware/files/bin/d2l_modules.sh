#!/system/bin/sh
# hmos2dream2lte: load the mainline modules listed in /vendor/modules/modules.load (dependency order, written by
# patch 30-modules-firmware), then give wlan0 the phone's MAC address from EFS.
log() { echo "<6>d2l-modules: $*" > /dev/kmsg; }
n=0
for m in $(cat /vendor/modules/modules.load); do
  out=$(insmod /vendor/modules/$m 2>&1) || log "$m: $out"
  n=$((n + 1))
done
log "$n modules loaded"
(
  i=0
  while [ $i -lt 60 ]; do
    if [ -e /sys/class/net/wlan0 ] && [ -s /dev/hmos/wifi_mac ]; then
      mac=$(cat /dev/hmos/wifi_mac)
      ip link set wlan0 down
      if ip link set wlan0 address "$mac"; then log "wlan0 address from EFS"; else log "wlan0 address $mac refused"; fi
      exit 0
    fi
    sleep 1
    i=$((i + 1))
  done
  [ -e /sys/class/net/wlan0 ] || log "no wlan0 after 60 s (brcmfmac: see the kernel log)"
) &
