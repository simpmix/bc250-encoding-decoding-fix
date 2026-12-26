#!/usr/bin/env bash
# Compare standalone and VA-API decoder paths against FFmpeg using generated streams.
set -euo pipefail

tools=$(cd -- "$(dirname -- "$0")" && pwd)
build=$(cd -- "${1:-"$tools/../approach1-compute-encoder/build"}" && pwd)
display="$build/tests/libva_headless_display.so"
if [[ ! -f "$display" || ! -f "$build/bc250_drv_video.so" ]]; then
    printf 'Build the driver and its tests in %s first.\n' "$build" >&2
    exit 1
fi
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

"$tools/build_h264dec.sh" "$work/h264dec"
"$tools/build_hevcps.sh" "$work/hevcps"

width=192
height=128
frames=12

check_pixels() {
    local name=$1 decoder=$2 extension=$3 format=$4 bytes_per_sample=$5
    shift 5
    local stream="$work/$name.$extension"
    local expected_bytes=$((width * height * 3 / 2 * frames * bytes_per_sample))
    local upload_format=nv12
    if [[ "$format" == yuv420p10le ]]; then upload_format=p010le; fi

    ffmpeg -v error -nostdin -xerror -filter_threads 1 \
        -f lavfi -i "testsrc2=size=${width}x${height}:rate=24" \
        -frames:v "$frames" -pix_fmt "$format" "$@" "$stream"
    "$work/$decoder" "$stream" "$work/$name.bc250.yuv"
    # Ubuntu 22.04's FFmpeg 4.x uses -vsync for passthrough.
    ffmpeg -v error -nostdin -xerror -err_detect explode -i "$stream" \
        -vsync 0 -pix_fmt "$format" -f rawvideo "$work/$name.ffmpeg.yuv"
    if [[ $(wc -c < "$work/$name.ffmpeg.yuv") -ne "$expected_bytes" ]]; then
        printf '%s: reference size does not match %s complete frames\n' "$name" "$frames" >&2
        return 1
    fi
    cmp "$work/$name.bc250.yuv" "$work/$name.ffmpeg.yuv"

    # Only the display frontend is shimmed. FFmpeg uses its regular VA-API
    # parser, the built driver decodes each picture, and Vulkan backs the
    # driver surfaces. The two format filters normalize into active planar
    # samples (including the P010 to planar 10-bit bit shift).
    if ! LD_PRELOAD="$display" LIBVA_DRIVER_NAME=bc250 LIBVA_DRIVERS_PATH="$build" \
        BC250_SHADER_DIR="$build" BC250_NO_EXPORT=1 \
        ffmpeg -v error -nostdin -xerror -err_detect explode -filter_threads 1 \
        -hwaccel vaapi -hwaccel_device /dev/null -hwaccel_output_format vaapi \
        -i "$stream" -vf "hwdownload,format=$upload_format,format=$format" \
        -vsync 0 -f rawvideo "$work/$name.vaapi.yuv"; then
        printf '%s: VA-API decode failed\n' "$name" >&2
        return 1
    fi
    cmp "$work/$name.vaapi.yuv" "$work/$name.ffmpeg.yuv"
    printf '%s: %s ordered frames byte-identical via standalone and VA-API\n' "$name" "$frames"
    sha256sum < "$work/$name.vaapi.yuv"
}

# The standalone AVC harness emits decode order, so use I/P pictures here.
avc_params=threads=1:keyint=12:scenecut=0:bframes=0
hevc_params=pools=none:frame-threads=1:keyint=12:scenecut=0:bframes=2:log-level=error
check_pixels h264-baseline h264dec h264 yuv420p 1 -c:v libx264 -profile:v baseline -x264-params "$avc_params"
check_pixels h264-high h264dec h264 yuv420p 1 -c:v libx264 -profile:v high -x264-params "$avc_params"
check_pixels hevc-main hevcps hevc yuv420p 1 -c:v libx265 -profile:v main -x265-params "$hevc_params"
check_pixels hevc-main10 hevcps hevc yuv420p10le 2 -c:v libx265 -profile:v main10 -x265-params "$hevc_params"
