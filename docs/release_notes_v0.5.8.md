# Release v0.5.8: Coded-Buffer Worst-Case Sizing, Partial VA Slice Reassembly & VA-API Hardening

Release **v0.5.8** brings VA-API encode coded-buffer sizing safety and partial VA decode slice reassembly from [PR #68](https://github.com/simpmix/bc250-encoding-decoding-fix/pull/68) and [PR #69](https://github.com/simpmix/bc250-encoding-decoding-fix/pull/69) (`@nglmercer`), along with overflow/capacity hardening, shared decode slice-compaction deduplication, `-Waddress` warning cleanups, and expanded CTest coverage.

### 🚀 Key Highlights & Improvements

#### 1. Worst-Case Coded-Buffer Capacity & Buffer Bounds Hardening (`va_backend.c`, `va_backend.h`)
* **Worst-Case Coded Backing Stores**: `bc250_CreateBuffer()` now sizes `VAEncCodedBufferType` backing stores at least `context_width * context_height * 4 + 65536` bytes so conservative applications sizing buffers from target bitrate rather than worst-case compressed frame size no longer receive silent empty outputs on low-QP / high-entropy frames.
* **Multi-Element & Overflow Safety**: Compares total requested caller bytes (`caller_bytes < min64`) and normalizes to a single element rather than multiplying `minimum * num_elements`, enforces `c->width > 0 && c->height > 0` and 32-bit `size_t`/`UINT32_MAX` arithmetic bounds across buffer creation, and enforces allocated capacity (`alloc_bytes`) in `bc250_BufferSetNumElements()`.

#### 2. Partial VA Slice Reassembly for H.264 & HEVC Decode (`va_decode.c`, `va_decode_hevc.c`, `va_backend.h`)
* **Shared Partial-Slice Compaction**: Both H.264 (`bc250_dec_compact_slices()`) and HEVC (`bc250_hevc_dec_compact_slices()`) now reassemble `VA_SLICE_DATA_FLAG_BEGIN`, `MIDDLE`, and `END` deliveries via the shared `bc250_compact_slice_chunks()` state machine while preserving zero-copy fast handling when all slices use `VA_SLICE_DATA_FLAG_ALL`.
* **Malformed Input & Overflow Guards**: Rejects orphan continuations, nested `BEGIN` before `END`, invalid `slice_data_flag` values, and out-of-range offsets with `VA_STATUS_ERROR_INVALID_PARAMETER`, guards `grow_data()` and render bounds against integer wraparound, and guards zero-byte chunks against `memmove(NULL, ...)`.

#### 3. Compiler Warning Cleanups & Expanded Regression Suite (`tests/test_va_api.c`, `tests/test_partial_slices.c`)
* Eliminated fixed-array pointer `-Waddress` warnings in `bc250_CreateSurfaces2()` (`va_backend.c`).
* Added tiny coded-buffer (`512` byte + `(1, 1024)` multi-element) and `vaBufferSetNumElements` capacity tests in `VaApiDriverTest` (`tests/test_va_api.c`), and added `PartialSliceTest` (`tests/test_partial_slices.c`) covering H.264/HEVC partial reassembly, mixed `ALL`+partial slices, zero-byte `END` continuations, and malformed sequence rejection across all 16 CTest suites.

#### 4. Documentation & Packaging Synchronization
* Synchronized `v0.5.8` across `approach1-compute-encoder/CMakeLists.txt`, `audio-fix/dkms.conf`, `packaging/debian/changelog`, `packaging/fedora/bc250-vaapi.spec`, `packaging/arch/PKGBUILD`, `packaging/build.sh`, `build_and_install.sh`, `approach1-compute-encoder/src/telemetry.c`, and `tools/` scripts, and updated `README.md`, `docs/testing-guide.md`, and `docs/DEVLOG.md`.
