/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * cpu_simd_me.c - Multi-threaded SSE2/AVX2 SIMD Motion Estimation for BC-250 Zen 2 CPU
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
#include <sched.h>
#include <pthread.h>
extern char *program_invocation_short_name;
#endif

#include "cpu_simd_me.h"

#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#ifdef _OPENMP
#include <omp.h>
#endif

#define STATIC_MB_THRESHOLD 512
#define EARLY_TERMINATION_COST 768

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
#define HAS_AVX2_KRNL 1
#include <immintrin.h>

__attribute__((target("avx2")))
static uint32_t cpu_simd_sad_16x16_avx2(const uint8_t *src, int src_stride,
                                        const uint8_t *ref, int ref_stride)
{
    __m256i acc0 = _mm256_setzero_si256();
    __m256i acc1 = _mm256_setzero_si256();
    for (int r = 0; r < 16; r += 4) {
        __m128i s0 = _mm_loadu_si128((const __m128i *)(src + r * src_stride));
        __m128i s1 = _mm_loadu_si128((const __m128i *)(src + (r + 1) * src_stride));
        __m128i rf0 = _mm_loadu_si128((const __m128i *)(ref + r * ref_stride));
        __m128i rf1 = _mm_loadu_si128((const __m128i *)(ref + (r + 1) * ref_stride));
        __m256i s_pair0 = _mm256_set_m128i(s1, s0);
        __m256i rf_pair0 = _mm256_set_m128i(rf1, rf0);
        acc0 = _mm256_add_epi64(acc0, _mm256_sad_epu8(s_pair0, rf_pair0));

        __m128i s2 = _mm_loadu_si128((const __m128i *)(src + (r + 2) * src_stride));
        __m128i s3 = _mm_loadu_si128((const __m128i *)(src + (r + 3) * src_stride));
        __m128i rf2 = _mm_loadu_si128((const __m128i *)(ref + (r + 2) * ref_stride));
        __m128i rf3 = _mm_loadu_si128((const __m128i *)(ref + (r + 3) * ref_stride));
        __m256i s_pair1 = _mm256_set_m128i(s3, s2);
        __m256i rf_pair1 = _mm256_set_m128i(rf3, rf2);
        acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(s_pair1, rf_pair1));
    }
    __m256i acc = _mm256_add_epi64(acc0, acc1);
    __m128i low128 = _mm256_castsi256_si128(acc);
    __m128i high128 = _mm256_extracti128_si256(acc, 1);
    __m128i sum128 = _mm_add_epi64(low128, high128);
    uint32_t a = (uint32_t)_mm_cvtsi128_si32(sum128);
    uint32_t b = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(sum128, 8));
    return a + b;
}

__attribute__((target("avx2")))
static uint32_t cpu_simd_hpel_sad_16x16_avx2(const uint8_t *src, int src_stride,
                                             const uint8_t *r0, const uint8_t *r1,
                                             int ref_stride)
{
    __m256i acc0 = _mm256_setzero_si256();
    __m256i acc1 = _mm256_setzero_si256();
    for (int r = 0; r < 16; r += 4) {
        __m128i s0 = _mm_loadu_si128((const __m128i *)(src + r * src_stride));
        __m128i s1 = _mm_loadu_si128((const __m128i *)(src + (r + 1) * src_stride));
        __m128i p00 = _mm_loadu_si128((const __m128i *)(r0 + r * ref_stride));
        __m128i p01 = _mm_loadu_si128((const __m128i *)(r0 + (r + 1) * ref_stride));
        __m128i p10 = _mm_loadu_si128((const __m128i *)(r1 + r * ref_stride));
        __m128i p11 = _mm_loadu_si128((const __m128i *)(r1 + (r + 1) * ref_stride));
        __m256i interp0 = _mm256_avg_epu8(_mm256_set_m128i(p01, p00),
                                          _mm256_set_m128i(p11, p10));
        acc0 = _mm256_add_epi64(acc0, _mm256_sad_epu8(_mm256_set_m128i(s1, s0), interp0));

        __m128i s2 = _mm_loadu_si128((const __m128i *)(src + (r + 2) * src_stride));
        __m128i s3 = _mm_loadu_si128((const __m128i *)(src + (r + 3) * src_stride));
        __m128i p02 = _mm_loadu_si128((const __m128i *)(r0 + (r + 2) * ref_stride));
        __m128i p03 = _mm_loadu_si128((const __m128i *)(r0 + (r + 3) * ref_stride));
        __m128i p12 = _mm_loadu_si128((const __m128i *)(r1 + (r + 2) * ref_stride));
        __m128i p13 = _mm_loadu_si128((const __m128i *)(r1 + (r + 3) * ref_stride));
        __m256i interp1 = _mm256_avg_epu8(_mm256_set_m128i(p03, p02),
                                          _mm256_set_m128i(p13, p12));
        acc1 = _mm256_add_epi64(acc1, _mm256_sad_epu8(_mm256_set_m128i(s3, s2), interp1));
    }
    __m256i acc = _mm256_add_epi64(acc0, acc1);
    __m128i sum128 = _mm_add_epi64(_mm256_castsi256_si128(acc),
                                   _mm256_extracti128_si256(acc, 1));
    uint32_t a = (uint32_t)_mm_cvtsi128_si32(sum128);
    uint32_t b = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(sum128, 8));
    return a + b;
}
#endif

