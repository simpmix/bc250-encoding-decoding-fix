#!/usr/bin/env bash
# Qualify a local candidate build on an existing BC-250 render node.
set -euo pipefail

usage() {
    printf 'Usage: %s BUILD_DIR /dev/dri/renderDNNN NEW_RESULTS_DIR\n' "${0##*/}"
    printf 'Use BC250_QUALIFY_MODE=concurrent for simultaneous H.264 and HEVC only.\n'
    printf 'Optional environment: BC250_QUALIFY_FPS (60), BC250_QUALIFY_SECONDS (12), BC250_QUALIFY_DUTY (65).\n'
}
die() { printf '%s\n' "$*" >&2; exit 1; }

if [[ ${1:-} == --help ]]; then usage; exit 0; fi
if [[ $# != 3 ]]; then usage >&2; exit 2; fi

build=$(realpath -e -- "$1")
device=$(realpath -e -- "$2")
out=$(realpath -m -- "$3")
mode=${BC250_QUALIFY_MODE:-standard}
[[ $mode == standard || $mode == concurrent ]] || die 'Mode must be standard or concurrent.'
fps=${BC250_QUALIFY_FPS:-60}
seconds=${BC250_QUALIFY_SECONDS:-12}
duty=${BC250_QUALIFY_DUTY:-65}
[[ $fps =~ ^(30|60|120)$ ]] || die 'FPS must be 30, 60, or 120.'
[[ $seconds =~ ^([5-9]|[1-5][0-9]|60)$ ]] || die 'Duration must be 5–60 seconds.'
[[ $duty =~ ^([1-9]|[1-8][0-9]|90)$ ]] || die 'Duty must be 1–90 percent.'
frames=$((fps * seconds))
node=${device##*/}
[[ $device =~ ^/dev/dri/renderD[0-9]+$ && -c $device && -r $device && -w $device ]] ||
    die 'A readable and writable DRM render node is required.'
sys_device="/sys/class/drm/$node/device"
[[ $(<"$sys_device/vendor") == 0x1002 && $(<"$sys_device/device") == 0x13fe ]] ||
    die "$device is not an AMD BC-250 (1002:13fe)."
pci=$(basename -- "$(realpath -e -- "$sys_device")")

# Both the candidate and the load generator select a BC-250 by PCI device ID.
# Reject ambiguity before claiming the workloads ran on the same GPU.
cards=0
for path in /sys/bus/pci/devices/*; do
    if [[ -r "$path/vendor" && -r "$path/device" &&
          $(<"$path/vendor") == 0x1002 && $(<"$path/device") == 0x13fe ]]; then
        cards=$((cards + 1))
    fi
done
[[ $cards -eq 1 ]] || die 'The qualification requires exactly one BC-250 visible in sysfs.'

for tool in ffmpeg ffprobe python3 timeout; do
    command -v "$tool" >/dev/null || die "$tool is required."
done
source "$(dirname -- "${BASH_SOURCE[0]}")/ffmpeg_compat.sh"
ffmpeg_set_passthrough

required=(bc250_drv_video.so bc250_stats)
if [[ $mode == standard ]]; then
    required+=(gpu_contention gpu_contention.comp.spv tests/test_va_api tests/test_dmabuf_sync)
fi
for item in "${required[@]}"; do
    [[ -f "$build/$item" ]] || die "Missing $item in $build. Build with BUILD_TESTS and BUILD_GPU_CONTENTION enabled."
done

umask 077
mkdir -- "$out" || die 'Use a new results directory.'
encode_pid=''
load_pid=''
parallel_pid=''
cleanup() {
    local pid
    for pid in "$encode_pid" "$load_pid" "$parallel_pid"; do
        if [[ -n $pid ]]; then
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        fi
    done
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

export LIBVA_DRIVER_NAME=bc250 LIBVA_DRIVERS_PATH="$build" BC250_SHADER_DIR="$build"
export BC250_NO_EXPORT=0
unset BC250_ENABLE_DMABUF_IMPORT BC250_DUMP_BITSTREAM BC250_DUMP_INPUT_FRAMES
{
    printf 'mode=%s\n' "$mode"
    printf 'render_node=%s\npci_slot=%s\nkernel=%s\nwidth=1280\nheight=720\nfps=%s\nframes=%s\nduty_target_pct=%s\n' \
        "$device" "$pci" "$(uname -r)" "$fps" "$frames" "$duty"
    printf 'ffmpeg_frame_timing=%s\n' "${ffmpeg_passthrough[*]}"
    sha256sum -- "$build/bc250_drv_video.so"
    ffmpeg -version
} > "$out/environment.txt"

failed=0
check_dmabuf() {
    local test=$1 log=$2
    shift 2
    if ! BC250_STATS_PATH="$out/dmabuf.stats" timeout --kill-after=5s 90s \
        "$build/tests/$test" > "$log" 2>&1; then
        printf 'DMA-BUF check did not pass. See %s\n' "$log" >&2
        return 1
    fi
    if ! grep -Fq 'Found AMD BC-250 APU (0x13FE)' "$log"; then
        printf 'DMA-BUF check did not select the BC-250 Vulkan device. See %s\n' "$log" >&2
        return 1
    fi
    local marker
    for marker in "$@"; do
        if ! grep -Fq -- "$marker" "$log"; then
            printf 'DMA-BUF check did not report %s. See %s\n' "$marker" "$log" >&2
            return 1
        fi
    done
}
run_encode() {
    local name=$1 codec=$2 format=$3 profile=$4 pixel_format=$5 extension=$6 load=$7
    local base="$out/$name-$load" active_pid
    local -a quality=(-rc_mode CBR -b:v 8M -maxrate 8M -bufsize 8M -bf 0)

    if [[ $load == contended ]]; then
        timeout --foreground --kill-after=5s "$((seconds * 8 + 65))s" \
            "$build/gpu_contention" --duty="$duty" --duration="$((seconds * 8 + 60))" \
            --report=1 --shader="$build/gpu_contention.comp.spv" > "$base.load.log" 2>&1 &
        load_pid=$!
        local try
        for ((try=0; try<100; try++)); do
            if ! kill -0 "$load_pid" 2>/dev/null; then break; fi
            if grep -Fq 'cycles=' "$base.load.log"; then break; fi
            sleep 0.2
        done
        if ! kill -0 "$load_pid" 2>/dev/null || ! grep -Fq 'cycles=' "$base.load.log" ||
           ! grep -Eq 'gpu_contention: using .* \(1002:13fe\)$' "$base.load.log"; then
            printf 'Vulkan contention did not start. See %s.load.log\n' "$base" >&2
            cleanup
            load_pid=''
            return 1
        fi
    fi

    if [[ $load == concurrent ]]; then
        cut -d' ' -f1 /proc/uptime > "$base.interval" || return 1
    fi
    BC250_STATS_PATH="$base.stats" BC250_H264_BACKEND=compute BC250_HEVC_BACKEND=compute \
        timeout --foreground --kill-after=5s "$((seconds * 8 + 30))s" \
        bash -c 'printf "%s\n" "$$" > "$1"; shift; exec "$@"' _ "$base.pid" \
        ffmpeg -nostdin -v verbose -xerror -vaapi_device "$device" -re \
        -f lavfi -i "testsrc2=size=1280x720:rate=$fps,trim=end_frame=$frames" \
        -vf "format=$format,hwupload" "${ffmpeg_passthrough[@]}" -c:v "${codec}_vaapi" -profile:v "$profile" \
        "${quality[@]}" -f "$extension" "$base.$extension" > "$base.encode.log" 2>&1 &
    encode_pid=$!
    local encode_status=0
    wait "$encode_pid" || encode_status=$?
    if [[ $load == concurrent ]]; then
        cut -d' ' -f1 /proc/uptime >> "$base.interval" || return 1
    fi
    encode_pid=''
    if [[ -n $load_pid ]]; then
        if ! kill -0 "$load_pid" 2>/dev/null; then
            printf 'Vulkan contention ended before encode completed. See %s.load.log\n' "$base" >&2
            encode_status=1
        fi
        cleanup
        load_pid=''
    fi
    if [[ $encode_status -ne 0 ]] || ! grep -Fq 'Found AMD BC-250 APU (0x13FE)' "$base.encode.log"; then
        printf 'Encode failed. See %s.encode.log\n' "$base" >&2
        return 1
    fi

    read -r active_pid < "$base.pid" || return 1
    BC250_STATS_PATH="$base.stats" "$build/bc250_stats" --json > "$base.telemetry.json" || return 1
    ffprobe -v error -select_streams v:0 -show_entries stream=profile,pix_fmt -of json \
        "$base.$extension" > "$base.probe.json" || return 1
    ffmpeg -nostdin -v error -xerror -err_detect explode -c:v "$codec" -i "$base.$extension" \
        "${ffmpeg_passthrough[@]}" -f framecrc "$base.framecrc" 2> "$base.decode.log" || return 1
    [[ ! -s "$base.decode.log" ]] || return 1

    python3 - "$base" "$active_pid" "$frames" "$fps" "$pixel_format" "$profile" <<'PY'
import json
import sys
from pathlib import Path

base, pid, frames, fps, pixel_format, profile = sys.argv[1:]
pid, frames, fps = map(int, (pid, frames, fps))
telemetry = json.loads(Path(base + ".telemetry.json").read_text())
stream, = json.loads(Path(base + ".probe.json").read_text())["streams"]
backend = telemetry["backend_name"]
if (telemetry["pid"] != pid or not backend or backend == "unknown"
        or telemetry["total_frames"] <= 0):
    raise SystemExit(f"{base}: telemetry did not identify the active encoder")
if stream["pix_fmt"] != pixel_format:
    raise SystemExit(f"{base}: unexpected decoded pixel format: {stream['pix_fmt']}")
if stream["profile"] != {"high": "High", "main10": "Main 10"}[profile]:
    raise SystemExit(f"{base}: unexpected encoded profile: {stream['profile']}")
decoded = sum(line[:1].isdigit() for line in Path(base + ".framecrc").read_text().splitlines())
if decoded > frames:
    raise SystemExit(f"{base}: {decoded} decoded frames from only {frames} input pictures")
deadline = 1000 / fps
summary = {
    "backend": backend,
    "profile": stream["profile"],
    "pixel_format": pixel_format,
    "input_frames": frames,
    "decoded_frames": decoded,
    "encoded_file_frame_shortfall_pct": 100 * (frames - decoded) / frames,
    "target_frame_period_ms": deadline,
    "driver_deadline_ms": telemetry["frame_deadline_ms"] or None,
}
for p in ("p95", "p99"):
    value = telemetry[f"{p}_latency_ms"]
    if value <= 0:
        raise SystemExit(f"{base}: the active backend did not report {p} latency")
    summary[f"rolling_{p}_encode_ms"] = value
    summary[f"rolling_{p}_within_target_period"] = value <= deadline
output = json.dumps(summary, indent=2)
Path(base + ".summary.json").write_text(output + "\n")
print(f"{base}\n{output}")
if decoded != frames:
    raise SystemExit(1)
PY
}

if [[ $mode == concurrent ]]; then
    (
        trap cleanup EXIT
        trap 'exit 130' INT
        trap 'exit 143' TERM
        run_encode h264-nv12 h264 nv12 high yuv420p h264 concurrent
    ) &
    parallel_pid=$!
    run_encode hevc-p010 hevc p010le main10 yuv420p10le hevc concurrent || failed=1
    wait "$parallel_pid" || failed=1
    parallel_pid=''
    if [[ $failed == 0 ]]; then
        python3 - "$out" "$seconds" <<'PYTHON'
from pathlib import Path
import sys

out = Path(sys.argv[1])
starts, ends = [], []
for name in ("h264-nv12", "hevc-p010"):
    start, end = map(float, (out / f"{name}-concurrent.interval").read_text().split())
    starts.append(start)
    ends.append(end)
overlap = min(ends) - max(starts)
print(f"Concurrent FFmpeg process overlap: {overlap:.2f} s")
if overlap < int(sys.argv[2]) / 2:
    raise SystemExit("The two encoders did not overlap for half the requested duration")
PYTHON
    fi
    printf 'BC-250 concurrent logs: %s\n' "$out"
    exit "$failed"
fi

check_dmabuf test_va_api "$out/dmabuf-layout.log" \
    '[PASS] DMA-BUF export/re-import zero-copy pixel round-trip verified' \
    '[PASS] DMA-BUF explicit foreign UV-offset layout and GPU read verified' \
    '[PASS] DMA-BUF explicit foreign UV-offset P010 layout and GPU read verified' || failed=1
check_dmabuf test_dmabuf_sync "$out/dmabuf-fence.log" \
    '[PASS] NV12 pending synthetic DMA-BUF fence' \
    '[PASS] P010 pending synthetic DMA-BUF fence' || failed=1

for load in idle contended; do
    run_encode h264-nv12 h264 nv12 high yuv420p h264 "$load" || failed=1
    run_encode hevc-p010 hevc p010le main10 yuv420p10le hevc "$load" || failed=1
done
printf 'BC-250 qualification logs: %s\n' "$out"
exit "$failed"
