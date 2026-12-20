/* bc250-encoding-decoding-fix v0.5.8 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * bc250_stats.c - Real-time telemetry monitor for AMD BC-250 VA-API driver
 *
 * Reads /dev/shm/bc250_stats (or $BC250_STATS_PATH) updated by the encoder.
 *
 * Usage:
 *   bc250_stats             # Print current live stats snapshot
 *   bc250_stats --watch     # Live updating stats dashboard + latency sparkline
 *   bc250_stats --json      # Output structured RFC 8259 JSON
 *   bc250_stats --csv       # Output CSV rows (ideal for benchmark captures)
 *   bc250_stats --hud       # Compact single-line output for MangoHud/OSD
 *   bc250_stats --raw       # Output raw ASCII header
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <stddef.h>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <signal.h>
#define HAVE_POSIX_SHM 1
#else
#include <windows.h>
#define HAVE_POSIX_SHM 0
#endif

#include <stdatomic.h>

#if __has_include("telemetry.h")
#include "telemetry.h"
typedef bc250_telemetry_data_t bc250_telemetry_layout_t;
#elif __has_include("../approach1-compute-encoder/src/telemetry.h")
#include "../approach1-compute-encoder/src/telemetry.h"
typedef bc250_telemetry_data_t bc250_telemetry_layout_t;
#else
#define BC250_TELEMETRY_MAGIC 0x30353242 /* "B250" */
#define BC250_TELEMETRY_VERSION 3
#define BC250_SHM_PATH_DEFAULT "/dev/shm/bc250_stats"

typedef struct {
    char text_summary[256];
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    uint32_t pid;
    char process_name[32];
    uint32_t sequence;
    uint64_t timestamp_ns;
    double last_gpu_latency_ms;
    double ema_gpu_latency_ms;
    double last_cpu_latency_ms;
    double total_frame_latency_ms;
    double frame_deadline_ms;
    uint32_t is_async_compute;
    uint32_t compute_queue_family;
    uint32_t double_buffered_slot;
    uint32_t current_tier;
    char tier_name[24];
    uint64_t total_frames;
    uint64_t tier0_frames;
    uint64_t tier1_frames;
    uint64_t offload_frames;
    uint64_t failover_frames;
    uint64_t dropped_frames_prevented;
    double target_fps;
    double measured_fps;
    uint32_t target_bitrate;
    uint32_t current_qp;
    int64_t buffer_fullness;
    uint32_t jitter_smoothing_active;
    uint32_t width;
    uint32_t height;
    char codec_name[16];
    char backend_name[24];
    uint32_t measured_bitrate_bps;
    uint32_t last_encode_bytes;
    double max_latency_ms;
    double p95_latency_ms;
    double p99_latency_ms;
    double budget_utilization_pct;
    uint32_t intra_refresh_active;
} bc250_telemetry_layout_t;
#endif

#define SPARKLINE_LEN 32

static double g_spark_samples[SPARKLINE_LEN];
static size_t g_spark_head = 0;
static size_t g_spark_count = 0;

static void push_spark_sample(double ms) {
    if (!isfinite(ms) || ms < 0.0) ms = 0.0;
    g_spark_samples[g_spark_head] = ms;
    g_spark_head = (g_spark_head + 1u) % SPARKLINE_LEN;
    if (g_spark_count < SPARKLINE_LEN) g_spark_count++;
}

static void format_sparkline(char *out, size_t out_cap, double deadline_ms) {
    static const char levels[] = " .:-=+*#%@";
    const size_t nlevels = sizeof(levels) - 1;
    if (out_cap == 0) return;
    double scale = deadline_ms > 0.0 ? deadline_ms : 16.666667;
    size_t pos = 0;
    size_t start = (g_spark_count == SPARKLINE_LEN) ? g_spark_head : 0;
    for (size_t i = 0; i < g_spark_count && pos + 1 < out_cap; i++) {
        double v = g_spark_samples[(start + i) % SPARKLINE_LEN];
        double ratio = v / scale;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        size_t idx = (size_t)(ratio * (double)(nlevels - 1) + 0.5);
        out[pos++] = levels[idx];
    }
    out[pos] = '\0';
}

static double display_latency_ms(const bc250_telemetry_layout_t *t) {
    if (t->total_frame_latency_ms > 0.0) return t->total_frame_latency_ms;
    if (t->last_gpu_latency_ms > 0.0) return t->last_gpu_latency_ms;
    if (t->last_cpu_latency_ms > 0.0) return t->last_cpu_latency_ms;
    return t->ema_gpu_latency_ms;
}

