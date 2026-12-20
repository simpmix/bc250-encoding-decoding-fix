/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * encoder_x265.c - HEVC/H.265 through libx265. See encoder_x265.h.
 */
#include "encoder_x265.h"
#include "rate_control.h"

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#include <immintrin.h>

__attribute__((target("avx2"), unused))
static void unpack_p010_row_avx2(uint16_t *dst, const uint16_t *src, size_t n) {
    size_t c = 0;
    for (; c + 16 <= n; c += 16) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(src + c));
        _mm256_storeu_si256((__m256i *)(dst + c), _mm256_srli_epi16(v, 6));
    }
    for (; c < n; c++) {
        dst[c] = src[c] >> 6;
    }
}

__attribute__((target("sse2"), unused))
static void unpack_p010_row_sse2(uint16_t *dst, const uint16_t *src, size_t n) {
    size_t c = 0;
    for (; c + 8 <= n; c += 8) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src + c));
        _mm_storeu_si128((__m128i *)(dst + c), _mm_srli_epi16(v, 6));
    }
    for (; c < n; c++) {
        dst[c] = src[c] >> 6;
    }
}

__attribute__((target("avx2"), unused))
static void deinterleave_p010_row_avx2(uint16_t *dst_u, uint16_t *dst_v, const uint16_t *src_uv, size_t n) {
    size_t c = 0;
    const __m256i mask = _mm256_set1_epi32(0x0000FFFF);
    for (; c + 16 <= n; c += 16) {
        __m256i v0 = _mm256_srli_epi16(_mm256_loadu_si256((const __m256i *)(src_uv + 2 * c)), 6);
        __m256i v1 = _mm256_srli_epi16(_mm256_loadu_si256((const __m256i *)(src_uv + 2 * c + 16)), 6);
        __m256i u16 = _mm256_packs_epi32(_mm256_and_si256(v0, mask), _mm256_and_si256(v1, mask));
        __m256i v16 = _mm256_packs_epi32(_mm256_srli_epi32(v0, 16), _mm256_srli_epi32(v1, 16));
        u16 = _mm256_permute4x64_epi64(u16, 0xD8);
        v16 = _mm256_permute4x64_epi64(v16, 0xD8);
        _mm256_storeu_si256((__m256i *)(dst_u + c), u16);
        _mm256_storeu_si256((__m256i *)(dst_v + c), v16);
    }
    for (; c < n; c++) {
        dst_u[c] = src_uv[c * 2] >> 6;
        dst_v[c] = src_uv[c * 2 + 1] >> 6;
    }
}

__attribute__((target("avx2"), unused))
static void deinterleave_nv12_row_avx2(uint8_t *dst_u, uint8_t *dst_v, const uint8_t *src_uv, size_t n) {
    size_t c = 0;
    const __m256i mask = _mm256_set1_epi16(0x00FF);
    for (; c + 32 <= n; c += 32) {
        __m256i v0 = _mm256_loadu_si256((const __m256i *)(src_uv + 2 * c));
        __m256i v1 = _mm256_loadu_si256((const __m256i *)(src_uv + 2 * c + 32));
        __m256i u8 = _mm256_packus_epi16(_mm256_and_si256(v0, mask), _mm256_and_si256(v1, mask));
        __m256i v8 = _mm256_packus_epi16(_mm256_srli_epi16(v0, 8), _mm256_srli_epi16(v1, 8));
        u8 = _mm256_permute4x64_epi64(u8, 0xD8);
        v8 = _mm256_permute4x64_epi64(v8, 0xD8);
        _mm256_storeu_si256((__m256i *)(dst_u + c), u8);
        _mm256_storeu_si256((__m256i *)(dst_v + c), v8);
    }
    for (; c < n; c++) {
        dst_u[c] = src_uv[c * 2];
        dst_v[c] = src_uv[c * 2 + 1];
    }
}

__attribute__((target("sse2"), unused))
static void deinterleave_p010_row_sse2(uint16_t *dst_u, uint16_t *dst_v, const uint16_t *src_uv, size_t n) {
    size_t c = 0;
    const __m128i mask = _mm_set1_epi32(0x0000FFFF);
    for (; c + 8 <= n; c += 8) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(src_uv + 2 * c));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(src_uv + 2 * c + 8));
        v0 = _mm_srli_epi16(v0, 6);
        v1 = _mm_srli_epi16(v1, 6);
        __m128i u32_0 = _mm_and_si128(v0, mask);
        __m128i u32_1 = _mm_and_si128(v1, mask);
        __m128i v32_0 = _mm_srli_epi32(v0, 16);
        __m128i v32_1 = _mm_srli_epi32(v1, 16);
        __m128i u16 = _mm_packs_epi32(u32_0, u32_1);
        __m128i v16 = _mm_packs_epi32(v32_0, v32_1);
        _mm_storeu_si128((__m128i *)(dst_u + c), u16);
        _mm_storeu_si128((__m128i *)(dst_v + c), v16);
    }
    for (; c + 4 <= n; c += 4) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src_uv + 2 * c));
        v = _mm_srli_epi16(v, 6);
        __m128i u32 = _mm_and_si128(v, mask);
        __m128i v32 = _mm_srli_epi32(v, 16);
        __m128i u16 = _mm_packs_epi32(u32, u32);
        __m128i v16 = _mm_packs_epi32(v32, v32);
        _mm_storel_epi64((__m128i *)(dst_u + c), u16);
        _mm_storel_epi64((__m128i *)(dst_v + c), v16);
    }
    for (; c < n; c++) {
        dst_u[c] = src_uv[c * 2] >> 6;
        dst_v[c] = src_uv[c * 2 + 1] >> 6;
    }
}

