# Release v0.5.9: Telemetry v3, HEVC/HDR10 VUI, AVX2 SIMD Upgrades, Raw H.264 IDR Fix & Strict Parsing Hardening

Release **v0.5.9** delivers major observability, colourimetry, SIMD performance, bitstream conformance, and hardening upgrades across H.264, HEVC, `libx264`/`libx265`, CPU SIMD motion estimation, the dynamic governor, and CI verification (**18/18 CTest suites** plus strict zero-stderr FFmpeg decode oracle).

### 🚀 Key Highlights & Improvements

#### 1. Telemetry Protocol v3 & `bc250_stats` Upgrades (`telemetry.h`, `telemetry.c`, `tools/bc250_stats.c`)
* **Backwards-Compatible v3 ABI**: Appended `width`, `height`, `codec_name`, `backend_name`, `measured_bitrate_bps`, `last_encode_bytes`, `max_latency_ms`, `p95_latency_ms`, `p99_latency_ms`, `budget_utilization_pct`, and `intra_refresh_active` while preserving read compatibility with v2 files.
* **Live Latency & CLI Observability**: Added zero-allocation `bc250_latency_tracker_t` across H.264 (`x264`, `x264-fallback`, `compute`) and HEVC (`x265`, `hevc-cpu`) backends, `O_NOFOLLOW` + `fstat()` shm hardening, RFC 8259 JSON escaping, `--csv` benchmark output, and `--watch` latency sparklines.

#### 2. End-to-End HEVC / HDR10 VUI Colourimetry & `x264`/`x265` Parity
* **HEVC / HDR10 VUI** (`hevc_ps.{h,c}`, `encoder_h265.{h,c}`, `va_backend.c`): Extended `hevc_ps_read_sps()` to parse ITU-T H.265 E.2.1 VUI (`aspect_ratio_info`, `EXTENDED_SAR`, `overscan`, `video_signal_type`, `colour_description`), added `hevc_parse_sps_video_signal()` and `hevc_encoder_set_video_signal_from_sps()` (forcing an IDR on mid-stream VUI changes), emitted spec-exact VUI in `write_sps()`, and wired `VAEncPackedHeaderSequence` for HEVC contexts.
* **`libx265` Pool, Rate-Control & SIMD Fixes** (`encoder_x265.{h,c}`, `encoder_h265.c`): Enforced computed thread counts via `x265_param_parse("pools", ...)` (compatible with both `libx265` 3.x and 4.x), enabled strict CBR (`bStrictCbr`, `bEmitHRDSEI`, `vbvMaxBitrate`), added `VA_RC_ICQ` CRF forwarding, opt-in intra-refresh (`BC250_X265_INTRA_REFRESH` / `BC250_INTRA_REFRESH`), `fit_to_surface()` + P010 guards, and AVX2 NV12 & P010 chroma de-interleaving kernels.
* **`libx264` & Fallback Parity** (`encoder_x264.{h,c}`, `encoder_h264.c`): Forwarded SPS VUI colourimetry tags to `libx264` with reopen on change and added opt-in periodic intra-refresh (`BC250_INTRA_REFRESH` / `BC250_X264_INTRA_REFRESH`).

#### 3. Bug Fixes & Conformance Hardening
* **Raw H.264 IDR Fix** (`encoder_h264.c`): Emitted the mandatory `Intra16x16DCLevel` CAVLC block (ITU-T H.264 7.3.5.3) in `h264_encoder_encode_raw()`, resolving the pre-existing `[h264] error while decoding MB 1 0` FFmpeg oracle error.
* **CPU SIMD Motion Estimation** (`cpu_simd_me.c`): Bounded `cpu_simd_me_search_frame()` to exact `(width, height)` and zeroed partial edge MBs (preventing a 15 KB heap over-read on unpadded `1920x1080` buffers), rejected zero dimensions, switched `strtok()` → `strtok_r()`, relaxed-atomic SIMD dispatch caching, deduplicated half-pel SAD into shared AVX2/SSE2/scalar kernels, and fixed half-pel `mv_cost` comparison.
* **VA Backend & Dynamic Governor** (`va_backend.{h,c}`, `dynamic_governor.{h,c}`): Isolated `hevc_state.rc_target_percentage` from `h264_state.rc_target_percentage`, fixed NTSC framerate rounding (`(num + den / 2) / den`) in both H.264 and HEVC `VAEncSequenceParameterBuffer` and `VAEncMiscParameterTypeFrameRate`, guarded governor against `NaN` latencies, and added `deadline_misses` and `peak_latency_ms`.
* **Centralized Strict Env Parsing** (`bc250_env.h`): Replaced five duplicated, non-thread-safe `atoi()`-based `get_cmdline_threads()` implementations and remaining unsafe `atoi()` env parses (`BC250_QP_MIN`, `BC250_FORCE_QP`, `BC250_CQP`, `BC250_HEVC_QP`, `BC250_HEVC_GOP`, `BC250_HEVC_SLICES`, `BC250_SLICES_PER_FRAME`, `BC250_GPU_TIMEOUT_MS`, `BC250_HEVC_FRAMES`, `BC250_CPU_CORES`, `BC250_CPU_THREADS`) with strict `strtol()` validation and atomic `/proc/self/cmdline` caching.

#### 4. Tests & Strict CI Verification (18 CTest Suites)
* Added `TelemetryStatsTest` ([`test_telemetry.c`](../approach1-compute-encoder/tests/test_telemetry.c)), expanding the suite to **18 CTest suites**.
* Expanded `X264BackendTest`, `X265BackendTest`, `DynamicGovernorTest`, `CpuSimdMeTest` (unpadded 1080p bounds, randomized stride SAD, deterministic `+2` qpel half-pel, invalid env checks), `HevcEncodeBitstreamTest` (8-bit BT.709 + `EXTENDED_SAR`, mid-GOP IDR trigger, 10-bit HDR10 BT.2020/PQ round-trips, invalid env checks), and `EncodeBitstreamTest` (`Intra16x16DCLevel` payload growth and invalid `BC250_QP_MIN`).
* Added a `bc250_stats` CLI smoke check and tightened the CI FFmpeg oracle to fail on any non-empty `ffmpeg -v error` stderr output across both H.264 and HEVC decode passes.
