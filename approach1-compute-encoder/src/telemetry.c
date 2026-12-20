/* bc250-encoding-decoding-fix v0.5.8 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * telemetry.c - Real-time observability and shared-memory telemetry for AMD BC-250
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "telemetry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <errno.h>
#include <math.h>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
extern char *program_invocation_short_name;
#define HAVE_POSIX_SHM 1
#else
#define HAVE_POSIX_SHM 0
#endif

#include <stdatomic.h>

static char g_shm_path[256] = {0};
static int g_shm_fd = -1;
static bc250_telemetry_data_t *g_shm_ptr = NULL;
static bool g_initialized = false;

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return 1;
    return 0;
}

uint64_t bc250_monotonic_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    }
    return 0;
}

void bc250_latency_tracker_record(bc250_latency_tracker_t *tr,
                                  double latency_ms,
                                  size_t frame_bytes,
                                  uint64_t now_ns) {
    if (!tr) return;
    if (!isfinite(latency_ms) || latency_ms < 0.0) latency_ms = 0.0;

    tr->samples_ms[tr->head] = latency_ms;
    tr->head = (tr->head + 1u) % BC250_TELEMETRY_LATENCY_WINDOW;
    if (tr->count < BC250_TELEMETRY_LATENCY_WINDOW) tr->count++;
    if (latency_ms > tr->max_ms) tr->max_ms = latency_ms;

    if (now_ns == 0) now_ns = bc250_monotonic_ns();
    if (now_ns == 0) return;

    if (tr->win_start_ns == 0 || now_ns < tr->win_start_ns) {
        tr->win_start_ns = now_ns;
        tr->win_bytes = (uint64_t)frame_bytes;
        tr->win_frames = 1;
        return;
    }

    tr->win_bytes += (uint64_t)frame_bytes;
    tr->win_frames++;
    uint64_t elapsed_ns = now_ns - tr->win_start_ns;
    /* Publish rolling bitrate/FPS once at least 0.5s (or 15+ frames after 0.25s) elapses. */
    if (elapsed_ns >= 500000000ull || (tr->win_frames >= 15 && elapsed_ns >= 250000000ull)) {
        double secs = (double)elapsed_ns / 1e9;
        if (secs > 0.0) {
            tr->measured_fps = (double)tr->win_frames / secs;
            double bps = ((double)tr->win_bytes * 8.0) / secs;
            if (bps > (double)UINT32_MAX) bps = (double)UINT32_MAX;
            tr->measured_bitrate_bps = (uint32_t)(bps + 0.5);
        }
        tr->win_start_ns = now_ns;
        tr->win_bytes = 0;
        tr->win_frames = 0;
    }
}

void bc250_latency_tracker_snapshot(const bc250_latency_tracker_t *tr,
                                    double *out_p95_ms,
                                    double *out_p99_ms,
                                    double *out_max_ms,
                                    double *out_fps,
                                    uint32_t *out_bitrate_bps) {
    if (!tr) {
        if (out_p95_ms) *out_p95_ms = 0.0;
        if (out_p99_ms) *out_p99_ms = 0.0;
        if (out_max_ms) *out_max_ms = 0.0;
        if (out_fps) *out_fps = 0.0;
        if (out_bitrate_bps) *out_bitrate_bps = 0;
        return;
    }

    if (out_max_ms) *out_max_ms = tr->max_ms;
    if (out_fps) *out_fps = tr->measured_fps;
    if (out_bitrate_bps) *out_bitrate_bps = tr->measured_bitrate_bps;

    if (!out_p95_ms && !out_p99_ms) return;
    if (tr->count == 0) {
        if (out_p95_ms) *out_p95_ms = 0.0;
        if (out_p99_ms) *out_p99_ms = 0.0;
        return;
    }

    double sorted[BC250_TELEMETRY_LATENCY_WINDOW];
    memcpy(sorted, tr->samples_ms, (size_t)tr->count * sizeof(double));
    qsort(sorted, tr->count, sizeof(double), cmp_double);

    size_t idx95 = (size_t)ceil((double)tr->count * 0.95);
    size_t idx99 = (size_t)ceil((double)tr->count * 0.99);
    if (idx95 > 0) idx95--;
    if (idx99 > 0) idx99--;
    if (idx95 >= tr->count) idx95 = tr->count - 1u;
    if (idx99 >= tr->count) idx99 = tr->count - 1u;

    if (out_p95_ms) *out_p95_ms = sorted[idx95];
    if (out_p99_ms) *out_p99_ms = sorted[idx99];
}