__attribute__((target("sse2"), unused))
static void deinterleave_nv12_row_sse2(uint8_t *dst_u, uint8_t *dst_v, const uint8_t *src_uv, size_t n) {
    size_t c = 0;
    const __m128i mask = _mm_set1_epi16(0x00FF);
    for (; c + 16 <= n; c += 16) {
        __m128i v0 = _mm_loadu_si128((const __m128i *)(src_uv + 2 * c));
        __m128i v1 = _mm_loadu_si128((const __m128i *)(src_uv + 2 * c + 16));
        __m128i u16_0 = _mm_and_si128(v0, mask);
        __m128i u16_1 = _mm_and_si128(v1, mask);
        __m128i v16_0 = _mm_srli_epi16(v0, 8);
        __m128i v16_1 = _mm_srli_epi16(v1, 8);
        __m128i u8 = _mm_packus_epi16(u16_0, u16_1);
        __m128i v8 = _mm_packus_epi16(v16_0, v16_1);
        _mm_storeu_si128((__m128i *)(dst_u + c), u8);
        _mm_storeu_si128((__m128i *)(dst_v + c), v8);
    }
    for (; c + 8 <= n; c += 8) {
        __m128i v = _mm_loadu_si128((const __m128i *)(src_uv + 2 * c));
        __m128i u16 = _mm_and_si128(v, mask);
        __m128i v16 = _mm_srli_epi16(v, 8);
        __m128i u8 = _mm_packus_epi16(u16, u16);
        __m128i v8 = _mm_packus_epi16(v16, v16);
        _mm_storel_epi64((__m128i *)(dst_u + c), u8);
        _mm_storel_epi64((__m128i *)(dst_v + c), v8);
    }
    for (; c < n; c++) {
        dst_u[c] = src_uv[c * 2];
        dst_v[c] = src_uv[c * 2 + 1];
    }
}
#endif

void hevc_x265_deinterleave_nv12_row(uint8_t *dst_u, uint8_t *dst_v,
                                     const uint8_t *src_uv, size_t count) {
    if (!dst_u || !dst_v || !src_uv || count == 0) return;
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    if (__builtin_cpu_supports("avx2")) {
        deinterleave_nv12_row_avx2(dst_u, dst_v, src_uv, count);
        return;
    }
    if (__builtin_cpu_supports("sse2")) {
        deinterleave_nv12_row_sse2(dst_u, dst_v, src_uv, count);
        return;
    }
#endif
    for (size_t c = 0; c < count; c++) {
        dst_u[c] = src_uv[c * 2];
        dst_v[c] = src_uv[c * 2 + 1];
    }
}

void hevc_x265_deinterleave_p010_row(uint16_t *dst_u, uint16_t *dst_v,
                                     const uint16_t *src_uv, size_t count) {
    if (!dst_u || !dst_v || !src_uv || count == 0) return;
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    if (__builtin_cpu_supports("avx2")) {
        deinterleave_p010_row_avx2(dst_u, dst_v, src_uv, count);
        return;
    }
    if (__builtin_cpu_supports("sse2")) {
        deinterleave_p010_row_sse2(dst_u, dst_v, src_uv, count);
        return;
    }
#endif
    for (size_t c = 0; c < count; c++) {
        dst_u[c] = src_uv[c * 2] >> 6;
        dst_v[c] = src_uv[c * 2 + 1] >> 6;
    }
}

#if defined(__linux__)
extern char *program_invocation_short_name;
#endif

static const char *const x265_presets[] = {
    "ultrafast", "superfast", "veryfast", "faster", "fast",
    "medium", "slow", "slower", "veryslow", "placebo", NULL
};

