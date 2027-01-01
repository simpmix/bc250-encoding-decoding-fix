# Shared Bash helper for preserving input frame counts and order.
ffmpeg_set_passthrough() {
    local -a probe=(-v error -nostdin -f lavfi -i color=s=16x16 -frames:v 1)
    if ffmpeg "${probe[@]}" -fps_mode passthrough -f null - >/dev/null 2>&1; then
        ffmpeg_passthrough=(-fps_mode passthrough)
    elif ffmpeg "${probe[@]}" -vsync 0 -f null - >/dev/null 2>&1; then
        ffmpeg_passthrough=(-vsync 0)
    else
        printf 'FFmpeg needs a working passthrough frame mode (-fps_mode or -vsync).\n' >&2
        return 1
    fi
}
