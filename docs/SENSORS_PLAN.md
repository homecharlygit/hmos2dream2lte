# Sensors (and GPS) on the Galaxy S8+: plan

State 2026-12-10: the chip boots. `lhd` runs on the phone, downloads and verifies the patch (CohoSwordtail 307713)
and the hub reports `ESW:READY` (`mcu_ready` = 1). `src/sensorhub/tools/ssp_test` reads the accelerometer and the
light sensor over SSP. Patch `32-sensorhub` installs and starts `lhd`, a sensor VDI (accelerometer, gravity,
light, proximity) and a motion VDI for screen rotation. On the phone (installed in place on HMOS_VENDOR) auto-rotate
and auto-brightness work; proximity is not tested yet.

## The hardware

The S8+ has no separate sensor hub MCU. The **Broadcom BCM4774** GNSS chip (the vendor DT calls it `BCM4773`,
ASIC version 0x4774A1) also runs the sensor hub firmware: accelerometer, gyroscope, magnetometer, light, proximity,
pressure and the virtual sensors (step counter, significant motion...) are all behind it.

- **Bus:** SPI on USI8 (`spi@108c0000`, mainline `spi_10`), 26 MHz, mode 3, chip select gpe2-6.
- **GPIOs:**
  - `ssp-host-req` gpa3-4: AP to chip, "I want to talk".
  - `ssp-mcu-req` gpe6-1: chip to AP, interrupt.
  - `ssp-mcu-resp` gpi1-5.
  - `ssp-batch-wake-irq` gpa2-5.
  - `ssp-pwr-en` gpa4-6.
  - GPS power (hub enable) gpf0-3.
- **Firmware:** the chip runs a RAM patch (`CohoSw`, about 500 KB) that is downloaded at every power-up. Samsung
  ships it inside the kernel source as `bbd_patch_file_dream_p.h` and exposes it as `/dev/bbd_patch`.

Sources: Samsung's S8 kernel (mirror `github.com/Exynos8895/android_kernel_samsung_universal8895`, lineage-19.1, sparse
checkout in `ref/s8-kernel`, not published): `drivers/sensorhub/brcm` and `arch/arm64/boot/dts/exynos/
exynos8895-dream2lte_eur_open_*.dts`. The stock vendor dump has `lhd`, `gpsd` and `/vendor/etc/sensor/lhd.conf`.

## How Samsung's stack works

```
BCM4774 <-SPI/SSI-> bcm_gps_spi.c (kernel, /dev/ttyBCM)
                        |  bbd_rpc_lh.c: "LH" transport (framing, escaping, reliable packets)
                        |-- sensor packets ------> bbd_sensor_write -> SSP driver (ssp_*.c) -> IIO / input
                        `-- everything else -----> /dev/ttyBCM -> lhd (Broadcom, closed)
SSP driver -> bbd_send_packet -> /dev/bbd_sensor -> lhd wraps it in RPC -> /dev/ttyBCM -> chip
lhd: powers the chip (/sys/class/sec/sensorhub/mcu_power, /sys/class/sec/gps/GPS_PWR_EN/value), downloads the
     patch from /dev/bbd_patch, keeps the link alive, talks to the kernel through /dev/bbd_control, serves GPS to
     gpsd over tcp:127.0.0.1:300