static void resolve_shm_path(void) {
    if (g_shm_path[0] != '\0') return;

    const char *env_path = getenv("BC250_STATS_PATH");
    if (env_path && *env_path) {
        snprintf(g_shm_path, sizeof(g_shm_path), "%s", env_path);
        return;
    }

#if HAVE_POSIX_SHM
    struct stat st;
    if (stat("/dev/shm", &st) == 0 && S_ISDIR(st.st_mode)) {
        snprintf(g_shm_path, sizeof(g_shm_path), "%s", BC250_SHM_PATH_DEFAULT);
        return;
    }

    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        snprintf(g_shm_path, sizeof(g_shm_path), "%s/bc250_stats", xdg);
        return;
    }

    snprintf(g_shm_path, sizeof(g_shm_path), "%s", "/tmp/bc250_stats");
#else
    const char *tmp = getenv("TEMP");
    if (!tmp) tmp = getenv("TMP");
    if (tmp && *tmp) {
        snprintf(g_shm_path, sizeof(g_shm_path), "%s/bc250_stats", tmp);
    } else {
        snprintf(g_shm_path, sizeof(g_shm_path), "%s", "bc250_stats");
    }
#endif
}

const char *bc250_telemetry_get_path(void) {
    resolve_shm_path();
    return g_shm_path;
}

int bc250_telemetry_init(void) {
    if (g_initialized && g_shm_ptr) return 0;

    /* Reset cached path so tests or callers changing BC250_STATS_PATH after
     * bc250_telemetry_close() pick up the new target cleanly. */
    g_shm_path[0] = '\0';
    resolve_shm_path();

#if HAVE_POSIX_SHM
    const int open_flags = O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW;
    g_shm_fd = open(g_shm_path, open_flags, 0666);
    if (g_shm_fd < 0 && (errno == EACCES || errno == EPERM || errno == ELOOP)) {
        snprintf(g_shm_path, sizeof(g_shm_path), "%s", "/tmp/bc250_stats");
        g_shm_fd = open(g_shm_path, open_flags, 0666);
    }
    if (g_shm_fd < 0 && (errno == EACCES || errno == EPERM || errno == ELOOP)) {
        snprintf(g_shm_path, sizeof(g_shm_path), "/tmp/bc250_stats_%u", (unsigned int)getuid());
        g_shm_fd = open(g_shm_path, open_flags, 0666);
    }

    if (g_shm_fd < 0) {
        return -1;
    }

    fchmod(g_shm_fd, 0666);

    size_t target_size = sizeof(bc250_telemetry_data_t);
    if (ftruncate(g_shm_fd, (off_t)target_size) != 0) {
        close(g_shm_fd);
        g_shm_fd = -1;
        return -1;
    }

    void *mapped = mmap(NULL, target_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_shm_fd, 0);
    if (mapped == MAP_FAILED) {
        close(g_shm_fd);
        g_shm_fd = -1;
        return -1;
    }

    g_shm_ptr = (bc250_telemetry_data_t *)mapped;
#else
    static bc250_telemetry_data_t local_fallback;
    g_shm_ptr = &local_fallback;
#endif

    g_initialized = true;
    return 0;
}