#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
static uint32_t cpu_simd_sad_16x16_sse2(const uint8_t *src, int src_stride,
                                        const uint8_t *ref, int ref_stride)
{
    __m128i acc0 = _mm_setzero_si128();
    __m128i acc1 = _mm_setzero_si128();
    for (int r = 0; r < 16; r += 2) {
        __m128i s0 = _mm_loadu_si128((const __m128i *)(src + r * src_stride));
        __m128i r0 = _mm_loadu_si128((const __m128i *)(ref + r * ref_stride));
        __m128i s1 = _mm_loadu_si128((const __m128i *)(src + (r + 1) * src_stride));
        __m128i r1 = _mm_loadu_si128((const __m128i *)(ref + (r + 1) * ref_stride));
        acc0 = _mm_add_epi32(acc0, _mm_sad_epu8(s0, r0));
        acc1 = _mm_add_epi32(acc1, _mm_sad_epu8(s1, r1));
    }
    __m128i acc = _mm_add_epi32(acc0, acc1);
    uint32_t lo = (uint32_t)_mm_cvtsi128_si32(acc);
    uint32_t hi = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(acc, 8));
    return lo + hi;
}

static uint32_t cpu_simd_hpel_sad_16x16_sse2(const uint8_t *src, int src_stride,
                                             const uint8_t *r0, const uint8_t *r1,
                                             int ref_stride)
{
    __m128i acc0 = _mm_setzero_si128();
    __m128i acc1 = _mm_setzero_si128();
    for (int r = 0; r < 16; r += 2) {
        __m128i s0 = _mm_loadu_si128((const __m128i *)(src + r * src_stride));
        __m128i p00 = _mm_loadu_si128((const __m128i *)(r0 + r * ref_stride));
        __m128i p10 = _mm_loadu_si128((const __m128i *)(r1 + r * ref_stride));
        acc0 = _mm_add_epi32(acc0, _mm_sad_epu8(s0, _mm_avg_epu8(p00, p10)));

        __m128i s1 = _mm_loadu_si128((const __m128i *)(src + (r + 1) * src_stride));
        __m128i p01 = _mm_loadu_si128((const __m128i *)(r0 + (r + 1) * ref_stride));
        __m128i p11 = _mm_loadu_si128((const __m128i *)(r1 + (r + 1) * ref_stride));
        acc1 = _mm_add_epi32(acc1, _mm_sad_epu8(s1, _mm_avg_epu8(p01, p11)));
    }
    __m128i acc = _mm_add_epi32(acc0, acc1);
    uint32_t lo = (uint32_t)_mm_cvtsi128_si32(acc);
    uint32_t hi = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(acc, 8));
    return lo + hi;
}
#endif