static const char *get_cmdline_preset(void)
{
#if defined(__linux__)
    static char cached_preset[32] = {0};
    static bool checked = false;
    if (checked) return cached_preset[0] ? cached_preset : NULL;
    checked = true;

    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) return NULL;

    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return NULL;
    buf[n] = '\0';

    size_t pos = 0;
    while (pos < n) {
        const char *arg = buf + pos;
        size_t len = strlen(arg);

        if ((strcmp(arg, "-preset") == 0 || strcmp(arg, "--preset") == 0) && (pos + len + 1 < n)) {
            const char *val = buf + pos + len + 1;
            for (int i = 0; x265_presets[i]; i++) {
                if (strcmp(val, x265_presets[i]) == 0) {
                    strncpy(cached_preset, val, sizeof(cached_preset) - 1);
                    return cached_preset;
                }
            }
        } else if (strncmp(arg, "-preset=", 8) == 0 || strncmp(arg, "--preset=", 9) == 0) {
            const char *val = strchr(arg, '=') + 1;
            for (int i = 0; x265_presets[i]; i++) {
                if (strcmp(val, x265_presets[i]) == 0) {
                    strncpy(cached_preset, val, sizeof(cached_preset) - 1);
                    return cached_preset;
                }
            }
        }
        pos += len + 1;
    }
#endif
    return NULL;
}

const char *hevc_x265_preset_for(const hevc_x265_config_t *cfg)
{
    const char *env = getenv("BC250_X265_PRESET");
    if (!env || !*env) env = getenv("BC250_HEVC_PRESET");
    if (!env || !*env) env = getenv("BC250_PRESET");
    if (!env || !*env) env = getenv("X265_PRESET");
    if (env && *env) return env;

    const char *cmd_preset = get_cmdline_preset();
    if (cmd_preset && *cmd_preset) return cmd_preset;

    if (cfg->live) {
        if (cfg->quality_level > 0 && cfg->quality_level <= 2) {
            return "superfast";
        }
        return "ultrafast";
    }

    const double rate = (double)cfg->width * cfg->height * (cfg->fps ? cfg->fps : 30);
    const double p1080 = 1920.0 * 1080.0;
    int i = rate <= p1080 * 31 ? 2 : (rate <= p1080 * 61 ? 1 : 0);

    const uint32_t q = cfg->quality_level ? cfg->quality_level : 4;
    if (q <= 2) i++;
    else if (q >= 6) i = 0;
    else if (q == 5) i--;
    if (i < 0) i = 0;
    if (i > 3) i = 3;
    return x265_presets[i];
}

#ifdef BC250_HAVE_X265
#include <dlfcn.h>
#include <pthread.h>
#include <x265.h>

static bool x265_parse_env_long(const char *name, long min_val, long max_val, long *out)
{
    const char *env = getenv(name);
    if (!env || !*env) return false;
    char *end = NULL;
    errno = 0;
    long v = strtol(env, &end, 10);
    if (errno != 0 || end == env || *end != '\0' || v < min_val || v > max_val)
        return false;
    *out = v;
    return true;
}

static bool x265_parse_env_float(const char *name, float min_val, float max_val, float *out)
{
    const char *env = getenv(name);
    if (!env || !*env) return false;
    char *end = NULL;
    errno = 0;
    double v = strtod(env, &end);
    if (errno != 0 || end == env || *end != '\0' || !isfinite(v) || v < (double)min_val || v > (double)max_val)
        return false;
    *out = (float)v;
    return true;
}

static bool is_steam_caller(void)
{
#if defined(__linux__)
    if (!program_invocation_short_name) return false;
    return (strcmp(program_invocation_short_name, "steam") == 0 ||
            strcmp(program_invocation_short_name, "streaming_client") == 0 ||
            strcmp(program_invocation_short_name, "steamwebhelper") == 0 ||
            strcmp(program_invocation_short_name, "gamescope") == 0 ||
            strstr(program_invocation_short_name, "steam") != NULL ||
            strstr(program_invocation_short_name, "gamescope") != NULL);
#else
    return false;
#endif
}

typedef struct {
    void *handle;
    const int *max_bit_depth;
    const x265_api *(*api_get)(int bitDepth);
    int (*param_default_preset)(x265_param *param, const char *preset, const char *tune);
    int (*param_apply_profile)(x265_param *param, const char *profile);
    int (*param_parse)(x265_param *param, const char *name, const char *value);
    x265_encoder *(*encoder_open)(x265_param *param);
    int (*encoder_reconfig)(x265_encoder *encoder, x265_param *param);
    void (*picture_init)(x265_param *param, x265_picture *pic);
    int (*encoder_encode)(x265_encoder *encoder, x265_nal **pp_nal, uint32_t *pi_nal, x265_picture *pic_in, x265_picture *pic_out);
    void (*encoder_close)(x265_encoder *encoder);
} x265_ops_t;

static pthread_once_t x265_once = PTHREAD_ONCE_INIT;
static x265_ops_t x265_ops;
static bool x265_available = false;

static const char *const x265_candidates[] = {
    "libx265.so",
    "libx265.so.215",
    "libx265.so.212",
    "libx265.so.209",
    "libx265.so.200",
    "libx265.so.199",
    "libx265.so.192",
    "libx265.so.188",
    "libx265.so.179",
    "libx265.so.176",
    "libx265.so.160",
    "libx265.so.151",
    "libx265.so.146",
    "libx265.so.130",
    NULL
};

