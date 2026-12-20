/* bc250-encoding-decoding-fix v0.5.8 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * test_telemetry.c - Unit tests for Telemetry v3 ABI, rolling latency tracker,
 * truncated-file SIGBUS safety, legacy v2 compatibility, and seqlock concurrency.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>

#include "telemetry.h"

static void test_latency_tracker(void) {
    printf("[test_telemetry] Testing rolling latency/bitrate/FPS tracker...\n");

    bc250_latency_tracker_t tr;
    memset(&tr, 0, sizeof(tr));

    double p95 = -1.0, p99 = -1.0, mx = -1.0, fps = -1.0;
    uint32_t bps = 999;
    bc250_latency_tracker_snapshot(&tr, &p95, &p99, &mx, &fps, &bps);
    assert(p95 == 0.0 && p99 == 0.0 && mx == 0.0 && fps == 0.0 && bps == 0);

    /* Exact 1..100 ms ramp -> p95=95, p99=99, max=100 */
    const uint64_t t0 = 1000000000ull;
    for (int i = 1; i <= 100; i++) {
        bc250_latency_tracker_record(&tr, (double)i, 1000, t0 + (uint64_t)i * 10000000ull);
    }
    bc250_latency_tracker_snapshot(&tr, &p95, &p99, &mx, &fps, &bps);
    assert(fabs(p95 - 95.0) < 0.001);
    assert(fabs(p99 - 99.0) < 0.001);
    assert(fabs(mx - 100.0) < 0.001);
    assert(fps > 0.0 && bps > 0);

    /* Negative and NaN latencies sanitize cleanly to 0.0 */
    bc250_latency_tracker_record(&tr, -5.0, 500, t0 + 1100000000ull);
    bc250_latency_tracker_record(&tr, NAN, 500, t0 + 1110000000ull);
    bc250_latency_tracker_snapshot(&tr, &p95, &p99, &mx, NULL, NULL);
    assert(isfinite(p95) && isfinite(p99) && fabs(mx - 100.0) < 0.001);

    /* Overwrite entire 128-sample ring with 2.0 ms -> p95/p99 drop to 2.0 while max stays 100.0 */
    for (int i = 0; i < BC250_TELEMETRY_LATENCY_WINDOW + 10; i++) {
        bc250_latency_tracker_record(&tr, 2.0, 1000, t0 + 2000000000ull + (uint64_t)i * 16666667ull);
    }
    bc250_latency_tracker_snapshot(&tr, &p95, &p99, &mx, NULL, NULL);
    assert(fabs(p95 - 2.0) < 0.001);
    assert(fabs(p99 - 2.0) < 0.001);
    assert(fabs(mx - 100.0) < 0.001);

    printf("[test_telemetry]   tracker ok\n");
}

