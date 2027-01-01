/* bc250-encoding-decoding-fix v0.5.9 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * telemetry.h - Real-time observability and shared-memory telemetry for AMD BC-250
 */

#ifndef BC250_TELEMETRY_H
#define BC250_TELEMETRY_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BC250_TELEMETRY_MAGIC 0x30353242 /* "B250" in little-endian */
#define BC250_TELEMETRY_VERSION 3
#define BC250_TELEMETRY_LATENCY_WINDOW 128

#define BC250_SHM_PATH_DEFAULT "/dev/shm/bc250_stats"

/*
 * Dual-format telemetry structure (v3, backwards-compatible prefix with v2):
 * 1. Byte 0..255: Null-terminated human-readable ASCII summary string.
 *    Any tool or human running "cat /dev/shm/bc250_stats" or "head -n 1"
 *    instantly sees a live formatted telemetry line without binary noise.
 * 2. Binary fields from offset 256 onward:
 *    Structured metrics with atomic seqlock for lockless, zero-overhead
 *    consumption by monitoring overlays (MangoHud, SteamVR, Sunshine Web UI,
 *    and tools/bc250_stats).
 */
typedef struct {
    /* Human-readable ASCII header (offset 0..255) */
    char text_summary[256];

    /* Binary protocol identification */
    uint32_t magic;                 /* 0x30353242 ("B250") */
    uint32_t version;               /* BC250_TELEMETRY_VERSION = 3 */
    uint32_t struct_size;           /* sizeof(bc250_telemetry_data_t) */
    uint32_t pid;                   /* Process ID */
    char process_name[32];          /* "sunshine", "obs", "ffmpeg", etc. */

    /* Atomic sequence counter (odd = writer updating, even = stable) */
    uint32_t sequence;
    uint32_t reserved_timestamp;    /* Explicit x86_64 padding on both ABIs */
    uint64_t timestamp_ns;          /* Monotonic timestamp in nanoseconds */

    /* Real-time encode latencies (milliseconds) */
    double last_gpu_latency_ms;
    double ema_gpu_latency_ms;
    double last_cpu_latency_ms;
    double total_frame_latency_ms;
    double frame_deadline_ms;       /* e.g. 16.67 for 60fps, 8.33 for 120fps */

    /* Hardware queue & pipelining */
    uint32_t is_async_compute;      /* 1 if dedicated ACE hardware async compute queue active */
    uint32_t compute_queue_family;
    uint32_t double_buffered_slot;  /* 0 or 1 */

    /* Governor v2 telemetry */
    uint32_t current_tier;          /* 0: GPU Full, 1: GPU Fast, 2: CPU Offload, 3: Failover */
    char tier_name[24];             /* "GPU Full ME", "GPU Fast ME", etc. */
    uint64_t total_frames;
    uint64_t tier0_frames;
    uint64_t tier1_frames;
    uint64_t offload_frames;
    uint64_t failover_frames;
    uint64_t dropped_frames_prevented;

    /* Rate control & Network metrics */
    double target_fps;
    double measured_fps;
    uint32_t target_bitrate;
    uint32_t current_qp;
    int64_t buffer_fullness;
    uint32_t jitter_smoothing_active;

    /* v3 extended metrics (appended after v2 layout for ABI compatibility) */
    uint32_t width;
    uint32_t height;
    char codec_name[16];            /* "H.264", "HEVC", "HEVC10" */
    char backend_name[24];          /* "x264", "x264-fallback", "compute", "x265", "hevc-cpu" */
    uint32_t measured_bitrate_bps;  /* Rolling ~1s emitted bitrate in bits/sec */
    uint32_t last_encode_bytes;     /* Size of most recent encoded access unit */
    uint32_t reserved_latency;
    double max_latency_ms;          /* Peak observed encode latency in session */
    double p95_latency_ms;          /* 95th percentile over rolling window */
    double p99_latency_ms;          /* 99th percentile over rolling window */
    double budget_utilization_pct;  /* EMA/last latency as % of frame_deadline_ms */
    uint32_t intra_refresh_active;  /* 1 when periodic rolling intra-refresh is enabled */
    uint32_t reserved_tail;
} bc250_telemetry_data_t;

#ifndef __cplusplus
_Static_assert(offsetof(bc250_telemetry_data_t, sequence) == 304, "telemetry sequence offset");
_Static_assert(offsetof(bc250_telemetry_data_t, timestamp_ns) == 312, "telemetry timestamp offset");
_Static_assert(offsetof(bc250_telemetry_data_t, width) == 484, "telemetry v2 prefix");
_Static_assert(offsetof(bc250_telemetry_data_t, max_latency_ms) == 544, "telemetry latency offset");
_Static_assert(sizeof(bc250_telemetry_data_t) == 584, "telemetry v3 wire size");
#endif