static void load_x265_ops(void)
{
    void *h = NULL;
    for (int i = 0; x265_candidates[i]; i++) {
        h = dlopen(x265_candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (h) break;
    }
    if (!h) {
        char buf[64];
        for (int ver = 230; ver >= 130; ver--) {
            snprintf(buf, sizeof(buf), "libx265.so.%d", ver);
            h = dlopen(buf, RTLD_NOW | RTLD_LOCAL);
            if (h) break;
        }
    }
    if (!h) {
        static const char *const search_paths[] = {
            "/usr/local/lib64/libx265.so",
            "/usr/local/lib/libx265.so",
            "/usr/lib64/libx265.so",
            "/usr/lib/x86_64-linux-gnu/libx265.so",
            "/usr/lib/libx265.so",
            "/usr/lib32/libx265.so",
            "/usr/lib/i386-linux-gnu/libx265.so",
            NULL
        };
        for (int i = 0; search_paths[i]; i++) {
            h = dlopen(search_paths[i], RTLD_NOW | RTLD_LOCAL);
            if (h) break;
        }
    }
    if (!h) {
        fprintf(stderr, "[bc250-x265] libx265 shared library not found via dlopen\n");
        return;
    }

    /* 1. Try resolving through x265_api_get / x265_api_get_### */
    const x265_api *(*p_x265_api_get)(int) = (const x265_api *(*)(int))dlsym(h, "x265_api_get");
#ifdef X265_BUILD
    if (!p_x265_api_get) {
        char sym[64];
        snprintf(sym, sizeof(sym), "x265_api_get_%d", X265_BUILD);
        p_x265_api_get = (const x265_api *(*)(int))dlsym(h, sym);
    }
#endif
    if (!p_x265_api_get) {
        char sym[64];
        for (int b = 230; b >= 130; b--) {
            snprintf(sym, sizeof(sym), "x265_api_get_%d", b);
            p_x265_api_get = (const x265_api *(*)(int))dlsym(h, sym);
            if (p_x265_api_get) break;
        }
    }
    if (p_x265_api_get) {
        x265_ops.api_get = p_x265_api_get;
        const x265_api *api = p_x265_api_get(0);
        if (api) {
            x265_ops.param_default_preset = api->param_default_preset;
            x265_ops.param_apply_profile = api->param_apply_profile;
            x265_ops.param_parse = api->param_parse;
            x265_ops.encoder_open = api->encoder_open;
            x265_ops.encoder_reconfig = api->encoder_reconfig;
            x265_ops.picture_init = api->picture_init;
            x265_ops.encoder_encode = api->encoder_encode;
            x265_ops.encoder_close = api->encoder_close;
        }
    }

    /* 2. For any symbols not retrieved via x265_api_get, resolve individually */
    if (!x265_ops.param_default_preset)
        x265_ops.param_default_preset = (int (*)(x265_param *, const char *, const char *))dlsym(h, "x265_param_default_preset");
    if (!x265_ops.param_apply_profile)
        x265_ops.param_apply_profile = (int (*)(x265_param *, const char *))dlsym(h, "x265_param_apply_profile");
    if (!x265_ops.param_parse)
        x265_ops.param_parse = (int (*)(x265_param *, const char *, const char *))dlsym(h, "x265_param_parse");
    if (!x265_ops.encoder_reconfig)
        x265_ops.encoder_reconfig = (int (*)(x265_encoder *, x265_param *))dlsym(h, "x265_encoder_reconfig");
    if (!x265_ops.picture_init)
        x265_ops.picture_init = (void (*)(x265_param *, x265_picture *))dlsym(h, "x265_picture_init");
    if (!x265_ops.encoder_encode)
        x265_ops.encoder_encode = (int (*)(x265_encoder *, x265_nal **, uint32_t *, x265_picture *, x265_picture *))dlsym(h, "x265_encoder_encode");
    if (!x265_ops.encoder_close)
        x265_ops.encoder_close = (void (*)(x265_encoder *))dlsym(h, "x265_encoder_close");

    if (!x265_ops.encoder_open) {
        x265_ops.encoder_open = (x265_encoder *(*)(x265_param *))dlsym(h, "x265_encoder_open");
#ifdef X265_BUILD
        if (!x265_ops.encoder_open) {
            char sym[64];
            snprintf(sym, sizeof(sym), "x265_encoder_open_%d", X265_BUILD);
            x265_ops.encoder_open = (x265_encoder *(*)(x265_param *))dlsym(h, sym);
        }
#endif
        if (!x265_ops.encoder_open) {
            char sym[64];
            for (int b = 230; b >= 130; b--) {
                snprintf(sym, sizeof(sym), "x265_encoder_open_%d", b);
                x265_ops.encoder_open = (x265_encoder *(*)(x265_param *))dlsym(h, sym);
                if (x265_ops.encoder_open) break;
            }
        }
    }

    if (!x265_ops.param_default_preset ||
        !x265_ops.param_apply_profile ||
        !x265_ops.encoder_open ||
        !x265_ops.encoder_reconfig ||
        !x265_ops.picture_init ||
        !x265_ops.encoder_encode ||
        !x265_ops.encoder_close) {
        fprintf(stderr, "[bc250-x265] Failed to resolve required symbols from libx265\n");
        dlclose(h);
        memset(&x265_ops, 0, sizeof(x265_ops));
        return;
    }

    x265_ops.max_bit_depth = (const int *)dlsym(h, "x265_max_bit_depth");
    x265_ops.handle = h;
    x265_available = true;
    fprintf(stderr, "[bc250-x265] Successfully loaded libx265 via runtime dlopen (max bit depth: %d)\n",
            x265_ops.max_bit_depth ? *x265_ops.max_bit_depth : 0);
}

bool hevc_x265_supports_10bit(void)
{
    pthread_once(&x265_once, load_x265_ops);
    if (!x265_available) return false;
    if (!x265_ops.max_bit_depth || *x265_ops.max_bit_depth < 10) return false;
    if (x265_ops.api_get) {
        const x265_api *api = x265_ops.api_get(10);
        if (!api) return false;
#if defined(X265_MAJOR_VERSION)
        if (api->api_major_version != X265_MAJOR_VERSION) return false;
#endif
        if (api->sizeof_param != sizeof(x265_param) || api->sizeof_picture != sizeof(x265_picture)) return false;
        return true;
    }
    return false;
}

struct hevc_x265 {
    x265_encoder *h;
    const x265_api *api;
    x265_param param;
    hevc_x265_config_t applied;
    const char *preset;
    int threads;
    char pools_buf[16];
    int64_t pts;
    uint8_t *i420_y;
    size_t i420_y_cap;
    uint8_t *i420_u;
    uint8_t *i420_v;
    size_t i420_cap;
};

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
            int t = atoi(val);
            if (t >= 1 && t <= 64) {
                cached_threads = t;
                return cached_threads;
            }
        } else if (strncmp(arg, "-threads=", 9) == 0 || strncmp(arg, "--threads=", 10) == 0) {
            const char *val = strchr(arg, '=') + 1;
            int t = atoi(val);
            if (t >= 1 && t <= 64) {
                cached_threads = t;
                return cached_threads;
            }
        } else if (strncmp(arg, "-slices=", 8) == 0 || strncmp(arg, "--slices=", 9) == 0) {
            const char *val = strchr(arg, '=') + 1;
            int t = atoi(val);
            if (t >= 1 && t <= 64) {
                cached_threads = t;
                return cached_threads;
            }
        }
        pos += len + 1;
    }
    cached_threads = 0;