#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static uint32_t cpu_simd_sad_16x16_scalar(const uint8_t *src, int src_stride,
                                          const uint8_t *ref, int ref_stride)
{
    uint32_t sad = 0;
    for (int r = 0; r < 16; r++) {
        const uint8_t *s = src + r * src_stride;
        const uint8_t *rf = ref + r * ref_stride;
        for (int c = 0; c < 16; c++) {
            int d = (int)s[c] - (int)rf[c];
            sad += (d < 0) ? -d : d;
        }
    }
    return sad;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static uint32_t cpu_simd_hpel_sad_16x16_scalar(const uint8_t *src, int src_stride,
                                               const uint8_t *r0, const uint8_t *r1,
                                               int ref_stride)
{
    uint32_t sad = 0;
    for (int r = 0; r < 16; r++) {
        const uint8_t *s = src + r * src_stride;
        const uint8_t *p0 = r0 + r * ref_stride;
        const uint8_t *p1 = r1 + r * ref_stride;
        for (int c = 0; c < 16; c++) {
            uint8_t interp = (uint8_t)(((uint32_t)p0[c] + (uint32_t)p1[c] + 1u) >> 1);
            int d = (int)s[c] - (int)interp;
            sad += (uint32_t)(d < 0 ? -d : d);
        }
    }
    return sad;
}

typedef uint32_t (*sad_16x16_fn_t)(const uint8_t *src, int src_stride,
                                   const uint8_t *ref, int ref_stride);
typedef uint32_t (*hpel_sad_16x16_fn_t)(const uint8_t *src, int src_stride,
                                        const uint8_t *r0, const uint8_t *r1,
                                        int ref_stride);

static sad_16x16_fn_t g_sad_fn = NULL;
static hpel_sad_16x16_fn_t g_hpel_sad_fn = NULL;

static inline sad_16x16_fn_t cpu_simd_get_sad_fn(void)
{
    sad_16x16_fn_t fn = __atomic_load_n(&g_sad_fn, __ATOMIC_RELAXED);
    if (fn) return fn;
#if defined(HAS_AVX2_KRNL)
    if (__builtin_cpu_supports("avx2")) {
        fn = cpu_simd_sad_16x16_avx2;
        __atomic_store_n(&g_sad_fn, fn, __ATOMIC_RELAXED);
        return fn;
    }
#endif
#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
    fn = cpu_simd_sad_16x16_sse2;
#else
    fn = cpu_simd_sad_16x16_scalar;
#endif
    __atomic_store_n(&g_sad_fn, fn, __ATOMIC_RELAXED);
    return fn;
}

static inline hpel_sad_16x16_fn_t cpu_simd_get_hpel_sad_fn(void)
{
    hpel_sad_16x16_fn_t fn = __atomic_load_n(&g_hpel_sad_fn, __ATOMIC_RELAXED);
    if (fn) return fn;
#if defined(HAS_AVX2_KRNL)
    if (__builtin_cpu_supports("avx2")) {
        fn = cpu_simd_hpel_sad_16x16_avx2;
        __atomic_store_n(&g_hpel_sad_fn, fn, __ATOMIC_RELAXED);
        return fn;
    }
#endif
#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
    fn = cpu_simd_hpel_sad_16x16_sse2;
#else
    fn = cpu_simd_hpel_sad_16x16_scalar;
#endif
    __atomic_store_n(&g_hpel_sad_fn, fn, __ATOMIC_RELAXED);
    return fn;
}

static bool me_parse_strict_long(const char *s, long min_val, long max_val, long *out)
{
    if (!s || !out) return false;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
    if (*s == '\0') return false;
    errno = 0;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s || errno != 0) return false;
    while (*end == ' ' || *end == '\t' || *end == '\n' || *end == '\r') end++;
    if (*end != '\0' || v < min_val || v > max_val) return false;
    *out = v;
    return true;
}

uint32_t cpu_simd_sad_16x16(const uint8_t *src, int src_stride,
                            const uint8_t *ref, int ref_stride)
{
    sad_16x16_fn_t fn = cpu_simd_get_sad_fn();
    return fn(src, src_stride, ref, ref_stride);
}

