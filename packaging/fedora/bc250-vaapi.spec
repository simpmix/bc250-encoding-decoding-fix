# VA-API video encoding and decoding for the AMD BC-250 (Cyan Skillfish).
# For Bazzite, Silverblue, Kinoite, Fedora and anything else rpm-based.
#
# ⚠️ On an image-based system (Bazzite and the other rpm-ostree ones) this
# is layered, not installed:
#
#     rpm-ostree install ./bc250-vaapi-26.09.2-1.fc*.x86_64.rpm
#     systemctl reboot
#
# ⚠️ Installing it does not switch anything on by itself. The driver is
# only used on a machine that really is a BC-250, decided at session start
# by the environment generator. See that file for why.

%global _commit main
%global debug_package %{nil}

Name:           bc250-vaapi
Epoch:          1
Version:        0.5.9
Release:        1%{?dist}
Summary:        VA-API video encoding and decoding for the AMD BC-250

License:        GPL-3.0-only
URL:            https://github.com/simpmix/bc250-encoding-decoding-fix
Source0:        %{url}/archive/refs/heads/%{_commit}.tar.gz#/%{name}-%{version}.tar.gz

ExclusiveArch:  x86_64

BuildRequires:  gcc
BuildRequires:  gcc-c++
BuildRequires:  cmake
BuildRequires:  pkgconfig
BuildRequires:  libva-devel
BuildRequires:  libdrm-devel
BuildRequires:  vulkan-headers
BuildRequires:  vulkan-loader-devel
BuildRequires:  glslang
# H.264 through libx264, which Fedora itself does not ship: it comes from
# RPM Fusion. Build --without x264 where that is not enabled, and H.264
# falls back to the compute encoder.
%bcond_without x264
%if %{with x264}
BuildRequires:  pkgconfig(x264)
%endif
# HEVC through libx265, which also comes from RPM Fusion.
%bcond_without x265
%if %{with x265}
BuildRequires:  pkgconfig(x265)
%endif

Requires:       libva
Requires:       libdrm
Requires:       vulkan-loader

%description
The AMD BC-250 has no usable video engine, so recording, streaming and
playback all fall back to the processor. This is a VA-API driver that does
the work itself: it encodes H.264 and HEVC with Vulkan compute shaders on
the board's 40 compute units, and decodes H.264 and H.265 on the
processor. Any application that speaks VA-API finds it, where otherwise it
would find nothing at all - no other VA-API driver initialises on this
hardware.

Measured on the board at 1920x1080: encoding reaches 129 frames per second
with H.264 and 113 with HEVC, decoding 119 with H.264 and 96 with H.265.
Every picture comes out sample for sample as the reference decoder makes
it.

Faster than nothing, not faster than everything: a threaded software
decoder reaches around 360 frames per second on the same processor. This
driver is for an application that asks for VA-API and would otherwise be
told there is none.

%prep
%autosetup -n %{name}-%{_commit}

%build
# ⚠️ THE PREFIX IS NOT A DETAIL. The shaders are looked for at a path
# compiled into the library, which CMake derives from
# CMAKE_INSTALL_PREFIX. With the default they would land under
# /usr/local/share, where a package may not write.
#
# ⚠️ And the tests are deliberately not built: on some versions they are
# missing includes and fail the whole build, while the library itself is
# perfectly well.
cd approach1-compute-encoder
%cmake \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DLIBVA_DRIVERS_PATH=%{_libdir}/dri \
    -DBC250_WITH_X264=%{?with_x264:ON}%{!?with_x264:OFF} \
    -DBC250_WITH_X265=%{?with_x265:ON}%{!?with_x265:OFF} \
    -DBUILD_TESTS=OFF
%cmake_build

%install
cd approach1-compute-encoder
install -Dpm 0644 %{_vpath_builddir}/bc250_drv_video.so \
    %{buildroot}%{_libdir}/dri/bc250_drv_video.so