#endif
    return 0;
}

static int threads_for(const hevc_x265_config_t *cfg)
{
    long t = 0;
    if (x265_parse_env_long("BC250_X265_THREADS", 0, 64, &t)) return (int)t;
    if (x265_parse_env_long("BC250_HEVC_THREADS", 0, 64, &t)) return (int)t;
    if (x265_parse_env_long("BC250_THREADS", 0, 64, &t)) return (int)t;
    if (x265_parse_env_long("BC250_MAX_CPU_THREADS", 0, 64, &t)) return (int)t;
    int cmd_t = get_cmdline_threads();
    if (cmd_t > 0 && cmd_t <= 64) return cmd_t;
    (void)cfg;
    return 4;
}

int hevc_x265_get_threads(const hevc_x265_t *x)
{
    return x ? x->threads : 0;
}

static void set_rate(x265_param *p, const hevc_x265_config_t *cfg)
{
    p->rc.vbvMaxBitrate = 0;
    p->rc.vbvBufferSize = 0;
    p->rc.bStrictCbr = 0;
    p->bEmitHRDSEI = 0;

    if (cfg->rc_mode == RC_CQP) {
        p->rc.rateControlMode = X265_RC_CQP;
        p->rc.qp = cfg->qp > 0 && cfg->qp <= 51 ? cfg->qp : 26;
        return;
    }
    if (cfg->crf > 0) {
        p->rc.rateControlMode = X265_RC_CRF;
        float crf_val = (float)(cfg->crf > 51 ? 51 : cfg->crf);
        x265_parse_env_float("BC250_X265_CRF", 0.0f, 51.0f, &crf_val);
        p->rc.rfConstant = (double)crf_val;
        return;
    }

    p->rc.rateControlMode = X265_RC_ABR;
    p->rc.bitrate = cfg->bitrate ? (int)(cfg->bitrate / 1000) : 5000;
    if (cfg->rc_mode == RC_LOW_LATENCY) {
        p->rc.vbvMaxBitrate = p->rc.bitrate;
        int fps = cfg->fps ? (int)cfg->fps : 30;
        p->rc.vbvBufferSize = p->rc.bitrate / fps > 0 ? p->rc.bitrate / fps : 1;
    } else if (cfg->rc_mode == RC_CBR) {
        p->rc.vbvMaxBitrate = p->rc.bitrate;
        p->rc.vbvBufferSize = p->rc.bitrate;
    } else {
        p->rc.vbvMaxBitrate = p->rc.bitrate * 3 / 2;
        p->rc.vbvBufferSize = p->rc.bitrate;
    }
    if (cfg->cbr_intent && cfg->rc_mode != RC_VBR) {
        p->rc.bStrictCbr = 1;
        p->bEmitHRDSEI = 1;
    }
}

