# Testing & Verification Guide on BC-250 Hardware

This guide covers safety procedures, automated test runners, and real-world test pipelines for validating the BC-250 driver (`bc250_drv_video.so`) on Linux.

## 1. Safety Guidelines on Hardware

When working with development drivers or testing extreme workloads on the BC-250:

1. **Use a secondary machine via SSH:** If a GPU hang occurs, the desktop display will freeze. An SSH session allows you to monitor kernel messages (`dmesg -w`), capture backtraces, or reboot safely (`sudo reboot`).
2. **Monitor temperatures:** Monitor APU temperature and power with:
   ```bash
   watch -n 1 sensors
   # or
   amdgpu_top
   ```
3. **Module Loading:** When testing audio fix kernel updates, unload the previous version cleanly:
   ```bash
   sudo rmmod bc250_audio_fix
   sudo insmod bc250_audio_fix.ko
   ```
4. **Recovery:** If an unrecoverable hard lock occurs, hold the physical power button or use the kernel SysRq keys (`Alt + SysRq + R-E-I-S-U-B`) to trigger a clean disk sync and restart.

## 2. Automated Diagnostic Tool

Run the self-contained diagnostic script to verify device detection, active compute units, and run an automated encoding benchmark:

```bash
./tools/bc250_diagnose.sh
```

This script verifies:
* PCI Device ID matches Cyan Skillfish (`0x1002:0x13fe`).
* Vulkan compute queues and memory heaps.
* DKMS audio fix status (`bc250_audio_fix`).
* VA-API entrypoints and profiles with `vainfo`.
* Performs a 100-frame hardware encode test.

## 3. Unit Test Suite

Run the internal CTest test suite covering bitstream writers, CABAC/CAVLC entropy, motion estimation kernels, dynamic governor, telemetry v3, VA-API entrypoints, partial slice compaction, timeout recovery, rate-control fallback controls, and runtime CPU backends:

```bash
cd approach1-compute-encoder
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
```

The standard cases run headless with software Vulkan. The x264 and x265 tests are built when their headers are available.
1. `BitstreamTest`
2. `CavlcUnitTest`
3. `VaApiDriverTest`
4. `SyncSurfaceTimeoutTest` (`BC250_GPU_TIMEOUT_MS=1` `vaSyncSurface()` settle & bitstream regression)
5. `PartialSliceTest` (H.264 & HEVC `VA_SLICE_DATA_FLAG_BEGIN/MIDDLE/END` reassembly and malformed-sequence rejection)
6. `EncodeBitstreamTest`
7. `HevcEncodeBitstreamTest`
8. `CpuSimdMeTest`
9. `DynamicGovernorTest`
10. `CabacRoundtripTest`
11. `McUnitTest`
12. `IntraPredUnitTest`
13. `HevcTransformUnitTest`
14. `HevcMcUnitTest` (8-bit & 10-bit HEVC SIMD motion compensation and saturating residual addition)
15. `RateControlFallbackTest` (startup `rc.qp_bias` persistence, strict env validation for `BC250_H264_RC_QP_BIAS` & `BC250_H264_X264_FALLBACK_PERCENT`, and fallback opt-out guards)
16. `TelemetryStatsTest` (telemetry v3 ABI round-trip, rolling p95/p99/max latency & bitrate tracker, truncated-file SIGBUS guard, v2 backwards compatibility, and concurrent seqlock stress test)
17. `X264BackendTest` (libx264 dynamic dlopen probing, profiles, rate control, preset selection, intra-refresh, and VUI colorimetry reopen)
18. `X265BackendTest` (libx265 dynamic dlopen probing, thread-pool enforcement, strict CBR, ICQ/CRF, intra-refresh, VUI colorimetry, AVX2/SSE2 chroma de-interleaving bit-exactness, 10-bit P010, and dynamic bitrate reconfiguration)
19. `VaConfigTest` (entrypoint, render-target format, and rate-control negotiation without Vulkan)
20. `DmabufSyncTest` (synthetic pending fences from a second Vulkan device on NV12 and P010 surfaces, skipped when the relevant capabilities or a pending fence are unavailable)

