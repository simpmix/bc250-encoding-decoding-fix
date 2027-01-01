#!/usr/bin/env bash
# Compare VA baseline JPEG with FFmpeg MJPEG, preserving full-range samples.
set -euo pipefail
tools=$(cd "$(dirname "$0")" && pwd)
build=$(cd "${1:?Usage: test_vaapi_jpeg.sh BUILD [DRM_NODE]}" && pwd)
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
for size in 192x128 320x180 854x480; do
    ffmpeg -nostdin -v error -xerror -y -f lavfi -i "testsrc2=size=$size:rate=24" \
        -frames:v 12 -pix_fmt yuvj420p -c:v mjpeg -threads 1 -q:v 3 -f mjpeg test.mjpg
    ffmpeg -nostdin -v error -xerror -y -c:v mjpeg -i test.mjpg "${ffmpeg_passthrough[@]}" \
        -pix_fmt yuvj420p -f rawvideo reference.yuv
    "${va[@]}" ffmpeg -nostdin -v error -xerror -y -hwaccel vaapi \
        -hwaccel_device "$device" -hwaccel_output_format vaapi -c:v mjpeg -i test.mjpg \
        -vf hwdownload,format=nv12 "${ffmpeg_passthrough[@]}" -f rawvideo actual.yuv
    # Interleave chroma without a range conversion. Allow IDCT rounding.
    python3 - "$size" <<'PY'
from pathlib import Path
import sys

width, height = map(int, sys.argv[1].split("x"))
n = width * height
stride = n * 3 // 2
actual = Path("actual.yuv").read_bytes()
reference = bytearray(Path("reference.yuv").read_bytes())
if len(reference) != stride * 12 or len(actual) != len(reference):
    sys.exit("expected 12 complete frames")
for i in range(n, len(reference), stride):
    uv = reference[i:i+n//2]
    reference[i:i+n//2:2] = uv[:n//4]
    reference[i+1:i+n//2:2] = uv[n//4:]
peak = max(abs(a-b) for a, b in zip(actual, reference))
print(f"MJPEG {sys.argv[1]} 12 frames, maximum sample error {peak}")
if peak > 2:
    sys.exit("excessive deviation from software JPEG decode")
PY
done