static int open_encoder(hevc_x265_t *x, const hevc_x265_config_t *cfg)
{
    if (cfg->ten_bit && !hevc_x265_supports_10bit()) {
        fprintf(stderr, "[bc250-x265] libx265 does not support compatible 10-bit encoding (max bit depth: %d)\n",
                x265_ops.max_bit_depth ? *x265_ops.max_bit_depth : 0);
        return -1;
    }

    if (x->h) {
        if (x->api && x->api->encoder_close) {
            x->api->encoder_close(x->h);
        } else if (x265_ops.encoder_close) {
            x265_ops.encoder_close(x->h);
        }
        x->h = NULL;
    }

    x->api = NULL;
    if (x265_ops.api_get) {
        if (cfg->ten_bit) {
            x->api = x265_ops.api_get(10);
            if (!x->api || x->api->sizeof_param != sizeof(x265_param) || x->api->sizeof_picture != sizeof(x265_picture)) {
                fprintf(stderr, "[bc250-x265] libx265 does not support compatible 10-bit encoding\n");
                x->api = NULL;
                return -1;
            }
        } else {
            x->api = x265_ops.api_get(0);
        }
    }

    int (*fn_param_default_preset)(x265_param *, const char *, const char *) =
        (x->api && x->api->param_default_preset) ? x->api->param_default_preset : x265_ops.param_default_preset;
    int (*fn_param_apply_profile)(x265_param *, const char *) =
        (x->api && x->api->param_apply_profile) ? x->api->param_apply_profile : x265_ops.param_apply_profile;
    x265_encoder *(*fn_encoder_open)(x265_param *) =
        (x->api && x->api->encoder_open) ? x->api->encoder_open : x265_ops.encoder_open;

    x->preset = hevc_x265_preset_for(cfg);
    x->threads = threads_for(cfg);

    const char *tune = "zerolatency";
    const char *env_tune = getenv("BC250_X265_TUNE");
    if (env_tune && *env_tune) {
        tune = env_tune;
    } else if (!cfg->live) {
        const char *env_offline_tune = getenv("BC250_X265_OFFLINE_TUNE");
        if (env_offline_tune && *env_offline_tune) tune = env_offline_tune;
    }
    if (fn_param_default_preset(&x->param, x->preset, tune) < 0) {
        fprintf(stderr, "[bc250-x265] unknown preset '%s'\n", x->preset);
        return -1;
    }

    x->param.logLevel = X265_LOG_ERROR;
    x->param.sourceWidth = (int)cfg->width;
    x->param.sourceHeight = (int)cfg->height;
    x->param.internalCsp = X265_CSP_I420;
    x->param.internalBitDepth = cfg->ten_bit ? 10 : 8;
    x->param.fpsNum = cfg->fps ? cfg->fps : 30;
    x->param.fpsDenom = 1;
    x->param.frameNumThreads = 1; /* Frame-synchronous zero-latency contract: no frame-level queuing */
    x->param.bFrameAdaptive = 0;
    x->param.rc.cuTree = 0;
    x->param.lookaheadDepth = 0;
    x->param.keyframeMax = cfg->gop ? (int)cfg->gop : (int)x->param.fpsNum;
    x->param.bRepeatHeaders = 1;
    x->param.bAnnexB = 1;
    if (x->threads > 0) {
        int (*fn_param_parse)(x265_param *, const char *, const char *) =
            (x->api && x->api->param_parse) ? x->api->param_parse : x265_ops.param_parse;
        snprintf(x->pools_buf, sizeof(x->pools_buf), "%d", x->threads);
        if (fn_param_parse) {
            fn_param_parse(&x->param, "pools", x->pools_buf);
        }
    }

    if (cfg->live) {
        x->param.bframes = 0;
        x->param.bEnableWavefront = is_steam_caller() ? 0 : 1;
    } else {
        x->param.bEnableWavefront = 1;
        long bf = 0;
        if (x265_parse_env_long("BC250_BFRAMES", 0, 16, &bf)) {
            x->param.bframes = (int)bf;
        } else {
            x->param.bframes = 0; /* Zero-latency single-frame contract for VA-API */
        }
    }
    x->param.bIntraRefresh = (cfg->intra_refresh && x->param.bframes == 0) ? 1 : 0;

    if (cfg->vui_present) {
        x->param.vui.bEnableVideoSignalTypePresentFlag = 1;
        x->param.vui.videoFormat = 5; /* unspecified */
        x->param.vui.bEnableVideoFullRangeFlag = cfg->vui_full_range ? 1 : 0;
        if (cfg->color_primaries || cfg->transfer_characteristics || cfg->matrix_coefficients) {
            x->param.vui.bEnableColorDescriptionPresentFlag = 1;
            x->param.vui.colorPrimaries = cfg->color_primaries ? cfg->color_primaries : 2;
            x->param.vui.transferCharacteristics = cfg->transfer_characteristics ? cfg->transfer_characteristics : 2;
            x->param.vui.matrixCoeffs = cfg->matrix_coefficients ? cfg->matrix_coefficients : 2;
        }
    }

    set_rate(&x->param, cfg);

    if (cfg->ten_bit) {
        fn_param_apply_profile(&x->param, "main10");
    } else {
        fn_param_apply_profile(&x->param, "main");
    }

    x->h = fn_encoder_open(&x->param);
    if (!x->h) {
        fprintf(stderr, "[bc250-x265] x265_encoder_open failed (%ux%u, %s, %s)\n",
                cfg->width, cfg->height, x->preset, cfg->ten_bit ? "10-bit" : "8-bit");
        return -1;
    }

    x->applied = *cfg;
    x->pts = 0;
    return 0;
}

