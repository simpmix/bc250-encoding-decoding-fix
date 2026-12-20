#!/usr/bin/env bash
# Hardware regression for DEVLOG §18.2–3. Run against a local Release build.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-"$root/approach1-compute-encoder/build"}
device=${2:-/dev/dri/renderD128}
[[ -f "$build/bc250_drv_video.so" ]] || { echo "Missing driver in $build" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
export LIBVA_DRIVERS_PATH="$build" LIBVA_DRIVER_NAME=bc250 BC250_SHADER_DIR="$build"
export BC250_DEBUG_RC=1 BC250_H264_BACKEND=gpu BC250_FORCE_QP=12
# Avoid the live deadline fallback on slow hosts. A single slice stresses
# both the RBSP allocation and the final copy into FFmpeg's coded buffer.
export BC250_GPU_TIMEOUT_MS=0 BC250_SLICES_PER_FRAME=1
frames=4
ffmpeg -nostdin -v error -xerror -vaapi_device "$device" \
    -f lavfi -i 'color=gray:size=2560x1440:rate=30,noise=alls=100:allf=t+u:all_seed=42' \
    -vf format=nv12,hwupload -frames:v "$frames" -c:v h264_vaapi -profile:v high \
    -bf 0 -g 120 -slices 1 -b:v 31M -f h264 "$tmp/noise.h264"

# A successful encoder exit or non-empty stream can hide missing slices.
# Require all pictures, no concealment and no decoder error diagnostics.
if ! ffmpeg -nostdin -v error -xerror -err_detect explode -c:v h264 \
    -i "$tmp/noise.h264" -fps_mode passthrough -f framecrc "$tmp/frames" 2>"$tmp/errors" ||
    [[ -s "$tmp/errors" ]]; then
    cat "$tmp/errors" >&2
    exit 1
fi
decoded=$(awk '/^[0-9]+,/ {n++} END {print n+0}' "$tmp/frames")
echo "QP 12 noise: $(wc -c < "$tmp/noise.h264") bytes, $decoded/$frames frames decoded"
[[ "$decoded" -eq "$frames" ]]
