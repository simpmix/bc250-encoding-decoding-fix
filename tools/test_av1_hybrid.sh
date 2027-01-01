#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-only
# Exercise CPU AV1 in both directions with VA HEVC and real pixel transfers.
set -euo pipefail
build=$(cd "${1:?Usage: test_av1_hybrid.sh BUILD [DRM_NODE]}" && pwd)
device=${2:-/dev/dri/renderD128}
[[ -f "$build/bc250_drv_video.so" && -c "$device" ]]
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
va=(env -u LD_PRELOAD LIBVA_DRIVER_NAME=bc250 LIBVA_DRIVERS_PATH="$build"
    BC250_SHADER_DIR="$build" BC250_STATS_PATH="$work/stats")
ff=(ffmpeg -nostdin -v error -xerror)
av1=(-c:v libsvtav1 -preset 9 -crf 35 -svtav1-params pred-struct=1 -g 12)
frames=24
check() {
    local stream=$1 decoder=$2 format=$3
    local actual
    actual=$(ffprobe -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 "$stream")
    [[ $actual == "$format" ]] || { echo "Expected $format, got $actual" >&2; exit 1; }
    "${ff[@]}" -err_detect explode -c:v "$decoder" -i "$stream" -progress pipe:1 -f null - >progress
    grep -qx "frame=$frames" progress && grep -qx progress=end progress || {
        cat progress >&2
        exit 1
    }
}

for depth in 8 10; do
    planar=yuv420p
    surface=nv12
    profile=main
    if [[ $depth == 10 ]]; then
        planar=yuv420p10le
        surface=p010le
        profile=main10
    fi
    "${ff[@]}" -f lavfi -i "testsrc2=size=320x180:rate=24,format=$planar" \
        -frames:v "$frames" "${av1[@]}" "in$depth.ivf"
    "${va[@]}" "${ff[@]}" -vaapi_device "$device" -c:v libdav1d -i "in$depth.ivf" \
        -vf "format=$surface,hwupload" -c:v hevc_vaapi -profile:v "$profile" \
        -g 12 -b:v 1M "bridge$depth.mkv"
    check "bridge$depth.mkv" hevc "$planar"
    "${va[@]}" "${ff[@]}" -hwaccel vaapi -hwaccel_device "$device" -hwaccel_output_format vaapi \
        -c:v hevc -i "bridge$depth.mkv" -vf "hwdownload,format=$surface,format=$planar" \
        "${av1[@]}" "out$depth.ivf"
    check "out$depth.ivf" libdav1d "$planar"
    echo "AV1 $depth-bit -> VA HEVC -> AV1: $frames frames, $planar"
done