void bc250_telemetry_update(const bc250_telemetry_data_t *snapshot) {
    if (!snapshot) return;

    if (!g_initialized || !g_shm_ptr) {
        if (bc250_telemetry_init() != 0) return;
    }

    /* Seqlock update: increment sequence to odd value before writing */
    uint32_t seq = atomic_load_explicit((_Atomic uint32_t *)&g_shm_ptr->sequence, memory_order_relaxed);
    seq = (seq + 1u) | 1u;
    atomic_store_explicit((_Atomic uint32_t *)&g_shm_ptr->sequence, seq, memory_order_release);
    atomic_thread_fence(memory_order_release);

    const char *pname = snapshot->process_name[0] ? snapshot->process_name : "bc250";
#if defined(__linux__)
    if (snapshot->process_name[0] == '\0' && program_invocation_short_name) {
        pname = program_invocation_short_name;
    }
#endif

    double budget_pct = snapshot->budget_utilization_pct;
    double ref_lat = snapshot->ema_gpu_latency_ms > 0.0
                   ? snapshot->ema_gpu_latency_ms
                   : (snapshot->last_gpu_latency_ms > 0.0
                      ? snapshot->last_gpu_latency_ms
                      : snapshot->total_frame_latency_ms);
    if (budget_pct <= 0.0 && snapshot->frame_deadline_ms > 0.0 && ref_lat >= 0.0) {
        budget_pct = (ref_lat / snapshot->frame_deadline_ms) * 100.0;
    }

    char summary_line[256];
    if (snapshot->codec_name[0] && snapshot->backend_name[0]) {
        snprintf(summary_line, sizeof(summary_line),
                 "[BC-250] %s (PID %u) | %s/%s %ux%u | FPS: %.1f | %.2fms (EMA %.2fms, p95 %.2fms) | Tier: %u (%s) | %s\n",
                 pname,
                 snapshot->pid > 0 ? snapshot->pid : (uint32_t)getpid(),
                 snapshot->codec_name,
                 snapshot->backend_name,
                 snapshot->width,
                 snapshot->height,
                 snapshot->measured_fps > 0.0 ? snapshot->measured_fps : snapshot->target_fps,
                 snapshot->total_frame_latency_ms > 0.0 ? snapshot->total_frame_latency_ms : snapshot->last_gpu_latency_ms,
                 snapshot->ema_gpu_latency_ms,
                 snapshot->p95_latency_ms,
                 snapshot->current_tier,
                 snapshot->tier_name[0] ? snapshot->tier_name : "Active",
                 snapshot->is_async_compute ? "Async Compute" : "General Queue");
    } else {
        snprintf(summary_line, sizeof(summary_line),
                 "[BC-250] %s (PID %u) | FPS: %.1f | GPU: %.2fms (EMA: %.2fms) | Tier: %u (%s) | %s | Dropped Prev: %llu\n",
                 pname,
                 snapshot->pid > 0 ? snapshot->pid : (uint32_t)getpid(),
                 snapshot->measured_fps > 0.0 ? snapshot->measured_fps : snapshot->target_fps,
                 snapshot->last_gpu_latency_ms,
                 snapshot->ema_gpu_latency_ms,
                 snapshot->current_tier,
                 snapshot->tier_name[0] ? snapshot->tier_name : "Active",
                 snapshot->is_async_compute ? "Async Compute" : "General Queue",
                 (unsigned long long)snapshot->dropped_frames_prevented);
    }

    memset(g_shm_ptr->text_summary, 0, sizeof(g_shm_ptr->text_summary));
    snprintf(g_shm_ptr->text_summary, sizeof(g_shm_ptr->text_summary), "%s", summary_line);

    g_shm_ptr->magic = BC250_TELEMETRY_MAGIC;
    g_shm_ptr->version = BC250_TELEMETRY_VERSION;
    g_shm_ptr->struct_size = (uint32_t)sizeof(bc250_telemetry_data_t);
    g_shm_ptr->pid = snapshot->pid > 0 ? snapshot->pid : (uint32_t)getpid();
    snprintf(g_shm_ptr->process_name, sizeof(g_shm_ptr->process_name), "%s", pname);

    uint64_t now_ns = bc250_monotonic_ns();
    g_shm_ptr->timestamp_ns = now_ns ? now_ns : snapshot->timestamp_ns;

    g_shm_ptr->last_gpu_latency_ms = snapshot->last_gpu_latency_ms;
    g_shm_ptr->ema_gpu_latency_ms = snapshot->ema_gpu_latency_ms;
    g_shm_ptr->last_cpu_latency_ms = snapshot->last_cpu_latency_ms;
    g_shm_ptr->total_frame_latency_ms = snapshot->total_frame_latency_ms;
    g_shm_ptr->frame_deadline_ms = snapshot->frame_deadline_ms;

    g_shm_ptr->is_async_compute = snapshot->is_async_compute;
    g_shm_ptr->compute_queue_family = snapshot->compute_queue_family;
    g_shm_ptr->double_buffered_slot = snapshot->double_buffered_slot;

    g_shm_ptr->current_tier = snapshot->current_tier;
    snprintf(g_shm_ptr->tier_name, sizeof(g_shm_ptr->tier_name), "%s", snapshot->tier_name);
    g_shm_ptr->total_frames = snapshot->total_frames;
    g_shm_ptr->tier0_frames = snapshot->tier0_frames;
    g_shm_ptr->tier1_frames = snapshot->tier1_frames;
    g_shm_ptr->offload_frames = snapshot->offload_frames;
    g_shm_ptr->failover_frames = snapshot->failover_frames;
    g_shm_ptr->dropped_frames_prevented = snapshot->dropped_frames_prevented;

    g_shm_ptr->target_fps = snapshot->target_fps;
    g_shm_ptr->measured_fps = snapshot->measured_fps;
    g_shm_ptr->target_bitrate = snapshot->target_bitrate;
    g_shm_ptr->current_qp = snapshot->current_qp;
    g_shm_ptr->buffer_fullness = snapshot->buffer_fullness;
    g_shm_ptr->jitter_smoothing_active = snapshot->jitter_smoothing_active;

    /* v3 fields */
    g_shm_ptr->width = snapshot->width;
    g_shm_ptr->height = snapshot->height;
    snprintf(g_shm_ptr->codec_name, sizeof(g_shm_ptr->codec_name), "%s", snapshot->codec_name);
    snprintf(g_shm_ptr->backend_name, sizeof(g_shm_ptr->backend_name), "%s", snapshot->backend_name);
    g_shm_ptr->measured_bitrate_bps = snapshot->measured_bitrate_bps;
    g_shm_ptr->last_encode_bytes = snapshot->last_encode_bytes;
    g_shm_ptr->max_latency_ms = snapshot->max_latency_ms;
    g_shm_ptr->p95_latency_ms = snapshot->p95_latency_ms;
    g_shm_ptr->p99_latency_ms = snapshot->p99_latency_ms;
    g_shm_ptr->budget_utilization_pct = budget_pct;
    g_shm_ptr->intra_refresh_active = snapshot->intra_refresh_active;

    atomic_thread_fence(memory_order_release);
    atomic_store_explicit((_Atomic uint32_t *)&g_shm_ptr->sequence, seq + 1u, memory_order_release);
}

