#!/usr/bin/env bash
# Run in the i386 CI job, where both libc development ABIs are installed.
set -euo pipefail
cd "$(dirname "$0")/../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
src=approach1-compute-encoder/src
cat > "$tmp/probe.c" <<'C'
#include <assert.h>
#include "telemetry.h"
int main(int argc, char **argv) {
    bc250_telemetry_data_t t = {
        .total_frames = 42, .width = 1280, .height = 720, .backend_name = "compute", .codec_name = "H.264",
        .p95_latency_ms = 3.25, .intra_refresh_active = 1
    };
    if (argc == 1) {
        assert(bc250_telemetry_init() == 0);
        bc250_telemetry_update(&t);
        bc250_telemetry_close();
    } else {
        assert(bc250_telemetry_read(&t) == 0);
        assert(t.total_frames == 42 && t.width == 1280 && t.height == 720);
        assert(!strcmp(t.backend_name, "compute"));
        assert(t.p95_latency_ms == 3.25 && t.intra_refresh_active == 1);
    }
}
C
for bits in 32 64; do
    gcc -m"$bits" -I"$src" "$tmp/probe.c" "$src/telemetry.c" -lm -o "$tmp/probe$bits"
    gcc -m"$bits" tools/bc250_stats.c -lm -o "$tmp/stats$bits"
    BC250_STATS_PATH="$tmp/v3-$bits" "$tmp/probe$bits"
done

python3 - "$tmp" <<'PY'
import json, os, struct, subprocess, sys
from pathlib import Path

tmp = Path(sys.argv[1])
full = (tmp / 'v3-64').read_bytes()
assert len(full) == 584
assert len((tmp / 'v3-32').read_bytes()) == 584
# Original i386 v3 omitted the three four-byte padding fields.
legacy = bytearray(full[:308] + full[312:540] + full[544:580])
struct.pack_into('<I', legacy, 264, len(legacy))
(tmp / 'legacy').write_bytes(legacy)
(tmp / 'truncated').write_bytes(full[:572])
for bits in ('32', '64'):
    cli = tmp / ('stats' + bits)
    for name in ('v3-32', 'v3-64', 'legacy'):
        os.environ['BC250_STATS_PATH'] = str(tmp / name)
        subprocess.run([tmp / ('probe' + bits), 'read'], check=True)
        data = json.loads(subprocess.check_output([cli, '--json']))
        assert (data['total_frames'], data['width'], data['height']) == (42, 1280, 720)
        assert data['backend_name'] == 'compute' and data['p95_latency_ms'] == 3.25
        assert data['intra_refresh_active'] == 1
        assert b'1280x720' in subprocess.check_output([cli, '--raw'])
    os.environ['BC250_STATS_PATH'] = str(tmp / 'truncated')
    assert subprocess.run([cli, '--json'], capture_output=True).returncode == 1
PY