static void print_json_escaped(const char *s) {
    if (!s) return;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '\"': fputs("\\\"", stdout); break;
            case '\\': fputs("\\\\", stdout); break;
            case '\b': fputs("\\b", stdout); break;
            case '\f': fputs("\\f", stdout); break;
            case '\n': fputs("\\n", stdout); break;
            case '\r': fputs("\\r", stdout); break;
            case '\t': fputs("\\t", stdout); break;
            default:
                if (*p < 0x20) {
                    fprintf(stdout, "\\u%04x", (unsigned int)*p);
                } else {
                    fputc((int)*p, stdout);
                }
                break;
        }
    }
}

static const char *get_stats_path(void) {
    const char *env = getenv("BC250_STATS_PATH");
    if (env && *env) return env;
#if HAVE_POSIX_SHM
    struct stat st;
    if (stat("/dev/shm", &st) == 0 && S_ISDIR(st.st_mode)) {
        return BC250_SHM_PATH_DEFAULT;
    }
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && *xdg) {
        static char xdg_path[256];
        snprintf(xdg_path, sizeof(xdg_path), "%s/bc250_stats", xdg);
        return xdg_path;
    }
    return "/tmp/bc250_stats";
#else
    const char *tmp = getenv("TEMP");
    if (!tmp) tmp = getenv("TMP");
    if (tmp && *tmp) {
        static char win_path[256];
        snprintf(win_path, sizeof(win_path), "%s/bc250_stats", tmp);
        return win_path;
    }
    return "bc250_stats";
#endif
}

static int read_telemetry_snapshot(const char *path, bc250_telemetry_layout_t *out) {
    if (!out) return -1;
#if HAVE_POSIX_SHM
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -1;
    }

    const size_t min_v2_size = offsetof(bc250_telemetry_layout_t, width);
    if (st.st_size < (off_t)min_v2_size) {
        close(fd);
        return -1;
    }

    size_t map_sz = (st.st_size < (off_t)sizeof(bc250_telemetry_layout_t))
                    ? (size_t)st.st_size
                    : sizeof(bc250_telemetry_layout_t);

    void *map = mmap(NULL, map_sz, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }

    const bc250_telemetry_layout_t *shm = (const bc250_telemetry_layout_t *)map;
    for (int retry = 0; retry < 10; retry++) {
        uint32_t s1 = atomic_load_explicit((_Atomic uint32_t *)&shm->sequence, memory_order_acquire);
        if (s1 & 1u) {
            struct timespec pause_ts = { .tv_sec = 0, .tv_nsec = 100000 };
            nanosleep(&pause_ts, NULL);
            continue;
        }

        memset(out, 0, sizeof(*out));
        atomic_thread_fence(memory_order_acquire);
        memcpy(out, shm, map_sz);
        atomic_thread_fence(memory_order_acquire);

        uint32_t s2 = atomic_load_explicit((_Atomic uint32_t *)&shm->sequence, memory_order_acquire);
        if (s1 == s2 && !(s1 & 1u)) {
            munmap(map, map_sz);
            close(fd);
            if (out->magic != BC250_TELEMETRY_MAGIC || out->version < 2) return -1;
            if (out->version >= 3 && map_sz < sizeof(bc250_telemetry_layout_t)) return -1;
            out->text_summary[sizeof(out->text_summary) - 1] = '\0';
            out->process_name[sizeof(out->process_name) - 1] = '\0';
            out->tier_name[sizeof(out->tier_name) - 1] = '\0';
            out->codec_name[sizeof(out->codec_name) - 1] = '\0';
            out->backend_name[sizeof(out->backend_name) - 1] = '\0';
            return 0;
        }
    }

    munmap(map, map_sz);
    close(fd);
    return -1;
#else
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    memset(out, 0, sizeof(*out));
    size_t read_bytes = fread(out, 1, sizeof(*out), f);
    fclose(f);
    const size_t min_v2_size = offsetof(bc250_telemetry_layout_t, width);
    if (read_bytes < min_v2_size || out->magic != BC250_TELEMETRY_MAGIC || out->version < 2) return -1;
    if (out->version >= 3 && read_bytes < sizeof(*out)) return -1;
    return 0;
#endif
}