static int get_cmdline_threads(void)
{
#if defined(__linux__)
    static int cached_threads = -1;
    if (cached_threads != -1) return cached_threads;

    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) {
        cached_threads = 0;
        return 0;
    }

    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) {
        cached_threads = 0;
        return 0;
    }
    buf[n] = '\0';

    size_t pos = 0;
    while (pos < n) {
        const char *arg = buf + pos;
        size_t len = strlen(arg);

        if ((strcmp(arg, "-threads") == 0 || strcmp(arg, "--threads") == 0 ||
             strcmp(arg, "-slices") == 0 || strcmp(arg, "--slices") == 0) && (pos + len + 1 < n)) {
            const char *val = buf + pos + len + 1;
            long t = 0;
            if (me_parse_strict_long(val, 1, 16, &t)) {
                cached_threads = (int)t;
                return cached_threads;
            }
        } else if (strncmp(arg, "-threads=", 9) == 0 || strncmp(arg, "--threads=", 10) == 0) {
            const char *val = strchr(arg, '=') + 1;
            long t = 0;
            if (me_parse_strict_long(val, 1, 16, &t)) {
                cached_threads = (int)t;
                return cached_threads;
            }
        } else if (strncmp(arg, "-slices=", 8) == 0 || strncmp(arg, "--slices=", 9) == 0) {
            const char *val = strchr(arg, '=') + 1;
            long t = 0;
            if (me_parse_strict_long(val, 1, 16, &t)) {
                cached_threads = (int)t;
                return cached_threads;
            }
        }
        pos += len + 1;
    }
    cached_threads = 0;
#endif
    return 0;
}

