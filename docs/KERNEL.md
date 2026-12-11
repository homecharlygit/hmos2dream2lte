# Kernel for HarmonyOS on dream2lte (Galaxy S8+, Exynos 8895)

The kernel is mainline Linux 7.3 with the device patches of
[proshiv85-byte/dream2lte-mainline](https://github.com/proshiv85-byte/dream2lte-mainline) (`patches/BASE`
a804c5742bff + 60 patches, repo revision `01355fe5e10c2be963154aeddc28d20fef0e9e12`) and the OpenHarmony patch in
`src/kernel-dream2lte/0001-ohos-support-mainline.patch` on top. `scripts/build_kernel.sh` does all of it:

```
ACPM_FW=/path/to/exynos8895_acpm_dvfs.fw scripts/build_kernel.sh    # -> kernel-out/shim.bin (+ Image, dtb, config)
scripts/build_kernel.sh --configure                                 # stop after the configuration check
```

Environment variables are documented at the top of the script (`KERNEL_WORK`, `D2L_REV`, `DEV_RECOVERY`, `LZ4`,
`CROSS_COMPILE`, `JOBS`). It needs an aarch64-linux-gnu cross toolchain, bc, bison, flex, libssl-dev, libelf-dev,
dtc and fdtput, lz4, and about 8 GB in the work directory.

## Boot chain

S-Boot cannot start a mainline arm64 Image. dream2lte-mainline solves this with a **boot shim** (`shim/`), a small
blob that S-Boot loads as the "kernel" and that carries the Image and the DTB:

- S-Boot loads boot.img: the shim at the kernel address, the HarmonyOS ramdisk at 0x89000000 and its own DTB
  at 0x8a000000. **The ramdisk must therefore be under 16 MiB**; `lib/builder.py` checks this (`boot.max_ramdisk`).
- The shim passes the real ramdisk through to the mainline DTB, copies S-Boot's boot mode into
  `/chosen/dream2lte,sboot-mode` (hmos-preinit reads it to detect charger mode), and jumps to the Image.
- S-Boot's command line and DTB are ignored. The command line is **built in** (`CONFIG_CMDLINE_FORCE`) and comes
  from `kernel_cmdline` in `devices/dream2lte/device.json`. To change a kernel option, edit it there and rebuild the
  kernel; `tools/repack_boot.py` can only change the `hmos.*` options that hmos-preinit reads from `/hmos.conf`.
- boot.img is a v0 header plus Samsung's DTBH table. S-Boot refuses an image without the DTBH, which is why
  `--stock-boot` must be your phone's full stock boot.img.
- BOOT is 40 MiB (`boot.max_size`). When the Image is over 30 MB, the shim carries it LZ4-compressed, which adds about
  15 s to boot because the shim unpacks it with the caches off. `LZ4=0/1` forces this either way.
- `DEV_RECOVERY=1` (the default) makes every reset of the new kernel boot to TWRP: a panic (`panic=10`), the watchdog,
  or `reboot`. Rebuild with `DEV_RECOVERY=0` once the system boots reliably.

## ACPM firmware

`exynos8895_acpm_dvfs.fw` is Samsung's DVFS plugin for the APM co-processor. The mainline `exynos-acpm` driver
loads it before any filesystem exists, so it is built into the kernel (`CONFIG_EXTRA_FIRMWARE`). The file is not
redistributable, so extract it from Samsung's S8/S8+ kernel source (opensource.samsung.com):

```
aarch64-linux-gnu-objcopy -I ihex -O binary <src>/firmware/exynos8895_acpm_dvfs.fw.ihex kernel-build/firmware/exynos8895_acpm_dvfs.fw
```

`ACPM_FW=none` builds without it. The kernel still boots, but CPU and GPU stay at the bootloader clocks.

## The OpenHarmony patch

`0001-ohos-support-mainline.patch` (30 files) ports hmos2sweet's kernel patches and the hmos2star2lte 4.9 backport
to the 7.3 APIs, plus the dream2lte fixes (uname release override, touchscreen resume). Everything is under `menuconfig OHOS` (`drivers/ohos/Kconfig`) or the existing options:

