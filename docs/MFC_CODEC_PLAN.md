# Hardware video decoding (MFC) for HarmonyOS: plan

Status (2026-12-09): step 3 done. The OMX core (`src/omx-mfc/omx_mfc.cpp`, patch 57-mfc-omx, built by
`build/build_omx_mfc.sh`) replaces Huawei's `libOMX_Core.z.so`; HCodec in av_codec_service uses it as the hardware
decoder. Through the NDK (`src/omx-mfc/vdec_ndk_test.c`, buffer mode, the same path as an app):

| Stream | Hardware (MFC) | Software decoder |
|---|---|---|
| H.264 High 1080p30, 300 frames | 154 fps, first frame after 67 ms | 99.5 fps |
| HEVC Main 1080p30, 300 frames | 207 fps, first frame after 47 ms | 49 fps |

The first frame is bit-exact with the software decoder for both. MP4 files through the system demuxer (Annex-B
samples, the player's path): H.264 1080p 154 fps, HEVC 1080p 189 fps, again bit-exact. Playback in the Files/Video
player (surface mode, BufferHandle output) shows a correct picture with sound for both.

Notes:
- The core is loaded by av_codec_service (uid 1013, passthrough HDI), not codec_host: the /dev/video* permissions of
  54-mfc-access must allow av_codec_service before they are tightened from 0666.
- The MFC's frame buffers come from CMA (256 MB). The allocator keeps 96 MB of it free from full-screen window
  buffers (d2l_buffer_vdi.cpp); without that reserve the pool was full and the decoder failed with ENOMEM.
  A bigger pool does not fit: cma=512M finds no contiguous 512 MB below 4 GB between the firmware carve-outs and the
  kernel then reserves no CMA at all (no display, no MFC).

`src/omx-mfc/mfc_dectest.c` on the phone (out_boot12 kernel, s5p-mfc-v11.fw):

| Stream | Result |
|---|---|
| H.264 High 1080p30, 300 frames | 300 frames in 1.17 s (~257 fps), first frame after 34 ms, bit-exact with ffmpeg |
| HEVC Main 1080p30, 300 frames | 300 frames in 1.17 s (~257 fps), first frame after 24 ms, correct picture |

Findings for the OMX component:

- Mainline s5p-mfc is the old stateful flow: queue the SPS/PPS buffer alone, STREAMON(OUTPUT), then G_FMT(CAPTURE)
  succeeds once the header is parsed (no initial V4L2_EVENT_SOURCE_CHANGE). CAPTURE is NV12M ("NM12"),
  1920x1088 for 1080p, luma sizeimage = 1920*1088 + 64, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE = 5.
- One access unit per OUTPUT buffer (non-VCL NALs merged with the next slice).
- Nodes: patch 54-mfc-access gives /dev/video0/1 to codec_host (uid 3031) after boot; 0666 for development,
  to be 0660 once the OMX core runs inside codec_host.
- OpenHarmony's `codec_omx_ext.h` and the HDI 2.0 sources are already in build/work/openharmony/drivers_peripheral.

## What HarmonyOS does now

`codec_host` (HDF) loads `libcodec_hdi_omx_server.z.so` (OpenHarmony codec HDI 2.0, OMX IL passthrough), which
`dlopen`s `/vendor/lib64/libOMX_Core.z.so`. Huawei's core offers `OMX.hisi.video.decoder.{avc,hevc,vp9,mpeg2,mpeg4}`
and encoders, all backed by `libomxvdec.so` / `libomxvenc.so` for the Kirin VPU: on the S8+ nothing can open them.
`av_codec_service` (HCodec) then falls back to its software decoders.

## What the hardware has

Mainline `s5p-mfc` drives the Exynos 8895's MFC v11 (v10 interface): stateful V4L2 M2M decoder at `/dev/video0`
(`s5p-mfc-dec`), encoder at `/dev/video1`. Decoder inputs H.264, HEVC, VP8, VP9, MPEG-4/H.263, VC-1; output NV12M
(two planes), NV21M, YUV420M, NV12MT.

## The replacement

A new `libOMX_Core.z.so` (src/omx-mfc, our own code, OMX IL 1.1 headers from Khronos):

- OMX core: `OMX_Init`, `OMX_GetHandle`, `OMX_FreeHandle`, `OMX_ComponentNameEnum`, `OMX_GetRolesOfComponent`,
  `OMX_GetComponentsOfRole`. Keep the `OMX.hisi.video.decoder.avc/hevc/vp9` names so the codec capability list in
  `hdf_default.hcb` stays valid (or rewrite those entries to new names and correct limits: up to 4096x2304 HEVC,
  1080p60 / 2160p30).
- One decoder component on V4L2 M2M:
  - input port: compressed buffers from HCodec (ashmem fds, `CODEC_BUFFER_TYPE_AVSHARE_MEM_FD`) copied into MFC
    OUTPUT buffers (MMAP);
  - resolution change event -> port settings changed (OMX_EventPortSettingsChanged), CAPTURE queue sized from
    `V4L2_CID_MIN_BUFFERS_FOR_CAPTURE`;
  - output port: NV12M CAPTURE buffers (MMAP) copied into the caller's buffers. First version copies (1080p NV12 is
    3 MB a frame, about 90 MB/s at 30 fps); later, import the gralloc dmabufs as `V4L2_MEMORY_DMABUF` when the
    allocator's NV12 layout matches MFC's alignment;
  - state machine Loaded/Idle/Executing, flush (V4L2 `STOP`/`CMD_STOP`), EOS, port enable/disable.
- OpenHarmony's OMX extensions in `codec_omx_ext.h` (buffer types: AVSHARE_MEM_FD for input, HANDLE / DYNAMIC_HANDLE
  for output, `OMX_IndexParamSupportBufferType`, `OMX_IndexParamUseBufferType`, `OMX_IndexParamGetBufferHandleUsage`,
  `OMX_IndexCodecVideoPortFormat`): needed from OpenHarmony `drivers_peripheral` (Apache-2.0), not downloaded yet.
- Encoders: later, same pattern on `/dev/video1`.

## Steps

1. Download `drivers_peripheral/codec` interfaces (codec_omx_ext.h, the HDI 2.0 types) and the OMX IL 1.1 headers.
2. Build a test tool on the phone: decode an H.264 file through V4L2 only (proves the MFC side: firmware, formats).
3. Write the OMX core and the decoder component; build with the existing OHOS sysroot (build/build_ohos.sh).
4. Ship it as a vendor patch replacing `libOMX_Core.z.so` (keep Huawei's for the encoders until ours exist, or
   chain to it), test with Video and Browser playback, check `hidumper -s 3011` (AVCodec) for the hardware path.