`./tools/test_decoder_pixels.sh approach1-compute-encoder/build` generates its own H.264 Baseline/High and HEVC Main/Main 10 streams. It compares normalized active samples both through the standalone decoders and through FFmpeg's VA-API path against the FFmpeg software decoder, including frame order. The test-only display frontend lets the VA-API driver run against software Vulkan without a DRM render node.

Pass a render node as the second argument to run the same pixel comparison through the board's DRM display frontend with the locally built driver:

```sh
./tools/test_decoder_pixels.sh approach1-compute-encoder/build /dev/dri/renderD128
```

## BC-250 qualification

Use a local build and a render node for PCI ID `1002:13fe`. The script uses process-local driver and shader paths and writes results in a new directory. It needs FFmpeg, FFprobe, Python 3, and an existing working Mesa Vulkan setup.

```sh
cmake -S approach1-compute-encoder -B approach1-compute-encoder/build \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON -DBUILD_GPU_CONTENTION=ON
cmake --build approach1-compute-encoder/build --parallel
./tools/qualify_bc250.sh approach1-compute-encoder/build /dev/dri/renderD128 bc250-qualification
```

The script requires explicit PASS markers for the same-driver DMA-BUF round-trip, foreign-layout NV12 and P010 GPU pixel copies, and the synthetic cross-context fence test for both formats. The fence fixture attaches a second Vulkan device's completion fence to the tested DMA-BUF. To qualify zero-copy with a real compositor or capture producer, separately exercise its exported descriptors, pending writes, consumer pixel correctness, and rejected-import retry through the producer's fallback. A same-driver round-trip or paced FFmpeg upload does not qualify that path.

The streaming workload encodes paced 720p synthetic NV12/H.264 and P010/HEVC Main 10 with and without Vulkan contention. It records the selected encoder backend, realized load, rolling encoder p95 and p99 against the target frame period, and the shortfall between generated and strictly decoded frame counts. Percentiles cover the most recent 128 completed frames or fewer for a shorter run. Timing is diagnostic. The shortfall measures missing pictures in the resulting file. Sunshine capture, network, and display drops require their own end-to-end test. Use `BC250_QUALIFY_FPS`, `BC250_QUALIFY_SECONDS`, and `BC250_QUALIFY_DUTY` to change the defaults.

## 4. Official ITU JCT-VC HEVC Conformance Harness

The driver includes an automated test harness validating conformance against official ITU-T H.265 / ISO/IEC 23008-2 JCT-VC bitstreams.

### Hardware VA-API Driver Conformance (146 of 147 Bit-Exact)
Tests the bitstream directly through the driver via `ffmpeg -hwaccel vaapi` against reference decoders on the BC-250 board:
```bash
./tools/test_vaapi_conformance.sh
```

### Standalone Decoder Direct Path Conformance (147 of 147 Bit-Exact)
Tests the standalone HEVC decoder directly:
```bash
bash tools/build_hevcps.sh /tmp/hevcps
bash tools/test_hevc_conformance.sh "$HOME/jctvc" /tmp/hevcps
```

The standalone harness checks the size and published YUV digest of all eight pictures in `TSUNEQBD_A_MAIN10_Technicolor_2` (10-bit luma and 9-bit chroma). FFmpeg rejects this sequence before VA submission. The VA harness therefore reports one out-of-scope vector.

### Optional VP8, VP9 and JPEG decoding

Both options default to OFF. Install the development packages providing the `vpx` and `libturbojpeg` pkg-config modules for the selected options. An enabled option links that library into the driver. Keep the optional build separate from portable release builds.

```bash
build="$PWD/build-codecs"
cmake -S approach1-compute-encoder -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTS=ON -DBC250_WITH_VPX=ON -DBC250_WITH_JPEG=ON
cmake --build "$build" -j2
BC250_SHADER_DIR="$build" ctest --test-dir "$build" --output-on-failure
./tools/test_vaapi_vpx.sh "$build" /dev/dri/renderD128
./tools/test_vaapi_jpeg.sh "$build" /dev/dri/renderD128
env LIBVA_DRIVER_NAME=bc250 LIBVA_DRIVERS_PATH="$build" BC250_SHADER_DIR="$build" \
    BC250_EXPERIMENTAL_PROFILES=1 vainfo --display drm --device /dev/dri/renderD128
```

