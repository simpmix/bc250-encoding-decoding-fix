#!/usr/bin/env bash
# No GPU or codecs required. Failed commands deliberately leave equal files.
set -euo pipefail
tools=$(cd "$(dirname "$0")/../../tools" && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
cat > ffmpeg <<'STUB'
#!/usr/bin/env bash
case "${!#}" in
    */s.264|test_input.y4m) stage=generate ;;
    */sw.yuv|test_out_x264.mp4) stage=software ;;
    */hw.yuv|test_out_vaapi.mp4) stage=hardware ;;
    *) exit 99 ;;
esac
echo partial > "${!#}"
if [[ "$stage" == "$FAIL" ]]; then
    echo "error from $stage" >&2
    exit 42
fi
exit 0
STUB
chmod +x ffmpeg
export PATH="$work:$PATH"
for script in test_vaapi_decode.sh benchmark.sh; do
    for stage in generate software hardware; do
        if FAIL=$stage bash "$tools/$script" >log 2>&1; then
            echo "$script ignored a $stage failure" >&2
            exit 1
        fi
        grep -q "error from $stage" log
        ! grep -q 'Benchmark complete' log || exit 1
    done
    FAIL=none bash "$tools/$script" >log 2>&1
    grep -Eq 'passed 23, failed 0|Benchmark complete' log
done
