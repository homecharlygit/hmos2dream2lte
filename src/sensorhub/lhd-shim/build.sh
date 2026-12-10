#!/bin/sh
# libhardware_legacy.so stand-in for Broadcom's lhd on HarmonyOS (no Android property service / binder suspend).
# usage: build.sh <bionic libc.so to link against> [out dir]
set -e
here=$(dirname "$0")
out=${2:-.}
clang --target=aarch64-linux-android29 -O2 -fPIC -shared -nostdlib -fuse-ld=lld \
  -Wl,-soname,libhardware_legacy.so -o "$out/libhardware_legacy.so" "$here/libhardware_legacy.c" "$1"