The test scripts set the environment for their own processes. Omit the render node for the headless VA frontend. They generate synthetic clips and require VA surfaces at download. The VP8 and VP9 tests compare every displayed sample against FFmpeg. The MJPEG test allows two levels of IDCT rounding and interleaves full-range chroma without a range conversion.

- Set `BC250_EXPERIMENTAL_PROFILES=1` in the client before opening the display. Each option works independently. AV1 stays hidden.
- These synchronous CPU decoders upload NV12 to Vulkan under the driver lock. They require even dimensions and a complete submission per frame. There is no zero-copy or hardware throughput guarantee.
- VP8 and VP9 Profile 0 require sequential decode order in a single context. Recreate the context at a keyframe for a resolution change. Arbitrary external reference replacement and fragmented slices are outside this experiment.
- JPEG Baseline supports a single interleaved 8-bit YCbCr 4:2:0 scan with tables supplied by the client. Progressive, RGB and 4:2:2 JPEG are outside this path.

### P010 to NV12 color checks

Reconfigure CMake after updating so the new `video_proc_p010_to_nv12.comp.spv` is built and installed with the driver. `VaColorTest` checks both planes, fractional levels on a Bayer pattern, range conversion, explicit HDR metadata and peak sensitivity. Same-format scaling and cropping use the existing shaders.

For P010 → NV12 the default is SDR depth reduction. Full input range is preserved unless the output range requests a conversion. Unspecified input range defaults to limited. Set `BC250_VPP_DITHER=0` to disable ordered dithering. The HDR path requires `VAProcColorStandardExplicit` with BT.2020 primaries, PQ transfer and BT.2020 non-constant luminance matrix (9/16/9), plus a BT.709 or unspecified output standard. It applies ST 2084, linear gamut conversion, extended Reinhard and BT.709 transfer. `BC250_HDR_PEAK_NITS` sets the roll-off peak from 100 to 10000 nits, default 1000. HLG, dynamic metadata and display calibration are outside this test.

### CPU codec measurements and AV1 interoperability

```bash
./tools/bench_codec_candidates.py --frames 120 --uhd > codec-baselines.jsonl
./tools/test_av1_hybrid.sh "$build" /dev/dri/renderD128
```

The first command runs FFmpeg and ffprobe over testsrc2. It needs the selected codecs in FFmpeg. Use repeated `--codec` options to select a subset, e.g. `--codec av1 --codec vp9`. JSON lines include coded format, bytes, elapsed time, CPU seconds and throughput for each stage. Encoding includes source generation, both rates include process startup, and each codec uses different quality settings. These short runs measure throughput only. They cannot establish visual quality, sustained latency or frame deadlines.

