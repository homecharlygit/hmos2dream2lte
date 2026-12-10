#!/system/bin/sh
# hmos2dream2lte: start Broadcom's lhd, which boots the BCM4774 sensor hub (power, RAM patch download) and carries the
# sensor commands of the sensor VDI (/dev/bbd_shmd) to the chip. lhd is an Android (bionic) program: it runs with its
# own linker and libraries from /vendor/lhd. Started by init (service d2l_lhd), which restarts it if it exits.
# D2L_LHD_ROOT / D2L_LHD_DATA override the paths (testing from a shell).
R=${D2L_LHD_ROOT:-/vendor/lhd}
D=${D2L_LHD_DATA:-/data/vendor/lhd}
log() { echo "<6>d2l-lhd: $*" > /dev/kmsg 2>/dev/null || echo "d2l-lhd: $*"; }
# bcm4774.ko is loaded by d2l_modules (post-fs): wait for its nodes
i=0
while [ $i -lt 300 ] && [ ! -c /dev/ttyBCM ]; do sleep 0.1; i=$((i + 1)); done
[ -c /dev/ttyBCM ] || { log "no /dev/ttyBCM (bcm4774.ko not loaded?)"; sleep 60; exit 1; }
spi=
for d in /sys/bus/spi/drivers/bcm4774-ssp/spi*; do [ -e "$d/mcu_power" ] && spi=$d; done
[ -n "$spi" ] || { log "no bcm4774-ssp SPI device"; sleep 60; exit 1; }
mkdir -p "$D/nv" "$D/log"
# lhd's instance lock survives a crash or a reboot: a stale one stops it from starting
rm -f "$D/nv/.lhd.lock"
sed -e "s|@SPI@|$spi|g" -e "s|@DATA@|$D|g" "$R/etc/lhd.conf" > "$D/lhd.conf"
[ -f "$D/lhd.log" ] && mv -f "$D/lhd.log" "$D/lhd.log.old"
log "starting lhd ($spi)"
export LD_LIBRARY_PATH=$R/lib64
exec "$R/bin/linker64" "$R/bin/lhd" "$D/lhd.conf" > "$D/lhd.log" 2>&1
