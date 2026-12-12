# Release v0.5.8: Coded-Buffer Sizing, Partial Slice Reassembly, H.264 Reachability Fallback & DMA-BUF Validation

Release **v0.5.8** integrates [PR #68](https://github.com/simpmix/bc250-encoding-decoding-fix/pull/68)–[PR #74](https://github.com/simpmix/bc250-encoding-decoding-fix/pull/74) (`@nglmercer`), pairing VA-API coded-buffer sizing and partial slice reassembly with H.264 compute-to-x264 bitrate-reachability fallback, resolution-adaptive HEVC worker scaling, experimental `BC250_ENABLE_DMABUF_IMPORT=1` linear layout validation & `VK_EXT_image_drm_format_modifier` support, validation harness fixes, Node 24 CI action upgrades, and expanded 17-suite CTest coverage.

### 🚀 Key Highlights & Improvements

#### 1. Worst-Case Coded-Buffer Capacity & Partial VA Slice Reassembly (`va_backend.c`, `va_decode.c`, `va_decode_hevc.c`)
* **Worst-Case Coded Backing Stores**: `bc250_CreateBuffer()` sizes `VAEncCodedBufferType` backing stores at least `context_width * context_height * 4 + 65536` bytes with multi-element normalization and `bc250_BufferSetNumElements()` capacity enforcement.
* **Shared Partial-Slice Compaction**: Both H.264 (`bc250_dec_compact_slices()`) and HEVC (`bc250_hevc_dec_compact_slices()`) reassemble `VA_SLICE_DATA_FLAG_BEGIN`, `MIDDLE`, and `END` deliveries via `bc250_compact_slice_chunks()` with strict orphan/nested/bounds guards.

#### 2. H.264 Rate-Control Reachability Fallback & HEVC Worker Scaling (`encoder_h264.c`, `encoder_h265.c`, `rate_control.c`)
* **IDR-Safe Compute-to-x264 Fallback**: Keeps a dormant `libx264` fallback in compute/hybrid mode (`BC250_H264_X264_FALLBACK=1`, opt-out via `0`, `BC250_H264_BACKEND=gpu`, CQP, forced-QP, or ICQ), switching permanently with a forced IDR and pipelined pending-frame drain (`bc250_EndPicture()`) on sustained QP-max saturation or 1-second post-filler emitted-rate overshoot (`BC250_H264_X264_FALLBACK_PERCENT`, default `103`, range `101..200`).
* **Startup QP Calibration & Hardening**: Adds codec-specific `rc.qp_bias` (`+12` default via `BC250_H264_RC_QP_BIAS`, `-12..24`), strict `strtol()` env validation, overflow-safe percentage checks, fallback window resets on dynamic bitrate/fps/mode changes, and zero-initialized `rate_control_t` test fixtures.
* **Resolution-Adaptive HEVC Workers**: Caps default HEVC entropy threads at `4` (`<= 1080p`) and `8` (`> 1080p`), while honoring valid explicit `BC250_HEVC_THREADS` / `BC250_MAX_CPU_THREADS` overrides.

#### 3. Experimental DMA-BUF Import Hardening & Foreign Linear Layouts (`gpu_compute.c`, `va_backend.c`)
* **Strict Layout & Bounds Validation**: Keeps `BC250_ENABLE_DMABUF_IMPORT=1` opt-in while validating pixel format (NV12/P010), dimensions, pitches, non-overlapping plane offsets, buffer `data_size`, non-tiled descriptors, `vkGetMemoryFdPropertiesKHR` memory types, and post-bind Vulkan subresource layouts (`gpu_compute_get_nv12_layout()`).
* **Explicit Linear DRM Format Modifier Support**: Uses `VK_EXT_image_drm_format_modifier` (`DRM_FORMAT_MOD_LINEAR`) when available to import foreign linear UV offsets without layout mismatch and records real bind offsets across CPU/GPU paths.

#### 4. Tooling, CI & Expanded Regression Coverage (17 CTest Suites)
* Fixed FFmpeg `-i` / `-fps_mode` ordering in [`tools/quality_test.sh`](../tools/quality_test.sh) and locale comma-decimal normalization for both encoded and libx264 reference timings in [`tools/perf_test.sh`](../tools/perf_test.sh).
* Upgraded GitHub Actions workflows to Node 24 runtime majors (`actions/checkout@v7`, `actions/upload-artifact@v7`, `softprops/action-gh-release@v3`).
* Added `RateControlFallbackTest` ([`approach1-compute-encoder/tests/test_rate_control_fallback.c`](../approach1-compute-encoder/tests/test_rate_control_fallback.c)), expanded `PartialSliceTest` and `VaApiDriverTest` (positive NV12/P010 foreign-layout DMA-BUF export/re-import round-trips and negative layout rejection cases), and fixed uninitialized stack `rate_control_t` fixtures in `EncodeBitstreamTest` and `DynamicGovernorTest`.