int bc250_telemetry_read(bc250_telemetry_data_t *out_data) {
    if (!out_data) return -1;

    if (!g_initialized) {
        g_shm_path[0] = '\0';
    }
    resolve_shm_path();

#if HAVE_POSIX_SHM
    int fd = open(g_shm_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }

    const size_t min_v2_size = offsetof(bc250_telemetry_data_t, width);
    if (st.st_size < (off_t)min_v2_size) {
        close(fd);
        return -1;
    }

    size_t map_sz = (st.st_size < (off_t)sizeof(bc250_telemetry_data_t))
                    ? (size_t)st.st_size
                    : sizeof(bc250_telemetry_data_t);

    void *map = mmap(NULL, map_sz, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }

    const bc250_telemetry_data_t *shm = (const bc250_telemetry_data_t *)map;

    for (int retry = 0; retry < 10; retry++) {
        uint32_t s1 = atomic_load_explicit((_Atomic uint32_t *)&shm->sequence, memory_order_acquire);
        if (s1 & 1u) {
            struct timespec pause_ts = { .tv_sec = 0, .tv_nsec = 100000 };
            nanosleep(&pause_ts, NULL);
            continue;
        }

        memset(out_data, 0, sizeof(*out_data));
        atomic_thread_fence(memory_order_acquire);
        memcpy(out_data, shm, map_sz);
        atomic_thread_fence(memory_order_acquire);

        uint32_t s2 = atomic_load_explicit((_Atomic uint32_t *)&shm->sequence, memory_order_acquire);
        if (s1 == s2 && !(s1 & 1u)) {
            munmap(map, map_sz);
            close(fd);
            if (out_data->magic != BC250_TELEMETRY_MAGIC) return -1;
            if (out_data->version < 2) return -1;
            if (out_data->version >= 3 && map_sz < sizeof(bc250_telemetry_data_t)) return -1;
            out_data->text_summary[sizeof(out_data->text_summary) - 1] = '\0';
            out_data->process_name[sizeof(out_data->process_name) - 1] = '\0';
            out_data->tier_name[sizeof(out_data->tier_name) - 1] = '\0';
            out_data->codec_name[sizeof(out_data->codec_name) - 1] = '\0';
            out_data->backend_name[sizeof(out_data->backend_name) - 1] = '\0';
            return 0;
        }
    }

    munmap(map, map_sz);
    close(fd);
    return -1;
#else
    if (g_shm_ptr) {
        memcpy(out_data, g_shm_ptr, sizeof(bc250_telemetry_data_t));
        return (out_data->magic == BC250_TELEMETRY_MAGIC) ? 0 : -1;
    }
    return -1;
#endif
}

void bc250_telemetry_close(void) {
#if HAVE_POSIX_SHM
    if (g_shm_ptr && g_shm_ptr != MAP_FAILED) {
        munmap(g_shm_ptr, sizeof(bc250_telemetry_data_t));
        g_shm_ptr = NULL;
    }
    if (g_shm_fd >= 0) {
        close(g_shm_fd);
        g_shm_fd = -1;
    }
#endif
    g_shm_path[0] = '\0';
    g_initialized = false;
}