The second command exercises dav1d → CPU format conversion → VA upload → HEVC Main or Main 10 → VA decode → download → SVT-AV1. It checks strict decoding, pixel format and frame count at both depths. AV1 runs entirely in FFmpeg on the CPU. A VA decoder would still have to handle the [tile groups and parsed parameters submitted by FFmpeg](https://ffmpeg.org/doxygen/trunk/vaapi__av1_8c_source.html).

### Two simultaneous streams

```bash
BC250_QUALIFY_MODE=concurrent BC250_QUALIFY_SECONDS=5 BC250_QUALIFY_FPS=30 \
    ./tools/qualify_bc250.sh "$build" /dev/dri/renderD128 ./results-concurrent
```

Use a new results directory. Concurrent mode runs only paced 720p H.264 and HEVC Main 10 encodes. It uses a separate stats file per process, checks each PID and backend, requires overlapping process lifetimes and compares the decoded picture count to the requested count. Read each `*.summary.json` for rolling p95 and p99. Process overlap includes startup and drain. A complete file can still miss deadlines. The standard qualification mode retains the DMA-BUF and GPU contention checks.

## 5. Real-World Encoding Tests with FFmpeg

### (a) High-Quality VBR Video Encoding (H.264 & HEVC)
```bash
# H.264 VBR (1080p60 @ 8 Mbps)
ffmpeg -vaapi_device /dev/dri/renderD128 -f lavfi -i testsrc=size=1920x1080:rate=60 \
  -vf 'format=nv12,hwupload' -c:v h264_vaapi -b:v 8M -frames:v 300 test_h264.mp4

# HEVC VBR (1080p60 @ 4 Mbps)
ffmpeg -vaapi_device /dev/dri/renderD128 -f lavfi -i testsrc=size=1920x1080:rate=60 \
  -vf 'format=nv12,hwupload' -c:v hevc_vaapi -b:v 4M -frames:v 300 test_hevc.mp4
```

### (b) Constant Bitrate (CBR) Streaming Test
Verify exact target bitrate conformance with filler NALs enabled:
```bash
ffmpeg -vaapi_device /dev/dri/renderD128 -f lavfi -i testsrc=size=1920x1080:rate=60 \
  -vf 'format=nv12,hwupload' -c:v hevc_vaapi -b:v 6M -maxrate 6M -minrate 6M -bufsize 6M -frames:v 300 test_cbr.mp4
```

### (c) Constant Quality (CQP) Archival Encoding
```bash
ffmpeg -vaapi_device /dev/dri/renderD128 -i input.mkv \
  -vf 'format=nv12,hwupload' -c:v hevc_vaapi -qp 18 -frames:v 300 output_cqp18.mp4
```

## 6. Real-World Playback & Decoding Tests

### (a) mpv Hardware Decoding Verification
Verify smooth playback without dropped frames or A/V desync:
```bash
LIBVA_DRIVER_NAME=bc250 mpv --hwdec=vaapi video.mp4
```

### (b) Testing mpv with Display Clock Resampling
Test audio/video sync stability with multi-threaded wavefront parallel processing active on frame 0:
```bash
LIBVA_DRIVER_NAME=bc250 mpv --hwdec=vaapi --video-sync=display-resample video.mp4
```

## 7. Game & VR Streaming Tests

### Sunshine Game Streaming
Apply the optimized Sunshine preset:
```bash
./tools/sunshine_preset/apply_sunshine_preset.sh
```
Verify that GPU encode latency is under 3–5 ms in Sunshine's Web UI statistics.

### WiVRn Wireless VR Streaming
Apply the WiVRn 2-hardware + 1-software stream topology:
```bash
./tools/wivrn_preset/apply_wivrn_preset.sh
```
Verify that motion-to-photon latency is ~36 ms and host CPU utilization remains under 350%.

## 8. Real-Time Telemetry & Diagnostic Verification

### (a) Shared-Memory Atomic Telemetry Monitoring
Monitor dynamic governor state transitions, latency EMA, dropped frame counters, and bitrate tracking:
```bash
# Snapshot inspection:
cat /dev/shm/bc250_stats

# Live updating dashboard:
./tools/bc250_stats --watch

# JSON format for automated monitoring scripts:
./tools/bc250_stats --json
```

### (b) 32-Bit Companion Driver Verification (Steam Link)
Verify that the 32-bit companion driver links cleanly without text relocations:
```bash
# Verify ELF32 architecture and missing DT_TEXTREL:
readelf -h /usr/lib32/dri/bc250_drv_video.so | grep -E 'Class|Machine'
readelf -d /usr/lib32/dri/bc250_drv_video.so | grep -E 'TEXTREL|NEEDED'
```

## 9. Encoder Drift Verification & Timeout Repro Tools

* **Bit-Exact Encoder vs Decoder Drift Harness** ([`tools/drift-harness/README.md`](../tools/drift-harness/README.md)):
  Compares every H.264 compute encoder reconstruction frame bit-for-bit against FFmpeg's decoded output across `BC250_DUMP_RECON_FRAMES=1`, optional bounded frame windows (`BC250_DUMP_START` / `BC250_DUMP_COUNT`), and `BC250_DUMP_BITSTREAM`:
  ```bash
  cd tools/drift-harness
  ./run.sh t720 "testsrc2=s=1280x720:r=60" 30 1280 720
  ```
* **VA-API Fence Timeout Repro**:
  Run `./tools/repro_sync_timeout.sh` to reproduce and verify `vaSyncSurface()` contention handling with `ffmpeg` (`BC250_GPU_TIMEOUT_MS=1`).