static void print_formatted(const bc250_telemetry_layout_t *t, bool show_spark) {
    double cur_lat = display_latency_ms(t);
    double util_pct = t->budget_utilization_pct;
    if (util_pct <= 0.0 && t->frame_deadline_ms > 0.0) {
        util_pct = (cur_lat / t->frame_deadline_ms) * 100.0;
    }

    printf("==================================================================\n");
    printf("   AMD BC-250 Cyan Skillfish Live Telemetry & Governor v2 Stats\n");
    printf("==================================================================\n");
    printf(" Application:       %s (PID: %u)\n", t->process_name[0] ? t->process_name : "active", t->pid);
    if (t->codec_name[0] || t->backend_name[0] || (t->width > 0 && t->height > 0)) {
        printf(" Stream Pipeline:   %ux%u %s [%s]%s\n",
               t->width, t->height,
               t->codec_name[0] ? t->codec_name : "video",
               t->backend_name[0] ? t->backend_name : "auto",
               t->intra_refresh_active ? " + Intra-Refresh" : "");
    }
    printf(" Framerate Target:  %.1f FPS (Measured: %.1f FPS)\n", t->target_fps, t->measured_fps);
    printf(" Frame Deadline:    %.2f ms (Budget Used: %.1f%%)\n", t->frame_deadline_ms, util_pct);
    printf(" Frame Latency:     %.2f ms (EMA: %.2f ms", cur_lat, t->ema_gpu_latency_ms);
    if (t->p95_latency_ms > 0.0 || t->p99_latency_ms > 0.0 || t->max_latency_ms > 0.0) {
        printf(", p95: %.2f ms, p99: %.2f ms, Max: %.2f ms",
               t->p95_latency_ms, t->p99_latency_ms, t->max_latency_ms);
    }
    printf(")\n");
    if (show_spark && g_spark_count > 1) {
        char spark[SPARKLINE_LEN + 1];
        format_sparkline(spark, sizeof(spark), t->frame_deadline_ms);
        printf(" Latency Trend:     [%s] (0..%.1fms)\n", spark, t->frame_deadline_ms > 0.0 ? t->frame_deadline_ms : 16.7);
    }
    printf(" Active Governor:   Tier %u [%s]\n", t->current_tier, t->tier_name[0] ? t->tier_name : "Active");
    printf(" Compute Engine:    %s (Queue Family %u, Slot %u)\n",
           t->is_async_compute ? "Dedicated Async Compute (ACE)" : "General Graphics/Compute Queue",
           t->compute_queue_family, t->double_buffered_slot);
    printf(" Dropped Prevented: %llu frames preserved by predictive pacing\n", (unsigned long long)t->dropped_frames_prevented);
    printf(" Total Encoded:     %llu frames (T0: %llu, T1: %llu, CPU: %llu, Skip: %llu)\n",
           (unsigned long long)t->total_frames,
           (unsigned long long)t->tier0_frames,
           (unsigned long long)t->tier1_frames,
           (unsigned long long)t->offload_frames,
           (unsigned long long)t->failover_frames);
    if (t->measured_bitrate_bps > 0) {
        printf(" Rate Controller:   Measured %u kbps / Target %u kbps | QP %u | Buffer %lld bits\n",
               t->measured_bitrate_bps / 1000u, t->target_bitrate / 1000u, t->current_qp, (long long)t->buffer_fullness);
    } else {
        printf(" Rate Controller:   Target %u kbps | QP %u | Buffer %lld bits\n",
               t->target_bitrate / 1000u, t->current_qp, (long long)t->buffer_fullness);
    }
    printf(" Jitter Smoothing:  %s\n", t->jitter_smoothing_active ? "Active (Anti-burst damping)" : "Disabled");
    printf("==================================================================\n");
}

