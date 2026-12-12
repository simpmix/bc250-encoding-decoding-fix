/* bc250-encoding-decoding-fix v0.5.8 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * test_rate_control_fallback.c - Unit tests for H.264 startup QP bias,
 * strict env parsing, and compute-to-x264 fallback controls.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "encoder_h264.h"
#include "rate_control.h"
#include "bitstream.h"

static void restore_env(const char *name, const char *saved) {
    if (saved) {
        setenv(name, saved, 1);
    } else {
        unsetenv(name);
    }
}

static char *dup_env(const char *name) {
    const char *v = getenv(name);
    if (!v) return NULL;
    size_t len = strlen(v) + 1;
    char *copy = malloc(len);
    assert(copy != NULL);
    memcpy(copy, v, len);
    return copy;
}

static void test_qp_bias_preserves_across_rc_init(void) {
    printf("[test_rate_control_fallback] Testing rc.qp_bias persistence & startup shift...\n");

    rate_control_t rc_unbiased = {0};
    rc_init(&rc_unbiased, RC_LOW_LATENCY, 6000000, 60.0, 1920, 1080);

    rate_control_t rc_biased = {0};
    rc_biased.qp_bias = 12;
    rc_init(&rc_biased, RC_LOW_LATENCY, 6000000, 60.0, 1920, 1080);

    int expected_qp = rc_unbiased.base_qp + 12;
    if (expected_qp > 51) expected_qp = 51;
    assert(rc_biased.base_qp == expected_qp);
    assert(rc_biased.current_qp == expected_qp);
    assert(rc_biased.qp_bias == 12);

    rc_update_bitrate(&rc_biased, 10000000, 1920, 1080);
    assert(rc_biased.qp_bias == 12);

    rc_init(&rc_biased, RC_LOW_LATENCY, 8000000, 60.0, 1920, 1080);
    assert(rc_biased.qp_bias == 12);
}

static void test_env_parsing_and_fallback_controls(void) {
    printf("[test_rate_control_fallback] Testing strict env parsing & fallback guards...\n");

    char *saved_backend = dup_env("BC250_H264_BACKEND");
    char *saved_bias = dup_env("BC250_H264_RC_QP_BIAS");
    char *saved_pct = dup_env("BC250_H264_X264_FALLBACK_PERCENT");
    char *saved_fb = dup_env("BC250_H264_X264_FALLBACK");
    char *saved_fqp = dup_env("BC250_FORCE_QP");

    /* Strict BC250_H264_X264_FALLBACK_PERCENT parsing */
    unsetenv("BC250_H264_X264_FALLBACK_PERCENT");
    assert(h264_encoder_get_x264_fallback_percent() == 103);

    setenv("BC250_H264_X264_FALLBACK_PERCENT", "101", 1);
    assert(h264_encoder_get_x264_fallback_percent() == 101);
    setenv("BC250_H264_X264_FALLBACK_PERCENT", "200", 1);
    assert(h264_encoder_get_x264_fallback_percent() == 200);

    /* Invalid / out-of-range strings must fall back to default 103 */
    const char *bad_pcts[] = { "", "100", "201", "0", "-5", "abc", "110ms", "150%" };
    for (size_t i = 0; i < sizeof(bad_pcts) / sizeof(bad_pcts[0]); i++) {
        setenv("BC250_H264_X264_FALLBACK_PERCENT", bad_pcts[i], 1);
        assert(h264_encoder_get_x264_fallback_percent() == 103);
    }

    /* Compute mode encoder create + BC250_H264_RC_QP_BIAS strict parsing */
    setenv("BC250_H264_BACKEND", "compute", 1);
    unsetenv("BC250_H264_RC_QP_BIAS");
    unsetenv("BC250_FORCE_QP");
    unsetenv("BC250_H264_X264_FALLBACK");

    h264_encoder_t *enc = h264_encoder_create(NULL, 640, 480, 30, 5000000, PROFILE_BASELINE);
    assert(enc != NULL);
    assert(h264_encoder_get_qp_bias(enc) == 12);
    assert(!h264_encoder_uses_x264(enc));

    /* Dynamic fps / bitrate updates preserve qp_bias across rc_init() */
    h264_encoder_set_fps(enc, 60);
    assert(h264_encoder_get_fps(enc) == 60);
    assert(h264_encoder_get_qp_bias(enc) == 12);
    h264_encoder_set_bitrate(enc, 8000000);
    assert(h264_encoder_get_bitrate(enc) == 8000000);
    assert(h264_encoder_get_qp_bias(enc) == 12);
    h264_encoder_destroy(enc);

    /* Malformed BC250_H264_RC_QP_BIAS values must NOT silently zero bias via atoi() */
    const char *bad_biases[] = { "invalid", "12abc", "-13", "25", "" };
    for (size_t i = 0; i < sizeof(bad_biases) / sizeof(bad_biases[0]); i++) {
        setenv("BC250_H264_RC_QP_BIAS", bad_biases[i], 1);
        enc = h264_encoder_create(NULL, 640, 480, 30, 5000000, PROFILE_BASELINE);
        assert(enc != NULL);
        assert(h264_encoder_get_qp_bias(enc) == 12);
        h264_encoder_destroy(enc);
    }

    /* Valid boundary overrides */
    const char *good_bias_strs[] = { "-12", "0", "24" };
    const int good_bias_vals[] = { -12, 0, 24 };
    for (size_t i = 0; i < 3; i++) {
        setenv("BC250_H264_RC_QP_BIAS", good_bias_strs[i], 1);
        enc = h264_encoder_create(NULL, 640, 480, 30, 5000000, PROFILE_BASELINE);
        assert(enc != NULL);
        assert(h264_encoder_get_qp_bias(enc) == good_bias_vals[i]);
        h264_encoder_destroy(enc);
    }

    /* Strict opt-outs keep compute path intact */
    unsetenv("BC250_H264_RC_QP_BIAS");
    setenv("BC250_H264_BACKEND", "gpu", 1);
    enc = h264_encoder_create(NULL, 640, 480, 30, 1000000, PROFILE_BASELINE);
    assert(enc != NULL);
    assert(!h264_encoder_uses_x264(enc));
    h264_encoder_destroy(enc);

    setenv("BC250_H264_BACKEND", "compute", 1);
    setenv("BC250_H264_X264_FALLBACK", "0", 1);
    enc = h264_encoder_create(NULL, 640, 480, 30, 1000000, PROFILE_BASELINE);
    assert(enc != NULL);
    assert(!h264_encoder_uses_x264(enc));
    h264_encoder_destroy(enc);

    unsetenv("BC250_H264_X264_FALLBACK");
    setenv("BC250_FORCE_QP", "30", 1);
    enc = h264_encoder_create(NULL, 640, 480, 30, 1000000, PROFILE_BASELINE);
    assert(enc != NULL);
    assert(!h264_encoder_uses_x264(enc));
    h264_encoder_destroy(enc);

    assert(h264_encoder_get_qp_bias(NULL) == 0);
    assert(!h264_encoder_uses_x264(NULL));

    restore_env("BC250_H264_BACKEND", saved_backend);
    restore_env("BC250_H264_RC_QP_BIAS", saved_bias);
    restore_env("BC250_H264_X264_FALLBACK_PERCENT", saved_pct);
    restore_env("BC250_H264_X264_FALLBACK", saved_fb);
    restore_env("BC250_FORCE_QP", saved_fqp);
    free(saved_backend);
    free(saved_bias);
    free(saved_pct);
    free(saved_fb);
    free(saved_fqp);
}

int main(void) {
    printf("=== H.264 Rate-Control Bias & Fallback Unit Tests ===\n\n");
    test_qp_bias_preserves_across_rc_init();
    test_env_parsing_and_fallback_controls();
    printf("\nALL RATE-CONTROL FALLBACK UNIT TESTS PASSED!\n");
    return 0;
}
