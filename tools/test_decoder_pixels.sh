#!/usr/bin/env bash
# Compare standalone and VA-API decoder paths against FFmpeg using generated streams.
set -euo pipefail

tools=$(cd -- "$(dirname -- "$0")" && pwd)
if [[ ${1:-} == --help || $# -gt 2 ]]; then
    printf 'Usage: %s [BUILD_DIR [/dev/dri/renderDNNN]]\n' "${0##*/}"
    if [[ ${1:-} == --help ]]; then exit 0; fi
    exit 2
fi
build=$(cd -- "${1:-"$tools/../approach1-compute-encoder/build"}" && pwd)
if [[ ! -f "$build/bc250_drv_video.so" ]]; then
    printf 'Build the driver in %s first.\n' "$build" >&2
    exit 1
fi
vaapi_env=(env -u LD_PRELOAD LIBVA_DRIVER_NAME=bc250 LIBVA_DRIVERS_PATH="$build" BC250_SHADER_DIR="$build")
if [[ $# == 2 ]]; then
    device=$(realpath -e -- "$2")
    if [[ ! $device =~ ^/dev/dri/renderD[0-9]+$ || ! -c $device || ! -r $device || ! -w $device ]]; then
        printf 'A readable and writable DRM render node is required.\n' >&2
        exit 1
    fi
    printf 'VA-API display: DRM render node %s\n' "$device"
else
    device=/dev/null
    display="$build/tests/libva_headless_display.so"
    if [[ ! -f $display ]]; then
        printf 'Build the headless display test in %s first.\n' "$build" >&2
        exit 1
    fi
    vaapi_env+=(LD_PRELOAD="$display" BC250_NO_EXPORT=1)
    printf 'VA-API display: headless test frontend\n'
fi

source "$tools/ffmpeg_compat.sh"
ffmpeg_set_passthrough
printf 'FFmpeg frame timing: %s\n' "${ffmpeg_passthrough[*]}"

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
    ffmpeg -v error -nostdin -xerror -err_detect explode -i "$stream" \
        "${ffmpeg_passthrough[@]}" -pix_fmt "$format" -f rawvideo "$work/$name.ffmpeg.yuv"
    if [[ $(wc -c < "$work/$name.ffmpeg.yuv") -ne "$expected_bytes" ]]; then
        printf '%s: reference size does not match %s complete frames\n' "$name" "$frames" >&2
        return 1
    fi
    cmp "$work/$name.bc250.yuv" "$work/$name.ffmpeg.yuv"

    # The format filters normalize the download into active planar samples,
    # including the P010 to planar 10-bit bit shift.
    if ! "${vaapi_env[@]}" \
        ffmpeg -v error -nostdin -xerror -err_detect explode -filter_threads 1 \
        -hwaccel vaapi -hwaccel_device "$device" -hwaccel_output_format vaapi \
        -i "$stream" -vf "hwdownload,format=$upload_format,format=$format" \
        "${ffmpeg_passthrough[@]}" -f rawvideo "$work/$name.vaapi.yuv"; then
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