static void print_json(const bc250_telemetry_layout_t *t) {
    printf("{\n");
    printf("  \"magic\": \"0x%08X\",\n", t->magic);
    printf("  \"version\": %u,\n", t->version);
    printf("  \"pid\": %u,\n", t->pid);
    printf("  \"process_name\": \""); print_json_escaped(t->process_name); printf("\",\n");
    printf("  \"sequence\": %u,\n", t->sequence);
    printf("  \"timestamp_ns\": %llu,\n", (unsigned long long)t->timestamp_ns);
    printf("  \"width\": %u,\n", t->width);
    printf("  \"height\": %u,\n", t->height);
    printf("  \"codec_name\": \""); print_json_escaped(t->codec_name); printf("\",\n");
    printf("  \"backend_name\": \""); print_json_escaped(t->backend_name); printf("\",\n");
    printf("  \"last_gpu_latency_ms\": %.3f,\n", t->last_gpu_latency_ms);
    printf("  \"ema_gpu_latency_ms\": %.3f,\n", t->ema_gpu_latency_ms);
    printf("  \"last_cpu_latency_ms\": %.3f,\n", t->last_cpu_latency_ms);
    printf("  \"total_frame_latency_ms\": %.3f,\n", t->total_frame_latency_ms);
    printf("  \"p95_latency_ms\": %.3f,\n", t->p95_latency_ms);
    printf("  \"p99_latency_ms\": %.3f,\n", t->p99_latency_ms);
    printf("  \"max_latency_ms\": %.3f,\n", t->max_latency_ms);
    printf("  \"budget_utilization_pct\": %.2f,\n", t->budget_utilization_pct);
    printf("  \"frame_deadline_ms\": %.3f,\n", t->frame_deadline_ms);
    printf("  \"is_async_compute\": %u,\n", t->is_async_compute);
    printf("  \"compute_queue_family\": %u,\n", t->compute_queue_family);
    printf("  \"double_buffered_slot\": %u,\n", t->double_buffered_slot);
    printf("  \"current_tier\": %u,\n", t->current_tier);
    printf("  \"tier_name\": \""); print_json_escaped(t->tier_name); printf("\",\n");
    printf("  \"total_frames\": %llu,\n", (unsigned long long)t->total_frames);
    printf("  \"tier0_frames\": %llu,\n", (unsigned long long)t->tier0_frames);
    printf("  \"tier1_frames\": %llu,\n", (unsigned long long)t->tier1_frames);
    printf("  \"offload_frames\": %llu,\n", (unsigned long long)t->offload_frames);
    printf("  \"failover_frames\": %llu,\n", (unsigned long long)t->failover_frames);
    printf("  \"dropped_frames_prevented\": %llu,\n", (unsigned long long)t->dropped_frames_prevented);
    printf("  \"target_fps\": %.2f,\n", t->target_fps);
    printf("  \"measured_fps\": %.2f,\n", t->measured_fps);
    printf("  \"target_bitrate\": %u,\n", t->target_bitrate);
    printf("  \"measured_bitrate_bps\": %u,\n", t->measured_bitrate_bps);
    printf("  \"last_encode_bytes\": %u,\n", t->last_encode_bytes);
    printf("  \"current_qp\": %u,\n", t->current_qp);
    printf("  \"buffer_fullness\": %lld,\n", (long long)t->buffer_fullness);
    printf("  \"jitter_smoothing_active\": %u,\n", t->jitter_smoothing_active);
    printf("  \"intra_refresh_active\": %u\n", t->intra_refresh_active);
    printf("}\n");
}

static void print_csv_header(void) {
    printf("timestamp_ns,pid,process,codec,backend,width,height,tier,fps_target,fps_measured,latency_ms,ema_ms,p95_ms,p99_ms,max_ms,deadline_ms,budget_pct,bitrate_target_bps,bitrate_measured_bps,qp,total_frames,failover_frames,intra_refresh\n");
}

static void print_csv_row(const bc250_telemetry_layout_t *t) {
    printf("%llu,%u,%s,%s,%s,%u,%u,%u,%.2f,%.2f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.2f,%u,%u,%u,%llu,%llu,%u\n",
           (unsigned long long)t->timestamp_ns,
           t->pid,
           t->process_name[0] ? t->process_name : "bc250",
           t->codec_name[0] ? t->codec_name : "unknown",
           t->backend_name[0] ? t->backend_name : "unknown",
           t->width, t->height, t->current_tier,
           t->target_fps, t->measured_fps,
           display_latency_ms(t), t->ema_gpu_latency_ms,
           t->p95_latency_ms, t->p99_latency_ms, t->max_latency_ms,
           t->frame_deadline_ms, t->budget_utilization_pct,
           t->target_bitrate, t->measured_bitrate_bps,
           t->current_qp,
           (unsigned long long)t->total_frames,
           (unsigned long long)t->failover_frames,
           t->intra_refresh_active);
    fflush(stdout);
}