hevc_x265_t *hevc_x265_create(void)
{
    pthread_once(&x265_once, load_x265_ops);
    if (!x265_available) return NULL;
    hevc_x265_t *x = calloc(1, sizeof(*x));
    return x;
}

static bool same_structure(const hevc_x265_config_t *a, const hevc_x265_config_t *b)
{
    return a->width == b->width && a->height == b->height && a->fps == b->fps
        && a->gop == b->gop && a->quality_level == b->quality_level
        && a->ten_bit == b->ten_bit && a->live == b->live
        && a->intra_refresh == b->intra_refresh
        && a->vui_present == b->vui_present
        && a->vui_full_range == b->vui_full_range
        && a->color_primaries == b->color_primaries
        && a->transfer_characteristics == b->transfer_characteristics
        && a->matrix_coefficients == b->matrix_coefficients
        && (a->rc_mode == RC_CQP) == (b->rc_mode == RC_CQP)
        && (a->crf > 0) == (b->crf > 0);
}

static bool same_rate(const hevc_x265_config_t *a, const hevc_x265_config_t *b)
{
    return a->rc_mode == b->rc_mode && a->bitrate == b->bitrate && a->qp == b->qp
        && a->crf == b->crf && a->cbr_intent == b->cbr_intent;
}

int hevc_x265_encode(hevc_x265_t *x, const hevc_x265_config_t *cfg,
                     const uint8_t *y, int y_stride,
                     const uint8_t *uv, int uv_stride,
                     bool force_idr, int frame_qp,
                     uint8_t *out, size_t out_cap)
{
    if (!x || !cfg || !y || !uv || !out || out_cap == 0) return -1;

    int (*fn_encoder_reconfig)(x265_encoder *, x265_param *) =
        (x->api && x->api->encoder_reconfig) ? x->api->encoder_reconfig : x265_ops.encoder_reconfig;
    void (*fn_picture_init)(x265_param *, x265_picture *) =
        (x->api && x->api->picture_init) ? x->api->picture_init : x265_ops.picture_init;
    int (*fn_encoder_encode)(x265_encoder *, x265_nal **, uint32_t *, x265_picture *, x265_picture *) =
        (x->api && x->api->encoder_encode) ? x->api->encoder_encode : x265_ops.encoder_encode;

    if (!x->h || !same_structure(cfg, &x->applied)) {
        if (open_encoder(x, cfg) < 0) return -1;
    } else if (!same_rate(cfg, &x->applied)) {
        set_rate(&x->param, cfg);
        if (fn_encoder_reconfig(x->h, &x->param) < 0) {
            if (open_encoder(x, cfg) < 0) return -1;
        }
        x->applied = *cfg;
    }

    /* Prepare planar I420 chroma buffers from interleaved UV */
    size_t plane_w = cfg->width / 2;
    size_t plane_h = cfg->height / 2;
    size_t bytes_per_sample = cfg->ten_bit ? 2 : 1;
    size_t plane_sz = plane_w * plane_h * bytes_per_sample;

    if (plane_sz > x->i420_cap) {
        free(x->i420_u);
        free(x->i420_v);
        x->i420_u = malloc(plane_sz);
        x->i420_v = malloc(plane_sz);
        if (!x->i420_u || !x->i420_v) {
            free(x->i420_u);
            free(x->i420_v);
            x->i420_u = NULL;
            x->i420_v = NULL;
            x->i420_cap = 0;
            return -1;
        }
        x->i420_cap = plane_sz;
    }

    if (!cfg->ten_bit) {
        for (size_t r = 0; r < plane_h; r++) {
            const uint8_t *src_uv_row = uv + r * (size_t)uv_stride;
            uint8_t *dst_u_row = x->i420_u + r * plane_w;
            uint8_t *dst_v_row = x->i420_v + r * plane_w;
            hevc_x265_deinterleave_nv12_row(dst_u_row, dst_v_row, src_uv_row, plane_w);
        }
    } else {
        for (size_t r = 0; r < plane_h; r++) {
            const uint16_t *src_uv_row = (const uint16_t *)(uv + r * (size_t)uv_stride);
            uint16_t *dst_u_row = (uint16_t *)(x->i420_u + r * plane_w * 2);
            uint16_t *dst_v_row = (uint16_t *)(x->i420_v + r * plane_w * 2);
            hevc_x265_deinterleave_p010_row(dst_u_row, dst_v_row, src_uv_row, plane_w);
        }
    }

    x265_picture pic_in;
    fn_picture_init(&x->param, &pic_in);
    pic_in.colorSpace = X265_CSP_I420;
    pic_in.pts = x->pts++;
    pic_in.bitDepth = cfg->ten_bit ? 10 : 8;

    if (cfg->ten_bit) {
        /* Unpack P010 MSB-aligned 16-bit luma to 10-bit LSB-aligned */
        size_t luma_sz = (size_t)cfg->width * cfg->height * 2;
        if (luma_sz > x->i420_y_cap) {
            free(x->i420_y);
            x->i420_y = malloc(luma_sz);
            if (!x->i420_y) {
                x->i420_y_cap = 0;
                return -1;
            }
            x->i420_y_cap = luma_sz;
        }
        int has_avx2 = 0;
        int has_sse2 = 0;
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
        has_avx2 = __builtin_cpu_supports("avx2");
        has_sse2 = __builtin_cpu_supports("sse2");
#endif
        for (size_t r = 0; r < cfg->height; r++) {
            const uint16_t *src_y_row = (const uint16_t *)(y + r * (size_t)y_stride);
            uint16_t *dst_y_row = (uint16_t *)(x->i420_y + r * (size_t)cfg->width * 2);
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
            if (has_avx2) {
                unpack_p010_row_avx2(dst_y_row, src_y_row, cfg->width);
                continue;
            } else if (has_sse2) {
                unpack_p010_row_sse2(dst_y_row, src_y_row, cfg->width);
                continue;
            }
#endif
            for (size_t c = 0; c < cfg->width; c++) {
                dst_y_row[c] = src_y_row[c] >> 6;
            }
        }
        pic_in.planes[0] = x->i420_y;
        pic_in.stride[0] = (int)(cfg->width * 2);
    } else {
        pic_in.planes[0] = (void *)y;
        pic_in.stride[0] = y_stride;
    }
    pic_in.planes[1] = x->i420_u;
    pic_in.stride[1] = (int)(plane_w * bytes_per_sample);
    pic_in.planes[2] = x->i420_v;
    pic_in.stride[2] = (int)(plane_w * bytes_per_sample);

    if (force_idr) {
        pic_in.sliceType = X265_TYPE_IDR;
    }

    if (frame_qp > 0 && cfg->rc_mode == RC_CQP) {
        pic_in.forceqp = frame_qp;
    }

    x265_nal *nal = NULL;
    uint32_t pi_nal = 0;
    int nbytes = fn_encoder_encode(x->h, &nal, &pi_nal, &pic_in, NULL);
    if (nbytes < 0) return -1;

    size_t total = 0;
    for (uint32_t i = 0; i < pi_nal; i++) {
        if (nal[i].sizeBytes > out_cap - total) return -1;
        memcpy(out + total, nal[i].payload, nal[i].sizeBytes);
        total += nal[i].sizeBytes;
    }

    return (int)total;
}

void hevc_x265_destroy(hevc_x265_t *x)
{
    if (!x) return;
    if (x->h) {
        if (x->api && x->api->encoder_close) x->api->encoder_close(x->h);
        else if (x265_ops.encoder_close) x265_ops.encoder_close(x->h);
    }
    free(x->i420_y);
    free(x->i420_u);
    free(x->i420_v);
    free(x);
}

#else /* !BC250_HAVE_X265 */

hevc_x265_t *hevc_x265_create(void) { return NULL; }
int hevc_x265_encode(hevc_x265_t *x, const hevc_x265_config_t *cfg,
                     const uint8_t *y, int y_stride,
                     const uint8_t *uv, int uv_stride,
                     bool force_idr, int frame_qp,
                     uint8_t *out, size_t out_cap) {
    (void)x; (void)cfg; (void)y; (void)y_stride; (void)uv; (void)uv_stride;
    (void)force_idr; (void)frame_qp; (void)out; (void)out_cap;
    return -1;
}
void hevc_x265_destroy(hevc_x265_t *x) { (void)x; }
bool hevc_x265_supports_10bit(void) { return false; }
int hevc_x265_get_threads(const hevc_x265_t *x) { (void)x; return 0; }

#endif /* BC250_HAVE_X265 */
