/* bc250-encoding-decoding-fix v0.5.9 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * bc250_env.h - Shared strict integer parsing and thread-safe /proc/self/cmdline
 *               helpers (single source of truth replacing duplicated atoi() copies).
 */
#ifndef BC250_ENV_H
#define BC250_ENV_H

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline bool bc250_parse_strict_long(const char *s, long min_val, long max_val, long *out)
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

static inline long bc250_env_long(const char *name, long min_val, long max_val, long default_val)
{
    if (!name) return default_val;
    const char *s = getenv(name);
    long v = default_val;
    if (s && bc250_parse_strict_long(s, min_val, max_val, &v)) {
        return v;
    }
    return default_val;
}

static inline int bc250_cmdline_threads(int max_threads)
{
#if defined(__linux__)
    static int cached_threads = -1;
    int cached = __atomic_load_n(&cached_threads, __ATOMIC_RELAXED);
    if (cached != -1) {
        return (cached >= 1 && cached <= max_threads) ? cached : 0;
    }

    int found = 0;
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (f) {
        char buf[4096];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        if (n > 0) {
            buf[n] = '\0';
            size_t pos = 0;
            while (pos < n) {
                const char *arg = buf + pos;
                size_t len = strlen(arg);
                const char *val = NULL;

                if ((strcmp(arg, "-threads") == 0 || strcmp(arg, "--threads") == 0 ||
                     strcmp(arg, "-slices") == 0 || strcmp(arg, "--slices") == 0) &&
                    (pos + len + 1 < n)) {
                    val = buf + pos + len + 1;
                } else if (strncmp(arg, "-threads=", 9) == 0 ||
                           strncmp(arg, "--threads=", 10) == 0 ||
                           strncmp(arg, "-slices=", 8) == 0 ||
                           strncmp(arg, "--slices=", 9) == 0) {
                    val = strchr(arg, '=') + 1;
                }

                if (val) {
                    long t = 0;
                    if (bc250_parse_strict_long(val, 1, 64, &t)) {
                        found = (int)t;
                        break;
                    }
                }
                pos += len + 1;
            }
        }
    }

    __atomic_store_n(&cached_threads, found, __ATOMIC_RELAXED);
    return (found >= 1 && found <= max_threads) ? found : 0;
#else
    (void)max_threads;
    return 0;
#endif
}

#endif /* BC250_ENV_H */
