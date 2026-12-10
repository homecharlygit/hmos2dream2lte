#!/bin/sh
# Extract the minimal Android (bionic) runtime that Broadcom's lhd needs from an Android 16 arm64 system image
# (ext4, system-as-root), into a tarball read by patch 32-sensorhub:
#   bin/linker64, lib64/{libc,libm,libdl,libdl_android}.so (com.android.runtime APEX)
#   lib64/{liblog,libutils,libcutils,libbase,libvndksupport,libc++}.so
# libhardware_legacy.so is not taken: lhd gets the stand-in from lhd-shim/ (the Android one waits forever for the
# binder suspend service). The result contains Android binaries: keep it in backup/, never publish it.
#
# usage: make_lhd_runtime.sh <system.img> [out.tgz (default backup/lhd-runtime.tgz)]
# needs: debugfs (e2fsprogs), unzip, fsck.erofs (erofs-utils) if the APEX payload is EROFS
set -e
img=$1
out=${2:-$(cd "$(dirname "$0")/../../.." && pwd)/backup/lhd-runtime.tgz}
[ -f "$img" ] || { echo "usage: $0 <android system.img> [out.tgz]" >&2; exit 1; }
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
mkdir -p "$t/rt/bin" "$t/rt/lib64"
dump() { debugfs -R "dump $1 $2" "$img" 2>/dev/null; [ -s "$2" ] || { echo "missing in the image: $1" >&2; exit 1; }; }
for l in liblog libutils libcutils libbase libvndksupport libc++; do
  dump /system/lib64/$l.so "$t/rt/lib64/$l.so"
done
dump /system/apex/com.android.runtime.apex "$t/runtime.apex"
unzip -q -o "$t/runtime.apex" apex_payload.img -d "$t"
p=$t/apex_payload.img
if file "$p" | grep -qi erofs; then
  mkdir "$t/apex"; fsck.erofs --extract="$t/apex" "$p" >/dev/null
  cp "$t/apex/bin/linker64" "$t/rt/bin/"
  for l in libc libm libdl libdl_android; do cp "$t/apex/lib64/bionic/$l.so" "$t/rt/lib64/"; done
else
  debugfs -R "dump /bin/linker64 $t/rt/bin/linker64" "$p" 2>/dev/null
  for l in libc libm libdl libdl_android; do debugfs -R "dump /lib64/bionic/$l.so $t/rt/lib64/$l.so" "$p" 2>/dev/null; done
fi
for f in bin/linker64 lib64/libc.so lib64/libm.so lib64/libdl.so; do
  [ -s "$t/rt/$f" ] || { echo "missing in the runtime APEX: $f" >&2; exit 1; }
done
chmod 0755 "$t/rt/bin/linker64"; chmod 0644 "$t"/rt/lib64/*.so
mkdir -p "$(dirname "$out")"
tar czf "$out" -C "$t/rt" bin lib64
echo "$out: $(tar tzf "$out" | grep -c '\.so$') libraries + linker64"
