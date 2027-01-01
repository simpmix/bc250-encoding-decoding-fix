#!/bin/bash
# bc250-encoding-decoding-fix v0.4.0 - https://github.com/simpmix/bc250-encoding-decoding-fix
# SPDX-License-Identifier: GPL-3.0-only
# Benchmark encoder performance

set -eu

# Keep timing on stderr and show FFmpeg errors without its progress output.
run_stage() {
    local stage="$1" output="$2"; shift 2
    echo "$stage..."
    if ! ffmpeg -v error -xerror -y "$@" "$output" || [ ! -s "$output" ]; then
        echo "$stage failed or produced no output" >&2
        return 1
    fi
}

run_stage "Generating test video pattern" test_input.y4m \
    -f lavfi -i testsrc=duration=10:size=1920x1080:rate=60 -pix_fmt yuv420p
time run_stage "Benchmarking Software x264" test_out_x264.mp4 \
    -i test_input.y4m -c:v libx264 -preset fast
# Y4M is a software input. Upload it explicitly for the VA-API encoder.
time run_stage "Benchmarking VA-API" test_out_vaapi.mp4 \
    -vaapi_device "${VAAPI_DEVICE:-/dev/dri/renderD128}" -i test_input.y4m \
    -vf 'format=nv12,hwupload' -c:v h264_vaapi

echo "Benchmark complete."
