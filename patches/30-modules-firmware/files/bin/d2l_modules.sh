#!/system/bin/sh
# hmos2dream2lte: load the mainline modules listed in /vendor/modules/modules.load (dependency order, written by
# patch 30-modules-firmware), then give wlan0 the phone's MAC address from EFS.
log() { echo "<6>d2l-modules: $*" > /dev/kmsg; }
# first line of a file without its spaces/CR (shell builtins only: no tr/head needed)
CR=$(printf '\r')
first() { v=; [ -r "$1" ] && read -r v < "$1"; v=${v%%"$CR"*}; v=${v%% *}; echo "$v"; }
# the phone's own Bluetooth / WiFi addresses from EFS -> /dev/hmos/{bt_addr,wifi_mac} (read by libbt_vendor and below)
efs() {
  bt=$(first /dev/hmos/bt_addr); wf=$(first /dev/hmos/wifi_mac)
  if [ -z "$bt" ] || [ -z "$wf" ]; then
    mkdir -p /dev/hmos /mnt/d2l_efs
    if out=$(mount -t ext4 -o ro,noload /dev/block/by-name/EFS /mnt/d2l_efs 2>&1); then
      [ -n "$bt" ] || bt=$(first /mnt/d2l_efs/bluetooth/bt_addr)
      [ -n "$wf" ] || wf=$(first /mnt/d2l_efs/wifi/.mac.info)
      umount /mnt/d2l_efs
    else
      log "EFS mount failed: $out"
    fi
    rmdir /mnt/d2l_efs 2>/dev/null
    [ -n "$bt" ] && echo "$bt" > /dev/hmos/bt_addr
    [ -n "$wf" ] && echo "$wf" > /dev/hmos/wifi_mac
    chmod 0755 /dev/hmos; chmod 0644 /dev/hmos/* 2>/dev/null
  fi
  b=missing; [ -n "$bt" ] && b=found; w=missing; [ -n "$wf" ] && w=found
  log "EFS addresses: bluetooth $b, wifi $w"
}
# wlan0's MAC can only change while it is down: set it as soon as brcmfmac creates it, before the WiFi service
# brings it up, and if the service was faster put it back up afterwards
wifi_mac() {
  i=0
  while [ $i -lt 100 ] && [ ! -e /sys/class/net/wlan0 ]; do sleep 0.2; i=$((i + 1)); done
  [ -e /sys/class/net/wlan0 ] || { log "no wlan0 after 20 s (brcmfmac: see the kernel log)"; return; }
  mac=$(first /dev/hmos/wifi_mac)
  [ -n "$mac" ] || return
  up=0; ip link show wlan0 | grep -q "[<,]UP[,>]" && up=1
  [ $up = 1 ] && ip link set wlan0 down
  if ip link set wlan0 address "$mac"; then log "wlan0 address from EFS"; else log "wlan0 address refused"; fi
  [ $up = 1 ] && ip link set wlan0 up
}
efs
# AOD: the display composer (not root) switches exynos-drm's keep-the-display-on-in-suspend knob
chmod 0666 /sys/module/exynosdrm/parameters/keep_on_suspend 2>/dev/null
n=0
for m in $(cat /vendor/modules/modules.load); do
  out=$(insmod /vendor/modules/$m 2>&1) || log "$m: $out"
  n=$((n + 1))
done
log "$n modules loaded"
# MFC (s5p-mfc): the codec service opens /dev/video0 (decoder) and /dev/video1 (encoder). ueventd gives them to
# camera_host; hand them over as soon as they exist, before the boot animation plays its video (patch
# 54-mfc-access does it again at boot completed). Wait a moment after the node appears so ueventd has set its owner.
i=0
while [ $i -lt 30 ] && [ ! -c /dev/video1 ]; do sleep 0.1; i=$((i + 1)); done
sleep 0.2
for v in /dev/video0 /dev/video1; do
  [ -c $v ] || continue
  chown 3031:3031 $v; chmod 0666 $v
done
[ -c /dev/video0 ] && log "MFC nodes for the codec service" || log "no /dev/video0 (s5p-mfc)"
# always-on display (aod_emu): /dev/aod_display tells the display composer (composer_host, uid 3036) when to redraw
# the clock
i=0
while [ $i -lt 20 ] && [ ! -c /dev/aod_display ]; do sleep 0.1; i=$((i + 1)); done
if [ -c /dev/aod_display ]; then
  chown 3036:3036 /dev/aod_display; chmod 0660 /dev/aod_display
  log "AOD clock node for the composer"
fi
# location/sensor hub (bcm4774): the device nodes and the chip's power switches for lhd. 0666 while the sensor hub is
# brought up (lhd runs from the hdc shell); to be narrowed to lhd's user
i=0
while [ $i -lt 20 ] && [ ! -c /dev/ttyBCM ]; do sleep 0.1; i=$((i + 1)); done
if [ -c /dev/ttyBCM ]; then
  sleep 0.2
  chmod 0666 /dev/ttyBCM /dev/bbd_shmd /dev/bbd_sensor /dev/bbd_control /dev/bbd_patch
  for d in /sys/bus/spi/drivers/bcm4774-ssp/spi*; do
    chmod 0666 $d/mcu_power $d/gps_pwr_en 2>/dev/null
  done
  chmod 0666 /sys/module/bcm4774/parameters/spi_hz /sys/module/bcm4774/parameters/spi_mode \
    /sys/module/bcm4774/parameters/spi_trace /sys/module/bcm4774/parameters/status_mask \
    /sys/module/bcm4774/parameters/fb_delay 2>/dev/null
  log "location/sensor hub nodes for lhd"
fi
wifi_mac