static bool is_telemetry_active(const bc250_telemetry_layout_t *t) {
    if (!t || t->magic != BC250_TELEMETRY_MAGIC || t->total_frames == 0) return false;
#if HAVE_POSIX_SHM
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == 0 && t->timestamp_ns > 0) {
        uint64_t now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
        if (now_ns >= t->timestamp_ns && (now_ns - t->timestamp_ns) > 4000000000ull) {
            return false;
        }
    }
    if (t->pid > 0) {
        if (kill((pid_t)t->pid, 0) != 0 && errno == ESRCH) {
            return false;
        }
    }
#endif
    return true;
}

static void print_hud(const bc250_telemetry_layout_t *t, bool show_idle) {
    if (!is_telemetry_active(t)) {
        if (show_idle) printf("BC250: Idle\n");
        return;
    }

    const char *label = t->backend_name[0] ? t->backend_name : "T0 GPU";
    if (!t->backend_name[0]) {
        if (t->current_tier == 1) label = "T1 Fast";
        else if (t->current_tier == 2) label = "T2 CPU";
        else if (t->current_tier == 3) label = "T3 Skip";
    }

    double fps = t->measured_fps > 0.0 ? t->measured_fps : (t->target_fps > 0.0 ? t->target_fps : 60.0);
    double latency = display_latency_ms(t);
    uint32_t bps = t->measured_bitrate_bps > 0 ? t->measured_bitrate_bps : t->target_bitrate;
    double bitrate_mb = (double)bps / 1000000.0;

    if (t->dropped_frames_prevented > 0) {
        printf("BC250: [%s] %.1fms | %.0ffps | %.1fM (saved %llu)\n",
               label, latency, fps, bitrate_mb,
               (unsigned long long)t->dropped_frames_prevented);
    } else {
        printf("BC250: [%s] %.1fms | %.0ffps | %.1fM\n",
               label, latency, fps, bitrate_mb);
    }
}

static void print_compact(const bc250_telemetry_layout_t *t) {
    if (!is_telemetry_active(t)) {
        printf("[BC-250] Idle (No active encoder stream)\n");
        return;
    }

    const char *pname = t->process_name[0] ? t->process_name : "encoder";
    const char *tier_label = t->tier_name[0] ? t->tier_name : "Active";
    double fps = t->measured_fps > 0.0 ? t->measured_fps : t->target_fps;
    uint32_t bps = t->measured_bitrate_bps > 0 ? t->measured_bitrate_bps : t->target_bitrate;

    if (t->codec_name[0] || t->backend_name[0]) {
        printf("[BC-250] %s (PID %u) | %s/%s %ux%u | %.2fms (p95 %.2fms) | %.1ffps | %u kbps | QP %u\n",
               pname, t->pid,
               t->codec_name[0] ? t->codec_name : "video",
               t->backend_name[0] ? t->backend_name : "auto",
               t->width, t->height,
               display_latency_ms(t), t->p95_latency_ms,
               fps, bps / 1000u, t->current_qp);
    } else {
        printf("[BC-250] %s (PID %u) | Tier %u [%s] | Latency: %.2fms (EMA: %.2fms) | %.1ffps | %u kbps | QP %u | Drops Prev: %llu\n",
               pname, t->pid, t->current_tier, tier_label,
               t->last_gpu_latency_ms, t->ema_gpu_latency_ms,
               fps, bps / 1000u, t->current_qp,
               (unsigned long long)t->dropped_frames_prevented);
    }
}