install -d %{buildroot}%{_datadir}/bc250/shaders
install -pm 0644 %{_vpath_builddir}/*.spv \
    %{buildroot}%{_datadir}/bc250/shaders/

if [ -f %{_vpath_builddir}/bc250_stats ]; then
    install -Dpm 0755 %{_vpath_builddir}/bc250_stats \
        %{buildroot}%{_bindir}/bc250_stats
fi

cd ..
install -Dpm 0755 packaging/common/60-bc250-vaapi \
    %{buildroot}%{_prefix}/lib/systemd/user-environment-generators/60-bc250-vaapi

%files
%license LICENSE
%doc README.md
%{_libdir}/dri/bc250_drv_video.so
%{?_bindir}/bc250_stats
%dir %{_datadir}/bc250
%dir %{_datadir}/bc250/shaders
%{_datadir}/bc250/shaders/*.spv
%{_prefix}/lib/systemd/user-environment-generators/60-bc250-vaapi

%changelog
* Sun Dec 20 2026 BC-250 Project Contributors <support@bc250.org> - 1:0.5.9-1
- Add Telemetry Protocol v3 (p95/p99/max latency, codec/backend/bitrate, O_NOFOLLOW shm, --csv, --watch sparklines)
- Add end-to-end HEVC/HDR10 SPS VUI colourimetry parsing/emission and H.264 x264 VUI + opt-in intra-refresh parity
- Enforce libx265 thread pools via x265_param_parse (3.x/4.x compatible), strict CBR/HRD, VA_RC_ICQ CRF, AVX2 NV12/P010 de-interleave, and P010/fit_to_surface guards
- Fix CPU SIMD ME unpadded 1080p heap over-read, add AVX2 half-pel SAD, fix half-pel mv_cost, and replace strtok with strtok_r
- Fix missing Intra16x16DCLevel block in raw H.264 IDR path, isolate HEVC rc_target_percentage, and round NTSC SeqParam framerates
- Centralize strict strtol env parsing and atomic cmdline thread parsing in bc250_env.h; add TelemetryStatsTest (18 CTest suites) and strict zero-stderr FFmpeg CI oracle
- Integrate PR #75-#78: VA-API failure propagation/stale-segment clearing, QP 12 1440p noise script, rc_bench --gpu, and exponential high-bitrate QP floor curve

* Wed Dec 09 2026 BC-250 Project Contributors <support@bc250.org> - 1:0.5.8-1
- Size VAEncCodedBufferType backing stores for worst-case high-entropy frames with multi-element and overflow guards
- Reassemble partial VA_SLICE_DATA_FLAG_BEGIN/MIDDLE/END slice deliveries in H.264 and HEVC decode
- Enforce allocation capacity bounds in vaBufferSetNumElements() and resolve -Waddress warnings
- Add H.264 compute-to-x264 rate-control reachability fallback, startup QP bias, strict env parsing, and adaptive HEVC worker defaults
- Harden opt-in DMA-BUF linear plane validation and add VK_EXT_image_drm_format_modifier foreign layout support
- Add PartialSliceTest, RateControlFallbackTest, and expanded VA-API/DMA-BUF integration tests

* Mon Dec 07 2026 BC-250 Project Contributors <support@bc250.org> - 1:0.5.7-1
- Bit-exact ITU-T H.264 deblocking filter (chroma filtering, strong bS=4, MB raster order)
- Edge-replication padding for cropped 1080p surfaces with coded-dimension crop and surface bounds guards
- Propagate VUI colour metadata from client packed SPS headers into driver SPS
- Bounded vaSyncSurface() settle wait with per-surface slot tracking and Tier 3 failover decoupling
- Fix chroma-DC P_Skip misindexing drift and add encoder/decoder drift harness
- Add SyncSurfaceTimeoutTest, SPS VUI and VA-API integration tests, and compiler warning cleanups

* Wed Nov 11 2026 BC-250 Project Contributors <support@bc250.org> - 1:0.5.6-1
- AVX2 256-bit residual addition SIMD with 16-bit signed saturating overflow protection
- AVX2/SSE2 SIMD acceleration for 10-bit integer-pel HEVC motion compensation
- Vectorized SSE2 chroma P010/NV12 de-interleaving in encoder
- Active rate control frame pacing integrated into VA-API end picture
- Comprehensive unit tests for HEVC 10-bit motion compensation and residual addition

* Wed Nov 11 2026 BC-250 Project Contributors <support@bc250.org> - 1:0.5.5-1
- AVX2 SIMD acceleration for 10-bit HEVC motion compensation, SAO and residual addition (closes #64)
- 16-thread parallel surface loading and AVX2 P010 packing/unpacking
- Enhanced rate control with adaptive frame pacing and burst limiting
- Avoid redundant GPU compute fence syncs on video playback decode surfaces

* Mon Nov 02 2026 BC-250 Project Contributors <support@bc250.org> - 1:0.5.4-1
- Synchronize versioning with Release v0.5.4 and integrate bc250_stats telemetry
- Support dynamic dlopen x264/x265 probing and RPM Fusion bcond toggles

* Tue Sep 22 2026 SkillFishOS <info@mtsistemi.it> - 26.09.2-1
- H.264 and H.265 decoding through VAEntrypointVLD, bit-exact against the
  reference decoder
- H.265 decoding reaches 96 frames per second at 1920x1080 on the board
