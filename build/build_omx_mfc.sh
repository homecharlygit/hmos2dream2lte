#!/bin/bash
# MFC hardware video decoder: OMX core (libOMX_Core.z.so) for codec_host -> patches/57-mfc-omx/files/lib64,
# plus the test tools (mfc_dectest: V4L2 only; vdec_ndk_test: through av_codec_service) -> build/work/omx-mfc.
# Needs make_sysroot.sh and fetch_oh_sources.sh done first, and the OMX IL 1.1.2 headers in
# $OH_SRC/third_party_openmax/api/1.1.2.
set -e
. "$(dirname "$0")/env.sh"
S=$REPO/src/omx-mfc; P=$REPO/patches/57-mfc-omx; B=$WORK/omx-mfc; mkdir -p "$B" "$P/files/lib64"
O=$OH_SRC
INC="-I$O/third_party_openmax/api/1.1.2 -I$O/drivers_peripheral/codec/interfaces/include -I$O/drivers_peripheral/base"
ohos-clang++ -std=c++17 -O2 -fPIC -shared -Wall -Wno-unused-private-field $INC -o "$B/libOMX_Core.z.so" "$S/omx_mfc.cpp" \
  -Wl,-soname,libOMX_Core.z.so -Wl,--no-undefined -lhilog -lc++ -lc
llvm-strip "$B/libOMX_Core.z.so"
cp "$B/libOMX_Core.z.so" "$P/files/lib64/libOMX_Core.z.so"
ohos-clang -O2 -o "$B/mfc_dectest" "$S/mfc_dectest.c"
ohos-clang -O2 -o "$B/vdec_ndk_test" "$S/vdec_ndk_test.c" -lpthread -ldl
llvm-strip "$B/mfc_dectest" "$B/vdec_ndk_test"
ls -l "$B"
