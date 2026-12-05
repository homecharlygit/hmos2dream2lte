#!/bin/bash
# Build hmos-gpt (static aarch64, for TWRP which has no sgdisk) into prebuilt/repart/, plus a host copy for tests.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$REPO/prebuilt/repart"
aarch64-linux-gnu-gcc -static -O2 -Wall -o "$REPO/prebuilt/repart/hmos-gpt" "$REPO/src/repart/hmos-gpt.c"
aarch64-linux-gnu-strip "$REPO/prebuilt/repart/hmos-gpt"
gcc -O2 -Wall -o "$REPO/prebuilt/repart/hmos-gpt-host" "$REPO/src/repart/hmos-gpt.c"
echo "built $REPO/prebuilt/repart/hmos-gpt"