void cpu_simd_me_config_init(cpu_simd_me_config_t *cfg, uint32_t width, uint32_t height)
{
    if (!cfg) return;
    cfg->width = width;
    cfg->height = height;
    cfg->width_in_mbs = (width + 15) / 16;
    cfg->height_in_mbs = (height + 15) / 16;
    cfg->num_threads = 4; /* Default to 4 worker threads for fast AVX2 SIMD ME */
    const char *env_threads = getenv("BC250_MAX_CPU_THREADS");
    if (!env_threads) env_threads = getenv("BC250_THREADS");
    if (!env_threads) env_threads = getenv("BC250_CPU_THREADS");
    if (env_threads && *env_threads) {
        long t = 0;
        if (me_parse_strict_long(env_threads, 1, 16, &t)) cfg->num_threads = (int)t;
    }
    int cmd_t = get_cmdline_threads();
    if (cmd_t > 0 && cmd_t <= 16) cfg->num_threads = cmd_t;
#if defined(__linux__)
    if (program_invocation_short_name) {
        if (strcmp(program_invocation_short_name, "sunshine") == 0 ||
            strcmp(program_invocation_short_name, "steam") == 0 ||
            strcmp(program_invocation_short_name, "streaming_client") == 0) {
            /* In live streaming, cap to 2 threads to guarantee game CPU headroom */
            if (!env_threads && cmd_t <= 0 && cfg->num_threads > 2) cfg->num_threads = 2;
        }
    }
#endif
    cfg->core_ids[0] = -1;
    cfg->core_ids[1] = -1;

    const char *env_cores = getenv("BC250_CPU_CORES");
    if (env_cores && *env_cores) {
        char buf[64];
        strncpy(buf, env_cores, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        char *saveptr = NULL;
        char *token = strtok_r(buf, ",", &saveptr);
        int idx = 0;
        while (token && idx < 2) {
            long c = 0;
            if (me_parse_strict_long(token, 0, 255, &c)) {
                cfg->core_ids[idx++] = (int)c;
            }
            token = strtok_r(NULL, ",", &saveptr);
        }
    }
}

static void cpu_simd_apply_thread_affinity(int thread_id, const cpu_simd_me_config_t *cfg)
{
#if defined(__linux__)
    if (!cfg) return;
    int target_core = -1;
    if (cfg->core_ids[0] >= 0) {
        if (thread_id == 0) {
            target_core = cfg->core_ids[0];
        } else if (thread_id == 1) {
            target_core = (cfg->core_ids[1] >= 0) ? cfg->core_ids[1] : cfg->core_ids[0];
        }
    }
    if (target_core >= 0) {
        cpu_set_t cpuset;
        CPU_ZERO(&cpuset);
        CPU_SET(target_core, &cpuset);
        pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    }
#else
    (void)thread_id;
    (void)cfg;
#endif
}

typedef struct {
    int x;
    int y;
} ivec2_t;

int cpu_simd_me_search_frame(const uint8_t *src_y, int src_pitch,
                             const uint8_t *ref_y, int ref_pitch,
                             uint32_t width, uint32_t height,
                             gpu_mv_t *out_mvs,
                             const cpu_simd_me_config_t *cfg)
{
    if (!src_y || !ref_y || !out_mvs || width == 0 || height == 0) return -1;

    uint32_t width_mbs = (width + 15) / 16;
    uint32_t height_mbs = (height + 15) / 16;
    uint32_t max_rad = cfg ? cfg->search_radius : 8;
    if (max_rad < 2) max_rad = 2;
    if (max_rad > 16) max_rad = 16;

    int threads = (cfg && cfg->num_threads > 0) ? cfg->num_threads : 4;
    int cmd_t = get_cmdline_threads();
    if (cmd_t > 0 && cmd_t <= 16) threads = cmd_t;
#if defined(__linux__)
    if (program_invocation_short_name &&
        (strcmp(program_invocation_short_name, "sunshine") == 0 ||
         strcmp(program_invocation_short_name, "steam") == 0 ||
         strcmp(program_invocation_short_name, "streaming_client") == 0)) {
        if (cmd_t <= 0 && threads > 2) threads = 2; /* Cap at 2 threads to guarantee game CPU headroom */
    }
#endif
    if (threads > 16) threads = 16;

    const ivec2_t search_pattern[8] = {
        { 0,  1}, { 0, -1}, { 1,  0}, {-1,  0},
        { 1,  1}, {-1, -1}, { 1, -1}, {-1,  1}
    };
    const uint32_t lambda_motion = 5;
    const int max_x = (int)width;
    const int max_y = (int)height;

    sad_16x16_fn_t sad_fn = cpu_simd_get_sad_fn();
    hpel_sad_16x16_fn_t hpel_sad_fn = cpu_simd_get_hpel_sad_fn();

#ifdef _OPENMP
#pragma omp parallel num_threads(threads) if(threads > 1)
    {
        cpu_simd_apply_thread_affinity(omp_get_thread_num(), cfg);
#pragma omp for schedule(static)
#else
    cpu_simd_apply_thread_affinity(0, cfg);
#endif
        for (int mby = 0; mby < (int)height_mbs; mby++) {
            for (int mbx = 0; mbx < (int)width_mbs; mbx++) {
            uint32_t mb_idx = (uint32_t)mby * width_mbs + (uint32_t)mbx;
            int px = mbx * 16;
            int py = mby * 16;

            /* Guard unpadded right/bottom edge macroblocks (e.g. 1920x1080 height=1080 < 1088) */
            if (px + 16 > max_x || py + 16 > max_y) {
                out_mvs[mb_idx].mvx = 0;
                out_mvs[mb_idx].mvy = 0;
                out_mvs[mb_idx].sad = 0;
                out_mvs[mb_idx]._pad = 0;
                continue;
            }

            const uint8_t *curr_mb = src_y + py * src_pitch + px;
            const uint8_t *ref_mb_zero = ref_y + py * ref_pitch + px;

            /* 1. Fast Zero-Motion Check (SAD at (0, 0)) */
            uint32_t zero_sad = sad_fn(curr_mb, src_pitch, ref_mb_zero, ref_pitch);

            /* Early exit if block is static (saves execution time on video/game content) */
            if (zero_sad <= STATIC_MB_THRESHOLD) {
                out_mvs[mb_idx].mvx = 0;
                out_mvs[mb_idx].mvy = 0;
                out_mvs[mb_idx].sad = zero_sad;
                out_mvs[mb_idx]._pad = 0;
                continue;
            }

            /* 2. Fast Spatial Predictor Check (Left neighbor MV)
             * In video and 3D gaming, camera panning and rigid body motion make neighbor MBs
             * share identical or near-identical MVs. Checking the spatial predictor early
             * allows ~75% of non-static MBs to terminate in <= 2 SAD checks. */
            ivec2_t best_mv = {0, 0};
            uint32_t best_cost = zero_sad;

            if (mbx > 0) {
                gpu_mv_t left_mv_raw = out_mvs[mb_idx - 1];
                ivec2_t left_mv = { (int)(left_mv_raw.mvx / 4), (int)(left_mv_raw.mvy / 4) };
                if (left_mv.x != 0 || left_mv.y != 0) {
                    if (abs(left_mv.x) <= (int)max_rad && abs(left_mv.y) <= (int)max_rad) {
                        int test_rx = px + left_mv.x;
                        int test_ry = py + left_mv.y;
                        if (test_rx >= 0 && test_rx + 16 <= max_x &&
                            test_ry >= 0 && test_ry + 16 <= max_y) {
                            const uint8_t *cand_ref = ref_y + test_ry * ref_pitch + test_rx;
                            uint32_t cand_sad = sad_fn(curr_mb, src_pitch, cand_ref, ref_pitch);
                            uint32_t cost = cand_sad + lambda_motion * (uint32_t)(abs(left_mv.x) + abs(left_mv.y));
                            if (cost < best_cost) {
                                best_cost = cost;
                                best_mv = left_mv;
                            }
                        }
                    }
                }
            }

            /* If spatial predictor found a low cost match, early exit immediately */
            if ((best_mv.x != 0 || best_mv.y != 0) && best_cost < EARLY_TERMINATION_COST) {
                out_mvs[mb_idx].mvx = best_mv.x * 4;
                out_mvs[mb_idx].mvy = best_mv.y * 4;
                out_mvs[mb_idx].sad = best_cost;
                out_mvs[mb_idx]._pad = 0;
                continue;
            }

            /* 3. Hierarchical Adaptive Diamond/Square Search */
            for (int step = (int)(max_rad / 2); step >= 1; step /= 2) {
                ivec2_t center = best_mv;
                for (int c = 0; c < 8; c++) {
                    int cand_x = center.x + search_pattern[c].x * step;
                    int cand_y = center.y + search_pattern[c].y * step;

                    if (abs(cand_x) > (int)max_rad || abs(cand_y) > (int)max_rad) continue;

                    int test_ref_x = px + cand_x;
                    int test_ref_y = py + cand_y;

                    /* Bounds check against macroblock-padded buffer edges */
                    if (test_ref_x < 0 || test_ref_x + 16 > max_x ||
                        test_ref_y < 0 || test_ref_y + 16 > max_y) {
                        continue;
                    }

                    const uint8_t *cand_ref = ref_y + test_ref_y * ref_pitch + test_ref_x;
                    uint32_t cand_sad = sad_fn(curr_mb, src_pitch, cand_ref, ref_pitch);
                    uint32_t cost = cand_sad + lambda_motion * (uint32_t)(abs(cand_x) + abs(cand_y));

                    if (cost < best_cost) {
                        best_cost = cost;
                        best_mv.x = cand_x;
                        best_mv.y = cand_y;
                    }
                }

                if (best_cost == 0) break;
            }

            int qx = best_mv.x * 4;
            int qy = best_mv.y * 4;
            if (best_cost > 128 && best_cost < 3000) {
                /* Half-pel refinement (2 quarter-pels offset) around best integer MV */
                int int_x = best_mv.x;
                int int_y = best_mv.y;
                int base_x = px + int_x;
                int base_y = py + int_y;
                if (base_x > 0 && base_x + 17 <= max_x && base_y > 0 && base_y + 17 <= max_y) {
                    const int hpel_off[4][2] = { {2, 0}, {-2, 0}, {0, 2}, {0, -2} };
                    int best_sub_x = 0;
                    int best_sub_y = 0;
                    uint32_t mv_cost = lambda_motion * (uint32_t)(abs(int_x) + abs(int_y));
                    uint32_t best_hpel_cost = best_cost;

                    const uint8_t *r0 = ref_y + base_y * ref_pitch + base_x;
                    for (int h = 0; h < 4; h++) {
                        int sx = hpel_off[h][0];
                        int sy = hpel_off[h][1];
                        int shift = (sx != 0) ? ((sx > 0) ? 1 : -1)
                                              : ((sy > 0) ? ref_pitch : -ref_pitch);
                        uint32_t sad = hpel_sad_fn(curr_mb, src_pitch, r0, r0 + shift, ref_pitch);
                        uint32_t hpel_cost = sad + mv_cost;
                        if (hpel_cost < best_hpel_cost) {
                            best_hpel_cost = hpel_cost;
                            best_sub_x = sx;
                            best_sub_y = sy;
                        }
                    }
                    qx += best_sub_x;
                    qy += best_sub_y;
                    best_cost = best_hpel_cost;
                }
            }

            /* Convert integer + half-pel motion vector to quarter-pel units */
            out_mvs[mb_idx].mvx = qx;
            out_mvs[mb_idx].mvy = qy;
            out_mvs[mb_idx].sad = best_cost;
            out_mvs[mb_idx]._pad = 0;
        }
    }
#ifdef _OPENMP
    }
#endif

    return 0;
}
