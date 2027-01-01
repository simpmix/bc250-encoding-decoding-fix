#!/usr/bin/env bash
# Compare a libvpx-enabled driver against FFmpeg's independent VP8/VP9 decoders.
set -euo pipefail
tools=$(cd "$(dirname "$0")" && pwd)
build=$(cd "${1:?Usage: test_vaapi_vpx.sh BUILD [DRM_NODE]}" && pwd)
device=${2:-/dev/null}
[[ -f "$build/bc250_drv_video.so" ]]
va=(env -u LD_PRELOAD LIBVA_DRIVER_NAME=bc250 LIBVA_DRIVERS_PATH="$build"
    BC250_SHADER_DIR="$build" BC250_EXPERIMENTAL_PROFILES=1)
if [[ $device == /dev/null ]]; then
    [[ -f "$build/tests/libva_headless_display.so" ]]
    va+=(LD_PRELOAD="$build/tests/libva_headless_display.so" BC250_NO_EXPORT=1)
fi
source "$tools/ffmpeg_compat.sh"
ffmpeg_set_passthrough
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
for codec in vp8 vp9; do
    encoder=libvpx
    if [[ $codec == vp9 ]]; then encoder=libvpx-vp9; fi
    for size in 192x128 320x180 854x480; do
        width=${size%x*}
        height=${size#*x}
        for lag in 0 16; do
            ffmpeg -nostdin -v error -xerror -y -f lavfi -i "testsrc2=size=$size:rate=30" \
                -frames:v 32 -c:v "$encoder" -threads 2 -cpu-used 6 -g 16 \
                -lag-in-frames "$lag" -auto-alt-ref "$((lag > 0))" test.ivf
            ffmpeg -nostdin -v error -xerror -y -c:v "$codec" -i test.ivf "${ffmpeg_passthrough[@]}" \
                -pix_fmt nv12 -f rawvideo reference.yuv
            [[ $(wc -c < reference.yuv) -eq $((width * height * 3 / 2 * 32)) ]]
            # hwdownload makes a silent fallback to the software decoder fail.
            "${va[@]}" ffmpeg -nostdin -v error -xerror -y -hwaccel vaapi \
                -hwaccel_device "$device" -hwaccel_output_format vaapi -c:v "$codec" -i test.ivf \
                -vf hwdownload,format=nv12 "${ffmpeg_passthrough[@]}" -f rawvideo actual.yuv
            cmp reference.yuv actual.yuv
            echo "$codec $size lag=$lag: 32 frames identical"
        done
    done
done
