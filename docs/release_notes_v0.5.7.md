# Release v0.5.7: Bit-Exact H.264 Deblocking, SPS VUI Colour, Edge Padding & SyncSurface Recovery

Release **v0.5.7** hardens H.264 encoder correctness, colour accuracy, and GPU-contention recovery for the **AMD BC-250 (Cyan Skillfish)** custom VA-API driver, integrating community fixes from [PR #65](https://github.com/simpmix/bc250-encoding-decoding-fix/pull/65) (`@nglmercer`) and [PR #66](https://github.com/simpmix/bc250-encoding-decoding-fix/pull/66) (`@loomen`) along with review hardening, warning cleanups, and expanded CI test coverage.

### 🚀 Key Highlights & Critical Improvements

#### 1. Bit-Exact ITU-T H.264 In-Loop Deblocking & Chroma Drift Elimination
* **Bit-Exact Deblock Shader (`approach1-compute-encoder/shaders/deblock_filter.comp`)**: Implements chroma deblocking, strong `bS = 4` filtering, and ITU-T H.264 §8.7 macroblock raster ordering via per-row compute walkers synchronized with 2-MB-lag row progress counters (`deblock_progress_buffer`), bounded spin protection on BC-250 hardware, and explicit `pcs.spin_limit != 0xFFFFFFFFu` checks.
* **Chroma-DC `P_Skip` Fix (`approach1-compute-encoder/src/encoder_h264.c`)**: Removes the `quality_level >= 5` chroma-DC shortcut (which previously misindexed `dc_coeff[mb * 2 + ...]`), eliminating reference/decoder chroma drift.
* **Reconstruction Drift Harness (`tools/drift-harness/`)**: Adds an automated frame-by-frame bit-exactness oracle comparing encoder reconstruction directly against FFmpeg's decoded output, alongside `BC250_DUMP_BITSTREAM` and bounded `BC250_DUMP_START` / `BC250_DUMP_COUNT` frame-window diagnostics.

#### 2. Edge-Replication MB Padding & SPS VUI Colour Signalling
* **Edge Replication (`pad_replicate_edges()` in `gpu_compute.c` & `encoder_h264.c`)**: Replicates the rightmost visible column and bottom visible row into macroblock-alignment padding (e.g. `1920x1080` in `1920x1088`), computes visible dimensions from MB-aligned coded geometry (`width_in_mbs * 16`, `height_in_mbs * 16`) with bounds checks, clamps copies to the allocated `gpu_image_t` extents, and waits at `VK_PIPELINE_STAGE_TRANSFER_BIT` on external `image_ready_semaphore` writers before copying (`BC250_NO_PAD=1` opts out).
* **SPS VUI Colour Propagation (`bitstream.c`, `va_backend.c`, `encoder_h264.c`)**: Parses VUI `video_signal_type` metadata (`video_format`, `video_full_range`, `colour_primaries`, `transfer_characteristics`, `matrix_coefficients`) from client `VAEncPackedHeaderSequence` buffers (`h264_parse_sps_video_signal()`) and propagates them into emitted SPS headers, with per-picture state resets in `bc250_BeginPicture()`.

#### 3. `vaSyncSurface()` Settle Recovery & GPU Contention Resync
* **Bounded Settle Wait (`va_backend.c`, `gpu_compute.c`)**: On GPU fence timeout (`BC250_GPU_TIMEOUT_MS`, default `16 ms` live / `50 ms` offline), `bc250_SyncSurface()` now runs a bounded `gpu_compute_settle_slot()` wait (`BC250_SYNC_SURFACE_TIMEOUT_MS`, default `2000 ms` on GPU hardware and `15000 ms` on software Vulkan `VK_PHYSICAL_DEVICE_TYPE_CPU`, validated via `strtol()`) instead of failing immediately with `VA_STATUS_ERROR_OPERATION_FAILED`.
* **Per-Surface Slot Tracking & Tier 3 Resync Decoupling (`va_backend.h`, `va_backend.c`, `encoder_h264.c`, `dynamic_governor.c`)**: Tracks exact submitted `gpu_slot` per surface (`h264_encoder_last_gpu_slot()`) so non-GPU-submitted frames (`begin_picture` timeout, Tier 3 failover `P_Skip`, or `x264`) never wait on stale slots; accounts skipped timeout frames via `dynamic_governor_update_skipped()`; and decouples internal timeout `resync_idr` recovery from `force_idr` so `GOV_TIER_3_FAILOVER` can emit cooldown `P_Skip` frames cleanly.

#### 4. Warning Cleanups, CodeQL File Creation Hardening & Test Expansion
* **Compiler Warning & Atomic Cleanups**: Resolved `-Wstringop-truncation` warnings in `telemetry.c`, `-Wformat-truncation` in `tools/bc250_stats.c`, and unused-variable warnings in `encoder_h265.c`, and switched `resync_logs` / `settle_log_count` logging counters to C11 atomics.
* **Explicit Safe File Modes**: Replaced raw `fopen(..., "ab"/"wb")` calls in `BC250_DUMP_BITSTREAM` (`encoder_h264.c`) and `tools/drift-harness/harness.c` with `open(..., O_WRONLY | O_CREAT | ..., 0600/0644)` + `fdopen()`.
* **Expanded Test & Documentation Coverage**: Integrated `SyncSurfaceTimeoutTest`, added SPS VUI round-trip/malformed-input coverage in `BitstreamTest` (`tests/test_bitstream.c`), added packed-SPS VUI propagation, cropped edge-padding clamp, and Tier 3 slot-tracking VA-API tests in `VaApiDriverTest` (`tests/test_va_api.c`), and updated `README.md` and `docs/testing-guide.md`.

#### 5. Packaging & Version Synchronization
* Synchronized release version to **v0.5.7** across `approach1-compute-encoder/CMakeLists.txt`, `audio-fix/dkms.conf`, `packaging/debian/changelog`, `packaging/fedora/bc250-vaapi.spec`, `packaging/arch/PKGBUILD`, `packaging/build.sh`, `build_and_install.sh`, `approach1-compute-encoder/src/telemetry.c`, and `tools/` diagnostic/installer scripts.