```

The SPI transport, the receive side of the LH framing and the whole SSP sensor protocol are GPL kernel code (about
3,400 lines for `bbdpl/`, 19,000 for the SSP driver with its factory code). **Booting the chip** (power, patch
download), **sending** sensor commands (RPC wrapping) and **GPS** are in the closed `lhd` / `gpsd`, so `lhd` has to
run.

## Plan

1. **Run `lhd` as it is.** It is a small (277 KB) bionic binary that needs `liblog`, `libutils`,
   `libhardware_legacy`, `libc++`, `libc`, `libm` and `libdl`.
   - On the PC it already starts under `qemu-aarch64-static` with the bionic linker and libraries from an Android 16
     system image (`linker64 /vendor/bin/lhd /vendor/etc/sensor/lhd.conf`).
   - On the phone: ship that minimal bionic tree in /vendor (its own linker, run through `linker64 <program>`) and
     start it from init. Fallback if that fails: reimplement the patch download from `lhd`
     (`firmware_downloader.cpp`; its debug strings are kept).
2. **Kernel, out of tree (`src/sensorhub`, `bcm4774.ko`): done, untested.** `bbdpl/` ported to 7.3: gpiod,
   wakeup sources, ktime, dynamic device numbers. No SSP driver in the kernel:
   - `/dev/bbd_shmd` gives userspace the sensor hub packets (read) and takes one command packet per `write()`.
   - The power lines are sysfs files of the SPI device, `mcu_power` and `gps_pwr_en`. Our `lhd.conf` must point
     `GpioNPowerPath` / `GpioNStdbyPath` at them; the vendor paths under `/sys/class/sec` don't exist.
   - `/dev/bbd_patch` serves the firmware file `bcm4774_patch.txt`. `tools/bcm4774_patch.py` makes it from
     Samsung's `bbd_patch_file_dream_p.h` (500,705-byte blob, checked against its header).
   - `/sys/class/bbd/bbd_control/mcu_ready` shows when lhd reports the hub ready (`ESW:READY`).
3. **DT: done, untested.** `usi8` in SPI mode, `spi_10` with chip select gpe2-6, node `location-hub@0`
   (`brcm,bcm4774-ssp`) with `host-req`, `mcu-req`, `mcu-resp`, `mcu-power` and `gps-power` GPIOs. In
   `src/kernel-dream2lte/0001-ohos-support-mainline.patch`.
4. **HarmonyOS sensor service:** replace Huawei's `libhdi_sensor_impl.z.so` (which talks to Huawei's sensor hub) with
   one that speaks the SSP protocol over `/dev/bbd_shmd`:
   - enable sensors (`MSG2SSP_INST_BYPASS_SENSOR_ADD` with a delay), change the delay, remove;
   - parse the data packets (sizes from `sensor_list.h`: accelerometer 6 bytes, gyroscope 12, light 18,
     proximity 3...);
   - map them to OpenHarmony sensor types and units.
5. **GPS later:** `gpsd` is a separate closed daemon (Broadcom GLL); HarmonyOS's GNSS HDI would have to talk to it.

## Bring-up on the phone (2026-12-10)

What was found and fixed:

- **Power.** The board is revision 10 (`androidboot.revision=10`). On revisions 7 and 10 the hub runs from the
  second PMIC's **LDO38** (`vdd_mcu_1p8`, S2MPS17 register 0x63); revisions 8 and 9 switch gpa4-6 instead.
  - LDO38 was added to our `s2mps17-regulator` driver and the DT (`vdd-mcu-supply` on the hub node).
  - `mcu_power` switches LDO38 and holds gpa4-6 high, as the vendor DT does.
  - The hub's pin settings (pulls, functions) were copied from the vendor DT.
  - Without LDO38 the chip never answers `mcu-req`.
- **`lhd` on HarmonyOS.**
  - It runs from a bionic tree: `linker64 lhd lhd.conf` with `LD_LIBRARY_PATH` pointing at the tree's `lib64`.
  - Android's `libhardware_legacy.so` waits forever for the binder suspend service (an Android property that
    HarmonyOS never sets). A 20-line stand-in that writes `/sys/power/wake_lock` replaces it.
  - `lhd.conf`: the power paths point at the SPI device's `mcu_power` / `gps_pwr_en`, `Log=stdout` for debugging,
    and `NvStorageDir` must be writable (it holds `.lhd.lock`).
- **RX sampling.** The chip changes MISO on the edge the Exynos samples on, so every received byte was one bit late
  (the "status 0x80" errors).
  - Fix: a 180° feedback delay (`FB_CLK_SEL` = 2), in the DT as
    `controller-data { samsung,spi-feedback-delay = <2>; }`.
- **Logging.** hilog rate-limits kernel messages; the driver's error prints are rate-limited so traces survive.

- **SPI clock.** The bus clock is the USI08 clock / 4, and the USI08 gate does not pass rate requests to the
  divider, so `spi-max-frequency` was ignored. The bus ran at 133.25 MHz / 4 = 33 MHz, above the chip's 26 MHz.
  - Symptom: the chip repeated bytes and every LH frame failed its CRC (`FD:Timeout Sync`).
  - Fix: `assigned-clock-rates` on `CLK_DOUT_CMU_PERIC1_USI08` (at most 104 MHz gives 88.8 MHz, a 22.2 MHz bus).
  - With that, `lhd` syncs: ROM `4774A0`, patch download 100%, verified, "MCU Transport Synchronized",
    `ESW:READY`.

**SSP works** (`src/sensorhub/tools/ssp_test.c`, a static binary; run it while `lhd` runs, a few seconds after
`mcu_ready` turns 1):
- WHOAMI 0x55, firmware 19101000, sensors present 0x00000013ff07f6bf.
- Accelerometer (type 0): about x 170, y -75, z 4016 lying flat (4096 per g) at the requested rate.
- Light (type 9): an 18-byte frame; the hub's own log shows the r/g/b/c channels and lux.
- Proximity (type 7): it powers on, but its data frame did not decode with the assumed 3-byte layout. To check.
- The hub also sends its debug log as message 0x03 (text).
- Timestamps are 0 until the AP sends the time sync.

Protocol:
- The AP writes a 9-byte header (`cmd`, `length` u16, `options` u16, `data` u32).
- For a command with a payload, the hub answers with an AP2HUB_WRITE frame with the same `options`, then the AP
  writes the payload.
- Hub frames are `options` u16, `length` u16, then data.
- "Add sensor" (0xA1) takes `type`, period in ms (u32), batch latency (u32) and flags.

## In the ROM (patch 32-sensorhub)

- **`lhd`** runs from `/vendor/lhd`: `bin/lhd` (from the stock VENDOR dump), `bin/linker64` and 10 bionic libraries
  from an Android 16 system image (`src/sensorhub/tools/make_lhd_runtime.sh`, into `backup/`, never published), and
  the stand-in `libhardware_legacy.so` (built by the hook).
  - `/vendor/bin/d2l_lhd.sh` (init service `d2l_lhd`, root) waits for `/dev/ttyBCM`, writes
    `/data/vendor/lhd/lhd.conf` with the SPI device's power switches, removes the stale `.lhd.lock`, and runs
    `lhd` with its log in `/data/vendor/lhd/lhd.log`. init restarts it if it exits.
  - The RAM patch is installed as `/vendor/firmware/bcm4774_patch.txt`.
- **`libhdi_sensor_impl.z.so`** (`src/sensors/d2l_sensors_vdi.cpp`) replaces Huawei's VDI in the sensor host:
  - sensors: accelerometer (1), ambient light (5), proximity (12), gravity (257, low-pass filtered accelerometer,
    for auto-rotation);
  - one worker thread owns `/dev/bbd_shmd`: it waits for `mcu_ready`, gives the hub 3 s, checks WHOAMI, sends the
    sensor formation, then adds/removes hub sensors as HarmonyOS enables them. If `mcu_ready` drops (lhd reset the
    hub) it sets everything up again.
  - Units: accelerometer m/s² (raw / 4096 g), light in lux and colour temperature, proximity 0 (near) or 5 cm.
- **Screen rotation** does not use the gravity sensor: HarmonyOS's display manager subscribes to the "rotation"
  motion (`HDF_MOTION_TYPE_ROTATION` = 4) of the msdp motion service, whose HDI loads `libhdi_motion_impl.z.so`
  (Huawei's reads `/dev/motionhub`). `src/sensors/d2l_motion_vdi.cpp` replaces it. It runs in `sensor_host` next
  to the sensor VDI and gets the accelerometer through `d2l_sensors_accel_listen()` (60 ms while rotation is on).
  It reports 0 (portrait), 1 (top edge to the left), 2 (upside down) or 3 (top edge to the right) after 0.4 s in
  the new position, within 30° of the axis, and keeps the current rotation while the phone lies flat.
- **Permissions** (`d2l_modules.sh`): `/dev/bbd_shmd` root:sensor_host 0660, the other nodes 0600 root. The bring-up
  knobs are no longer opened to the shell; `ssp_test` from `hdc shell` needs them opened again.
- **Tests:** `src/sensors/tools/vdi_test.cpp` loads a VDI like the sensor host and prints its events.

Not yet: gyroscope and magnetometer (their scales are unknown), pressure, the step counter and the other virtual
sensors; hub timestamps (the AP's time is used); GPS (`gpsd`).

Bring-up knobs (`/sys/module/bcm4774/parameters`, opened to the shell by `d2l_modules.sh`):
- `spi_hz`, `spi_mode`, `fb_delay`: bus settings, applied on the next transfer;
- `spi_trace=N`: log the next N transfers;
- `status_mask`: which SSI status bits count as errors.

Writing `SSI:DEBUG=1` to `/dev/bbd_control` dumps every transfer in full.

## First test on the phone

1. Flash a boot image with the new DTB, load `bcm4774.ko` and check the probe log ("BCM4774 location/sensor hub").
2. Push the bionic tree, `lhd`, an `lhd.conf` with the new power paths, and `bcm4774_patch.txt`.
3. Run `lhd`. Look for `[SSPBBD]` SPI traffic and "LH Patch download Progress ... 100%" in the kernel log, then for
   `ESW:READY` (`mcu_ready` = 1).
4. Write an "add sensor" command (accelerometer, `MSG2SSP_INST_BYPASS_SENSOR_ADD`) to `/dev/bbd_shmd` and read
   packets back.
