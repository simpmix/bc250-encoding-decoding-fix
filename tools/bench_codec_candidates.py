#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Measure FFmpeg CPU baselines with synthetic input. Emit one JSON record per case."""

import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import time

# Encoder, decoder, encode options, container. No VA display is involved.
CODECS = {
    "av1": ("libsvtav1", "libdav1d", "-preset 9 -crf 35 -svtav1-params pred-struct=1", "ivf"),
    "vp9": ("libvpx-vp9", "vp9", "-deadline realtime -cpu-used 6 -lag-in-frames 0 -b:v 4M", "ivf"),
    "vp8": ("libvpx", "vp8", "-deadline realtime -cpu-used 6 -lag-in-frames 0 -b:v 4M", "ivf"),
    "mjpeg": ("mjpeg", "mjpeg", "-q:v 4", "mjpeg"),
    "mpeg2": ("mpeg2video", "mpeg2video", "-b:v 8M -bf 0", "mpeg2video"),
}


def cpu_time():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def measure(args, expected):
    cmd = ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-progress", "pipe:1",
           "-nostats", "-y", *args]
    cpu, start = cpu_time(), time.monotonic()
    result = subprocess.run(cmd, capture_output=True, text=True)
    elapsed = time.monotonic() - start
    fields = dict(line.split("=", 1) for line in result.stdout.splitlines() if "=" in line)
    if (result.returncode or fields.get("progress") != "end" or
            int(fields.get("frame", 0)) != expected or
            any(int(fields.get(k, 0)) for k in ("drop_frames", "dup_frames"))):
        raise SystemExit(f"{cmd!r} failed or changed frame count\n{fields}\n{result.stderr}")
    return {"fps": round(expected / elapsed, 2), "wall_s": round(elapsed, 3),
            "cpu_s": round(cpu_time() - cpu, 3)}


def run(work, codec, size, rate, depth, frames):
    enc, dec, opts, fmt = CODECS[codec]
    path = str(work / ("stream." + fmt))
    pixel = "yuvj420p" if codec == "mjpeg" else ("yuv420p10le" if depth == 10 else "yuv420p")
    source = f"testsrc2=size={size}:rate={rate},format={pixel}"
    encode = measure(["-f", "lavfi", "-i", source, "-frames:v", str(frames), "-c:v", enc,
                      *opts.split(), "-g", str(rate), "-f", fmt, path], frames)
    stream = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=width,height,pix_fmt,profile", "-of", "json", path], text=True))["streams"][0]
    if (f"{stream['width']}x{stream['height']}" != size or
            stream["pix_fmt"] not in ([pixel, "yuv420p"] if codec == "mjpeg" else [pixel])):
        raise SystemExit(f"unexpected coded format: {stream}")
    decode = measure(["-err_detect", "explode", "-c:v", dec, "-i", path,
                      "-f", "null", "-"], frames)
    print(json.dumps({"encoder": enc, "decoder": dec, "options": opts, "stream": stream,
                      "target_fps": rate, "frames": frames, "bytes": os.path.getsize(path),
                      "encode": encode, "decode": decode}), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--frames", type=int, default=120)
    parser.add_argument("--codec", choices=CODECS, action="append", help="repeat to select codecs")
    parser.add_argument("--uhd", action="store_true", help="also measure AV1 2160p30 at both depths")
    args = parser.parse_args()
    if args.frames < 1:
        parser.error("frames must be positive")
    with tempfile.TemporaryDirectory() as directory:
        for codec in args.codec or CODECS:
            cases = [("1280x720", 60, 8), ("1920x1080", 30, 8)]
            if codec == "av1":
                cases += [("1920x1080", 60, depth) for depth in (8, 10)]
                if args.uhd:
                    cases += [("3840x2160", 30, depth) for depth in (8, 10)]
            for size, rate, depth in cases:
                run(Path(directory), codec, size, rate, depth, args.frames)


if __name__ == "__main__":
    main()
