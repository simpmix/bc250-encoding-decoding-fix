#!/bin/bash
# run.sh <name> <lavfi source> <frames> <width> <visible_height> [VAR=value ...]
# Encodes a deterministic lavfi clip with the compute encoder (harness), decodes
# it with ffmpeg and checks recon == decoder bit for bit (compare.py).
# Environment: BUILD_DIR (default ../../approach1-compute-encoder/build),
#   BR (bitrate, 20000000), SL (slices, 4), GOP (32767), WORK (/tmp/bc250-drift).
# Examples:
#   ./run.sh t720  "testsrc2=s=1280x720:r=60" 30 1280 720
#   ./run.sh t1080 "testsrc2=s=1920x1080:r=60" 30 1920 1080 PAD=noise PROF=7
#   BC250_FAST_MODE=0 is the deblocking path; BC250_FORCE_TIER=0 and a large
#   BC250_GPU_TIMEOUT_MS keep the governor from emitting P_Skip failover frames
#   on a slow device (lavapipe); BC250_NO_EXPORT=1 BC250_H264_BACKEND=compute
#   are needed on lavapipe (no DMA-BUF export, not a BC-250).
set -e
H=$(cd "$(dirname "$0")" && pwd)
B=${BUILD_DIR:-$H/../../approach1-compute-encoder/build}
NAME=$1; SRC=$2; N=$3; W=$4; VIS=$5; shift 5
CH=$(( (VIS + 15) / 16 * 16 ))
D=${WORK:-/tmp/bc250-drift}/$NAME; rm -rf "$D"; mkdir -p "$D/dump"
for e in "$@"; do export "$e"; done
export BC250_SHADER_DIR=$B BC250_DUMP_RECON_FRAMES=1 BC250_DUMP_DIR=$D/dump
[ -x "$H/harness" ] || gcc -O2 -I"$B/../src" "$H/harness.c" -o "$H/harness" -L"$B" -l:bc250_drv_video.so -Wl,-rpath,"$B" -lvulkan -lm
ffmpeg -hide_banner -loglevel error -f lavfi -i "$SRC" -frames:v "$N" -pix_fmt nv12 -f rawvideo "$D/src.nv12"
"$H/harness" "$D/src.nv12" "$W" "$CH" "$N" "$D/out.h264" "${BR:-20000000}" "${SL:-4}" "${GOP:-32767}" "$VIS" > "$D/enc.log" 2>&1 || { tail -5 "$D/enc.log"; exit 1; }
ffmpeg -hide_banner -loglevel error -y -i "$D/out.h264" -f rawvideo -pix_fmt nv12 "$D/dec.nv12"
python3 "$H/compare.py" "$D" "$W" "$CH" "$VIS"