| Option | What | Notes on the mainline port |
|---|---|---|
| `OHOS_ASHMEM` | `/dev/ashmem` (removed from mainline in 5.18) | new driver on shmem, `mmap_prepare` / `vma_desc` API |
| `ACCESS_TOKENID` | `/dev/access_token_id`, token/ftoken in `task_struct` | from the 4.9 patch |
| `BINDER_SENDER_INFO` | binder `FEATURE_SET`, `GET_ACCESS_TOKEN`, `GET_SENDER_INFO` ioctls, one-way sender pid | uses `t->from_pid/from_tid` |
| `OHOS_FS_EMU` | emulates hmdfs/sharefs mounts for storage_daemon with bind mounts | `path_mount`, `kern_path`, `filename_mkdirat` (no `set_fs`) |
| `OHOS_FSVERITY_STUB` | accepts the fs-verity / code-sign enable ioctls | installd enables code signing |
| `OHOS_MEMCG_KNOBS` | HarmonyOS memmgr files in memcg v1 (`memory.name`, app score, hyperhold knobs). `zswapd_single_memcg_param` keeps all three ratios: memmgrservice reads them back and, on a mismatch, never registers SA 1909, and SceneBoard then waits 1.2 s for it twice per app launch | `cgroup_add_legacy_cftypes` |
| `OHOS_DRM_AUTH_ALL` | every DRM file is authenticated; HALs can take and drop master | composer_host and render_service share card0 |
| `OHOS_BRINGUP_NOREBOOT` | `hmos.noreboot=1`: userspace reboot requests are logged and ignored | bring-up |
| `OHOS_BRINGUP_PERMISSIVE` | `hmos.permissive=1`: SELinux cannot be switched to enforcing | `enforcing_enabled()` |

`src/kernel-dream2lte/ohos.fragment` contains the rest of the configuration. Binder uses misc devices and binderfs is
off, because OpenHarmony init expects `/dev/binder`. It also enables SELinux, cgroups v1 (memcg, freezer), loop,
ext4/f2fs/erofs, fs encryption, quota, zram, PSI, dma-heaps (system heap), pstore, the netfilter set that
netsysnative uses, and exynos-drm plus panfrost built in. The build script checks the merged config and fails if a
required option is missing.

## Command line (devices/dream2lte/device.json)

```
console=tty0 loglevel=4 panic=10 log_buf_len=4M printk.devkmsg=on pstore.compress=none
clk_ignore_unused pd_ignore_unused hardware=samsungexynos8895 default_boot_device=soc@0/11120000.ufs
loop.max_part=7 enforcing=0 audit=0 hmos.permissive=1 hmos.noreboot=1 firmware_class.path=/vendor/firmware cma=384M
sysctl.vm.min_free_kbytes=65536
```

- `cma=384M` (the config default is 256 MB): render_service's full-screen buffers are scanned out directly
  (composer, patch 10) and must be contiguous; free pool pages are lent to movable memory, so the cost is small.
- `sysctl.vm.min_free_kbytes=65536` (THP had set 45 MB): brcmfmac allocates its receive buffers atomically, and
  CMA pages cannot serve those. Its rings are also topped up from every interrupt (OpenHarmony kernel patch,
  `brcmf_proto_msgbuf_rx_trigger`): upstream refills only when buffers come back, so one failed allocation left
  WiFi associated with no data coming in.

- `hardware=` sets `ohos.boot.hardware`, which init uses to pick `/vendor/etc/init.<hardware>.cfg` and
  `fstab.<hardware>`.
- OpenHarmony ueventd creates `/dev/block/by-name` only for the device that `default_boot_device=` names. With a
  mainline DT the UFS controller is `/sys/devices/platform/soc@0/11120000.ufs`.
- `clk_ignore_unused pd_ignore_unused` keep the clocks and power domains that S-Boot left on (display, UFS) running
  while drivers without full clock descriptions probe.

## Display and GPU on mainline

- **exynos-drm** (`DRM_EXYNOS8895_DECON`) provides `/dev/dri/card0`: one DECON-F CRTC driving the S6E3HA6 panel,
  1440x2960, a single primary plane (XRGB/ARGB/XBGR/ABGR8888, immutable zpos), real vblank interrupts, **no
  IOMMU**. Scanout buffers must therefore be physically contiguous (CMA pool, 384 MB with `cma=384M`), so the allocator takes
  only the composer's framebuffer target from exynos-drm dumb buffers. Backlight is
  `/sys/class/backlight/panel` (0..2916).
- **panfrost** drives the Mali-G71 MP20 (`/dev/dri/renderD128`) with its own MMU and reads any dma-buf.
- `CONFIG_DRM_FBDEV_EMULATION` provides `/dev/fb0` for `hmos.fbtest=1` (hmos-preinit colour bars).

## Not ported

From hmos2sweet's patches: 0008/0010/0011/0013/0014 (Qualcomm firmware, icnss, subsystem restart), 0016/0017
(sweet's vibrator and NFC). `OHOS_DM_PARTNAME` is not needed because the loop layout needs no dm names. 