static void test_v3_roundtrip_and_safety(void) {
    printf("[test_telemetry] Testing v3 round-trip, truncated guard, and v2 compat...\n");

    char path[128];
    snprintf(path, sizeof(path), "/tmp/bc250_test_telemetry_%u", (unsigned int)getpid());
    unlink(path);
    setenv("BC250_STATS_PATH", path, 1);

    bc250_telemetry_close();
    assert(bc250_telemetry_init() == 0);

    bc250_telemetry_data_t snap;
    memset(&snap, 0, sizeof(snap));
    snap.pid = (uint32_t)getpid();
    snprintf(snap.process_name, sizeof(snap.process_name), "sunshine");
    snap.last_cpu_latency_ms = 3.25;
    snap.total_frame_latency_ms = 3.25;
    snap.ema_gpu_latency_ms = 3.10;
    snap.frame_deadline_ms = 16.67;
    snap.current_tier = 2;
    snprintf(snap.tier_name, sizeof(snap.tier_name), "x264 CPU");
    snap.total_frames = 240;
    snap.offload_frames = 240;
    snap.target_fps = 60.0;
    snap.measured_fps = 59.9;
    snap.target_bitrate = 10000000;
    snap.measured_bitrate_bps = 9850000;
    snap.last_encode_bytes = 20500;
    snap.current_qp = 24;
    snap.width = 1920;
    snap.height = 1080;
    snprintf(snap.codec_name, sizeof(snap.codec_name), "H.264");
    snprintf(snap.backend_name, sizeof(snap.backend_name), "x264");
    snap.p95_latency_ms = 4.50;
    snap.p99_latency_ms = 5.20;
    snap.max_latency_ms = 6.80;
    snap.intra_refresh_active = 1;

    bc250_telemetry_update(&snap);

    bc250_telemetry_data_t got;
    memset(&got, 0, sizeof(got));
    assert(bc250_telemetry_read(&got) == 0);
    assert(got.magic == BC250_TELEMETRY_MAGIC);
    assert(got.version == BC250_TELEMETRY_VERSION);
    assert(got.struct_size == sizeof(bc250_telemetry_data_t));
    assert((got.sequence & 1u) == 0);
    assert(got.width == 1920 && got.height == 1080);
    assert(strcmp(got.codec_name, "H.264") == 0);
    assert(strcmp(got.backend_name, "x264") == 0);
    assert(got.measured_bitrate_bps == 9850000);
    assert(got.last_encode_bytes == 20500);
    assert(fabs(got.p95_latency_ms - 4.50) < 0.001);
    assert(fabs(got.p99_latency_ms - 5.20) < 0.001);
    assert(fabs(got.max_latency_ms - 6.80) < 0.001);
    assert(got.intra_refresh_active == 1);
    assert(got.budget_utilization_pct > 10.0 && got.budget_utilization_pct < 30.0);
    assert(strstr(got.text_summary, "H.264/x264") != NULL);
    assert(strstr(got.text_summary, "1920x1080") != NULL);
    bc250_telemetry_close();

    /* Truncated file must fail cleanly instead of triggering SIGBUS */
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    assert(fd >= 0);
    const char tiny[10] = "123456789";
    assert(write(fd, tiny, sizeof(tiny)) == (ssize_t)sizeof(tiny));
    close(fd);
    assert(bc250_telemetry_read(&got) == -1);

    /* Legacy v2 file (truncated right before v3 width field) must still read cleanly */
    const size_t v2_size = offsetof(bc250_telemetry_data_t, width);
    bc250_telemetry_data_t v2_snap;
    memset(&v2_snap, 0, sizeof(v2_snap));
    v2_snap.magic = BC250_TELEMETRY_MAGIC;
    v2_snap.version = 2;
    v2_snap.struct_size = (uint32_t)v2_size;
    v2_snap.pid = 777;
    v2_snap.sequence = 4;
    v2_snap.total_frames = 42;
    snprintf(v2_snap.process_name, sizeof(v2_snap.process_name), "legacy-app");
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    assert(fd >= 0);
    assert(write(fd, &v2_snap, v2_size) == (ssize_t)v2_size);
    close(fd);

    memset(&got, 0xAA, sizeof(got));
    assert(bc250_telemetry_read(&got) == 0);
    assert(got.version == 2 && got.pid == 777 && got.total_frames == 42);
    assert(strcmp(got.process_name, "legacy-app") == 0);
    assert(got.width == 0 && got.height == 0 && got.codec_name[0] == '\0');

    unlink(path);
    unsetenv("BC250_STATS_PATH");
    printf("[test_telemetry]   v3 round-trip, truncated guard, and v2 compat ok\n");
}

static volatile int g_stop = 0;

static void *writer_thread(void *arg) {
    (void)arg;
    bc250_telemetry_data_t s;
    memset(&s, 0, sizeof(s));
    snprintf(s.process_name, sizeof(s.process_name), "stress");
    snprintf(s.codec_name, sizeof(s.codec_name), "HEVC");
    snprintf(s.backend_name, sizeof(s.backend_name), "x265");
    for (uint64_t i = 1; i <= 2000; i++) {
        s.total_frames = i;
        s.tier0_frames = i;
        s.width = 1920;
        s.height = 1080;
        bc250_telemetry_update(&s);
    }
    g_stop = 1;
    return NULL;
}

static void test_seqlock_concurrency(void) {
    printf("[test_telemetry] Testing concurrent seqlock reader/writer consistency...\n");

    char path[128];
    snprintf(path, sizeof(path), "/tmp/bc250_test_seqlock_%u", (unsigned int)getpid());
    unlink(path);
    setenv("BC250_STATS_PATH", path, 1);

    bc250_telemetry_close();
    assert(bc250_telemetry_init() == 0);
    g_stop = 0;

    pthread_t th;
    assert(pthread_create(&th, NULL, writer_thread, NULL) == 0);

    int reads = 0;
    while (!g_stop) {
        bc250_telemetry_data_t r;
        if (bc250_telemetry_read(&r) == 0) {
            assert((r.sequence & 1u) == 0);
            assert(r.total_frames == r.tier0_frames);
            assert(r.width == 1920 && r.height == 1080);
            reads++;
        }
    }
    pthread_join(th, NULL);
    bc250_telemetry_close();
    unlink(path);
    unsetenv("BC250_STATS_PATH");

    printf("[test_telemetry]   seqlock concurrency ok (%d consistent reads)\n", reads);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== BC-250 Telemetry v3 Unit Tests ===\n\n");
    test_latency_tracker();
    test_v3_roundtrip_and_safety();
    test_seqlock_concurrency();
    printf("\nALL TELEMETRY V3 UNIT TESTS PASSED!\n");
    return 0;
}