int main(int argc, char **argv) {
    bool opt_watch = false;
    bool opt_json = false;
    bool opt_csv = false;
    bool opt_raw = false;
    bool opt_hud = false;
    bool opt_hud_all = false;
    bool opt_compact = false;
    bool csv_header_printed = false;
    double opt_interval = 1.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--watch") == 0) {
            opt_watch = true;
        } else if (strcmp(argv[i], "-j") == 0 || strcmp(argv[i], "--json") == 0) {
            opt_json = true;
        } else if (strcmp(argv[i], "--csv") == 0) {
            opt_csv = true;
        } else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--raw") == 0) {
            opt_raw = true;
        } else if (strcmp(argv[i], "--hud") == 0) {
            opt_hud = true;
        } else if (strcmp(argv[i], "--hud-all") == 0) {
            opt_hud = true;
            opt_hud_all = true;
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--compact") == 0) {
            opt_compact = true;
        } else if ((strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--interval") == 0) && i + 1 < argc) {
            const char *arg = argv[++i];
            char *end = NULL;
            errno = 0;
            double v = strtod(arg, &end);
            if (errno == 0 && end != arg && *end == '\0' && isfinite(v) && v >= 0.1) {
                opt_interval = v;
            }
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: bc250_stats [options]\n");
            printf("Options:\n");
            printf("  --hud                  Compact single-line output for MangoHud/OSD (silent when idle)\n");
            printf("  --hud-all              Single-line OSD output (shows 'BC250: Idle' when idle)\n");
            printf("  -c, --compact          Compact single-line summary output\n");
            printf("  -w, --watch            Continuously refresh display (live monitor + sparkline)\n");
            printf("  -i, --interval <sec>   Watch refresh interval in seconds (default: 1.0)\n");
            printf("  -j, --json             Output metrics as structured JSON\n");
            printf("  --csv                  Output CSV rows (with header) for benchmark logs\n");
            printf("  -r, --raw              Output raw ASCII summary string\n");
            printf("  -h, --help             Show this help message\n");
            return 0;
        }
    }

    const char *shm_path = get_stats_path();

    do {
        bc250_telemetry_layout_t data;
        memset(&data, 0, sizeof(data));
        int rc = read_telemetry_snapshot(shm_path, &data);
#if HAVE_POSIX_SHM
        if (rc != 0 && !getenv("BC250_STATS_PATH")) {
            if (strcmp(shm_path, "/tmp/bc250_stats") != 0) {
                rc = read_telemetry_snapshot("/tmp/bc250_stats", &data);
                if (rc == 0) shm_path = "/tmp/bc250_stats";
            }
            if (rc != 0) {
                static char uid_path[256];
                snprintf(uid_path, sizeof(uid_path), "/tmp/bc250_stats_%u", (unsigned int)getuid());
                rc = read_telemetry_snapshot(uid_path, &data);
                if (rc == 0) shm_path = uid_path;
            }
            if (rc != 0) {
                const char *sudo_uid = getenv("SUDO_UID");
                if (sudo_uid && *sudo_uid) {
                    static char sudo_path[256];
                    snprintf(sudo_path, sizeof(sudo_path), "/tmp/bc250_stats_%s", sudo_uid);
                    rc = read_telemetry_snapshot(sudo_path, &data);
                    if (rc == 0) shm_path = sudo_path;
                }
            }
            if (rc != 0) {
                DIR *d = opendir("/tmp");
                if (d) {
                    struct dirent *ent;
                    while ((ent = readdir(d)) != NULL) {
                        if (strncmp(ent->d_name, "bc250_stats_", 12) == 0) {
                            static char cand[512];
                            snprintf(cand, sizeof(cand), "/tmp/%s", ent->d_name);
                            if (read_telemetry_snapshot(cand, &data) == 0) {
                                shm_path = cand;
                                rc = 0;
                                break;
                            }
                        }
                    }
                    closedir(d);
                }
            }
        }
#endif

        if (opt_hud) {
            print_hud(rc == 0 ? &data : NULL, opt_hud_all);
            if (!opt_watch) return 0;
        } else if (opt_compact) {
            print_compact(rc == 0 ? &data : NULL);
            if (!opt_watch) return 0;
        } else if (rc != 0) {
            if (opt_watch && !opt_csv) printf("\033[H\033[J");
            fprintf(stderr, "[bc250_stats] No active BC-250 encode telemetry found at %s\n", shm_path);
            fprintf(stderr, "Note: Start Sunshine, Moonlight, OBS, or FFmpeg with bc250_drv_video to produce stats.\n");
            if (!opt_watch) return 1;
        } else {
            if (opt_csv) {
                if (!csv_header_printed) {
                    print_csv_header();
                    csv_header_printed = true;
                }
                print_csv_row(&data);
            } else if (opt_raw) {
                printf("%s", data.text_summary);
            } else if (opt_json) {
                print_json(&data);
            } else {
                push_spark_sample(display_latency_ms(&data));
                if (opt_watch) printf("\033[H\033[J");
                print_formatted(&data, opt_watch);
            }
        }

        if (opt_watch) {
#if HAVE_POSIX_SHM
            struct timespec req = {
                .tv_sec = (time_t)opt_interval,
                .tv_nsec = (long)((opt_interval - (time_t)opt_interval) * 1e9)
            };
            nanosleep(&req, NULL);
#else
            Sleep((DWORD)(opt_interval * 1000.0));
#endif
        }
    } while (opt_watch);

    return 0;
}