enum { BC250_V2_I386_SIZE = 480, BC250_V3_I386_SIZE = 572 };

/* Only normalize a private copy after checking the seqlock. Old i386 writers
 * used four-byte alignment for uint64_t and double. Their sequence and size
 * fields are at the same offsets, so we can expand the two ranges in place,
 * moving the tail first. Check the declared size to distinguish truncated
 * x86_64 snapshots from genuine i386 files of the same length. */
static inline int bc250_telemetry_normalize(bc250_telemetry_data_t *t, size_t bytes) {
    if (t->magic != BC250_TELEMETRY_MAGIC || t->struct_size > bytes) return -1;
    const size_t prefix = offsetof(bc250_telemetry_data_t, width);
    unsigned char *raw = (unsigned char *)t;
    if (t->version == 2) {
        if (t->struct_size != BC250_V2_I386_SIZE && t->struct_size != prefix &&
            t->struct_size != 488) return -1; /* v2 with x86_64 tail padding */
    } else if (t->version != 3 ||
               (t->struct_size != BC250_V3_I386_SIZE && t->struct_size != sizeof(*t))) {
        return -1;
    }

    if (t->struct_size == BC250_V3_I386_SIZE) {
        memmove(raw + 544, raw + 536, BC250_V3_I386_SIZE - 536);
        t->reserved_latency = t->reserved_tail = 0;
    }
    if (t->struct_size == BC250_V2_I386_SIZE || t->struct_size == BC250_V3_I386_SIZE) {
        const size_t end = t->version == 2 ? BC250_V2_I386_SIZE : 536;
        memmove(raw + 312, raw + 308, end - 308);
        t->reserved_timestamp = 0;
    }
    if (t->version == 2) memset(raw + prefix, 0, sizeof(*t) - prefix);
    t->text_summary[sizeof(t->text_summary) - 1] = '\0';
    t->process_name[sizeof(t->process_name) - 1] = '\0';
    t->tier_name[sizeof(t->tier_name) - 1] = '\0';
    t->codec_name[sizeof(t->codec_name) - 1] = '\0';
    t->backend_name[sizeof(t->backend_name) - 1] = '\0';
    return 0;
}

/*
 * Fixed-size, zero-allocation rolling latency/bitrate/FPS tracker.
 * Used across all H.264 and HEVC backends (compute, x264, x264-fallback, x265)
 * so telemetry reflects real wall-clock spikes and emitted bitrate uniformly.
 */
typedef struct {
    double samples_ms[BC250_TELEMETRY_LATENCY_WINDOW];
    uint32_t head;
    uint32_t count;
    double max_ms;
    uint64_t win_start_ns;
    uint64_t win_bytes;
    uint32_t win_frames;
    double measured_fps;
    uint32_t measured_bitrate_bps;
} bc250_latency_tracker_t;

/**
 * Returns CLOCK_MONOTONIC timestamp in nanoseconds (0 on error).
 */
uint64_t bc250_monotonic_ns(void);

/**
 * Records a completed frame in the rolling latency & bitrate tracker.
 */
void bc250_latency_tracker_record(bc250_latency_tracker_t *tr,
                                  double latency_ms,
                                  size_t frame_bytes,
                                  uint64_t now_ns);

/**
 * Computes p95, p99, max latency, rolling FPS, and rolling bitrate from tracker.
 * Any output pointer may be NULL.
 */
void bc250_latency_tracker_snapshot(const bc250_latency_tracker_t *tr,
                                    double *out_p95_ms,
                                    double *out_p99_ms,
                                    double *out_max_ms,
                                    double *out_fps,
                                    uint32_t *out_bitrate_bps);

/**
 * Initializes telemetry shared-memory segment (/dev/shm/bc250_stats).
 * Safe to call multiple times (idempotent within the process).
 */
int bc250_telemetry_init(void);

/**
 * Updates telemetry shared-memory with latest frame metrics.
 * Uses atomic seqlock sequencing for lockless, non-blocking readers.
 */
void bc250_telemetry_update(const bc250_telemetry_data_t *snapshot);

/**
 * Reads telemetry data from shared memory.
 * Accepts both v2 and v3 snapshots cleanly while rejecting truncated files.
 * Returns 0 on success, -1 on failure or uninitialized.
 */
int bc250_telemetry_read(bc250_telemetry_data_t *out_data);

/**
 * Closes telemetry shared memory mapping.
 */
void bc250_telemetry_close(void);

/**
 * Returns the active shared-memory file path.
 */
const char *bc250_telemetry_get_path(void);

#ifdef __cplusplus
}
#endif

#endif /* BC250_TELEMETRY_H */
