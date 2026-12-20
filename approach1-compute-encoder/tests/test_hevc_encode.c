/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * test_hevc_encode.c - End-to-end H.265/HEVC bitstream syntax test.
 *
 * GPU-free (uses hevc_encoder_encode_raw(), the same "no Vulkan context
 * needed" testing pattern test_encode.c uses for H.264 via
 * h264_encoder_encode_raw()) so this runs in plain `ctest` without a real
 * GPU. It checks structural invariants only (NAL start codes/types present,
 * output non-empty, no crash) - real visual/PSNR correctness against a
 * decoder is validated separately on real hardware with real content (see
 * the project's final report / tools/quality_test.sh), the same division
 * of labor this project already uses for H.264.
 */
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#include "encoder_h265.h"
#include "hevc_intra.h"
#include "hevc_ps.h"
#include "bitstream.h"

/* Create the test's stream file 0600 and refuse a symbolic link at its name.
 * The fallback is /tmp, which anybody can write to: a link planted there with
 * this name would otherwise make the test write through it, and fopen(...,
 * "wb") would also leave the mode to the umask (CodeQL
 * cpp/world-writable-file-creation). */
static FILE *fopen_wb(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "wb");
    if (!f) close(fd);
    return f;
}

/* Pure-math regression: forward transform + real HEVC dequant/inverse
 * transform should round-trip a DC-only (constant) residual block back to
 * (approximately) itself at a very low QP, for both DST (luma) and DCT
 * (chroma) - this is the "does the shift/scale accounting actually
 * cancel" check described in hevc_intra.c's forward_transform_4x4()
 * comment, run as an actual assertion rather than just hand-derivation. */
static void test_transform_round_trip(void) {
    printf("[test_hevc_encode] Transform round-trip (DST + DCT, DC-only, QP=4)...\n");
    for (int use_dst = 0; use_dst <= 1; use_dst++) {
        int16_t residual[16];
        for (int i = 0; i < 16; i++) residual[i] = 20; /* constant residual */

        int16_t coeff[16];
        hevc_transform_quant_4x4(residual, 4, use_dst, HEVC_QUANT_ROUND_NEAREST, coeff);

        int16_t recon[16];
        hevc_dequant_itransform_4x4(coeff, 4, use_dst, recon);

        for (int i = 0; i < 16; i++) {
            int diff = recon[i] - 20;
            if (diff < 0) diff = -diff;
            /* At QP=4 (near-lossless) a constant block should round-trip
             * within a couple of levels - if the forward/inverse shift
             * accounting were wrong (e.g. off by a power-of-2), this would
             * be off by 10s-100s, not 1-2. */
            assert(diff <= 3 && "transform/quant round trip drifted too far - shift/scale bug");
        }
    }
    printf("[test_hevc_encode] Transform round-trip OK.\n");
}

static void test_mpm_derivation(void) {
    printf("[test_hevc_encode] MPM derivation sanity...\n");
    int mpm[3];

    /* Both neighbors unavailable -> both treated as DC -> DC==DC branch,
     * DC < 2 -> {Planar, DC, Vertical}. */
    hevc_derive_mpm(0, 0, 0, 0, mpm);
    assert(mpm[0] == HEVC_MODE_PLANAR && mpm[1] == HEVC_MODE_DC && mpm[2] == HEVC_MODE_VERTICAL);

    /* Distinct available neighbors, neither Planar -> third candidate is
     * Planar. */
    hevc_derive_mpm(HEVC_MODE_DC, 1, HEVC_MODE_VERTICAL, 1, mpm);
    assert(mpm[0] == HEVC_MODE_DC && mpm[1] == HEVC_MODE_VERTICAL && mpm[2] == HEVC_MODE_PLANAR);

    printf("[test_hevc_encode] MPM derivation OK.\n");
}

/* Checks that `buf[0..len)` is a sequence of Annex-B NAL units (each
 * starting with 00 00 00 01) whose nal_unit_type (bits 1-6 of the byte
 * right after the start code, for an HEVC 2-byte NAL header) match
 * `expected_types[]` in order. Returns 1 on match, 0 otherwise (printing
 * why). */
static int check_nal_sequence(const uint8_t *buf, size_t len, const int *expected_types, int n) {
    size_t pos = 0;
    for (int i = 0; i < n; i++) {
        if (pos + 6 > len) { printf("  short: ran out of bytes before NAL %d\n", i); return 0; }
        if (!(buf[pos] == 0 && buf[pos + 1] == 0 && buf[pos + 2] == 0 && buf[pos + 3] == 1)) {
            printf("  NAL %d: missing start code at offset %zu\n", i, pos);
            return 0;
        }
        int nal_type = (buf[pos + 4] >> 1) & 0x3f;
        if (nal_type != expected_types[i]) {
            printf("  NAL %d: expected type %d, got %d\n", i, expected_types[i], nal_type);
            return 0;
        }
        /* Advance to the next start code (or end of buffer). */
        size_t next = pos + 4;
        while (next + 3 < len && !(buf[next] == 0 && buf[next + 1] == 0 && buf[next + 2] == 0 && buf[next + 3] == 1))
            next++;
        pos = (next + 3 < len) ? next : len;
    }
    return 1;
}

static void test_multi_frame_gop(void) {
    printf("[test_hevc_encode] Testing multi-frame GOP (IDR + P-frames)...\n");

    const uint32_t width = 128, height = 96, fps = 30, bitrate = 2000000;
    hevc_encoder_t *enc = hevc_encoder_create(NULL, width, height, fps, bitrate);
    assert(enc != NULL);
    hevc_encoder_set_gop_size(enc, 30);

    uint8_t *y_plane = malloc((size_t)width * height);
    uint8_t *uv_plane = malloc((size_t)(width / 2) * (height / 2) * 2);
    assert(y_plane && uv_plane);

    /* Frame 0 pattern */
    for (uint32_t r = 0; r < height; r++)
        for (uint32_t c = 0; c < width; c++)
            y_plane[r * width + c] = (uint8_t)(((c * 255) / width) ^ ((r * 128) / height));
    for (uint32_t r = 0; r < height / 2; r++)
        for (uint32_t c = 0; c < width / 2; c++) {
            uv_plane[r * width + c * 2 + 0] = (uint8_t)(100 + (c % 32));
            uv_plane[r * width + c * 2 + 1] = (uint8_t)(150 + (r % 32));
        }

    const size_t out_cap = (size_t)width * height * 2 + 65536;
    uint8_t *out_buf = malloc(out_cap);
    assert(out_buf != NULL);

    FILE *f = fopen_wb("bc250_test_stream.hevc");
    if (!f) {
        f = fopen_wb("/tmp/bc250_test_stream.hevc");
    }
    if (!f) {
        fprintf(stderr, "[test_hevc_encode] Warning: could not open output stream file for writing, proceeding in memory\n");
    }

    int idr_bytes = 0;
    int static_p_bytes = 0;
    uint32_t static_sad = 0;

    for (int frame = 0; frame < 30; frame++) {
        if (frame >= 15 && frame < 29) {
            /* Introduce moving box pattern */
            for (uint32_t r = 32; r < 64; r++) {
                for (uint32_t c = (uint32_t)(frame * 2); c < (uint32_t)(frame * 2 + 32) && c < width; c++) {
                    y_plane[r * width + c] = (uint8_t)(200 + ((frame * 5) % 55));
                }
            }
        }
        if (frame == 29) {
            /* Test explicit force-IDR request */
            hevc_encoder_set_force_idr(enc);
        }

        int written = hevc_encoder_encode_raw(enc, y_plane, (int)width, uv_plane, (int)width, out_buf, out_cap);
        assert(written > 0);
        if (f) fwrite(out_buf, 1, (size_t)written, f);

        if (frame == 0 || frame == 29) {
            int expected_types[] = { 35 /* AUD */, 32 /* VPS */, 33 /* SPS */, 34 /* PPS */, 19 /* IDR_W_RADL */ };
            int ok = check_nal_sequence(out_buf, (size_t)written, expected_types, 5);
            assert(ok && "expected AUD,VPS,SPS,PPS,IDR sequence on keyframe");
            if (frame == 0) idr_bytes = written;
        } else {
            int expected_types[] = { 35 /* AUD */, 1 /* TRAIL_R */ };
            int ok = check_nal_sequence(out_buf, (size_t)written, expected_types, 2);
            assert(ok && "expected AUD,TRAIL_R P-slice NAL");
            if (frame == 1) {
                static_p_bytes = written;
                static_sad = hevc_encoder_get_last_frame_sad(enc);
                assert(static_sad > 0 && "Static P-frame should measure baseline temporal quantization SAD");
            } else if (frame == 16) {
                uint32_t moving_sad = hevc_encoder_get_last_frame_sad(enc);
                assert(moving_sad > static_sad && "Moving frame should have higher motion SAD than static baseline");
            }
        }
    }

    if (f) fclose(f);
    printf("[test_hevc_encode] Multi-frame GOP complete: Frame 0 (IDR) = %d bytes, Frame 1 (Static P) = %d bytes\n",
           idr_bytes, static_p_bytes);
    assert(static_p_bytes < idr_bytes && "P-frame with static content should be smaller than IDR");

    free(y_plane); free(uv_plane); free(out_buf);
    hevc_encoder_destroy(enc);
    printf("[test_hevc_encode] Multi-frame GOP OK.\n");
}

static void test_dynamic_qp_and_rate_control(void) {
    printf("[test_hevc_encode] Testing dynamic QP and rate control...\n");

    const uint32_t width = 128, height = 96, fps = 30, bitrate = 2000000;
    hevc_encoder_t *enc = hevc_encoder_create(NULL, width, height, fps, bitrate);
    assert(enc != NULL);

    /* Verify default properties */
    assert(hevc_encoder_get_gop_size(enc) == 30);
    assert(hevc_encoder_get_qp(enc) == 27);
    assert(hevc_encoder_get_bitrate(enc) == 2000000);
    assert(hevc_encoder_get_fps(enc) == 30);
    /* A new encoder runs its rate control, the same way the H.264 path
     * does. It only starts in RC_CQP when the caller has pinned a QP
     * through BC250_HEVC_QP, which is checked below. */
    assert(hevc_encoder_get_rc_mode(enc) == RC_LOW_LATENCY);

    uint8_t *y_plane = malloc((size_t)width * height);
    uint8_t *uv_plane = malloc((size_t)(width / 2) * (height / 2) * 2);
    const size_t out_cap = (size_t)width * height * 2 + 65536;
    uint8_t *out_buf = malloc(out_cap);
    assert(y_plane && uv_plane && out_buf);

    /* Generate rich pattern with high frequency content */
    for (uint32_t r = 0; r < height; r++)
        for (uint32_t c = 0; c < width; c++)
            y_plane[r * width + c] = (uint8_t)(((r * 17) ^ (c * 31)) & 0xFF);
    for (uint32_t r = 0; r < height / 2; r++)
        for (uint32_t c = 0; c < width / 2; c++) {
            uv_plane[r * width + c * 2 + 0] = (uint8_t)((r * 13 + c * 7) & 0xFF);
            uv_plane[r * width + c * 2 + 1] = (uint8_t)((r * 23 + c * 11) & 0xFF);
        }

    /* The next two encodes are about the QP reaching the picture, so they
     * run in constant-QP mode. Under a bitrate-driven mode the rate control
     * picks the QP for each frame and what the caller set does not reach the
     * slice header, so comparing the two sizes would be measuring the loop,
     * not the quantiser. */
    hevc_encoder_set_rc_mode(enc, RC_CQP);
    assert(hevc_encoder_get_rc_mode(enc) == RC_CQP);

    /* Encode at low QP (18) */
    hevc_encoder_set_qp(enc, 18);
    assert(hevc_encoder_get_qp(enc) == 18);
    hevc_encoder_set_force_idr(enc);
    int size_qp18 = hevc_encoder_encode_raw(enc, y_plane, (int)width, uv_plane, (int)width, out_buf, out_cap);
    assert(size_qp18 > 0);

    /* Encode at high QP (40) */
    hevc_encoder_set_qp(enc, 40);
    assert(hevc_encoder_get_qp(enc) == 40);
    hevc_encoder_set_force_idr(enc);
    int size_qp40 = hevc_encoder_encode_raw(enc, y_plane, (int)width, uv_plane, (int)width, out_buf, out_cap);
    assert(size_qp40 > 0);

    printf("  QP 18 IDR size: %d bytes | QP 40 IDR size: %d bytes\n", size_qp18, size_qp40);
    assert(size_qp40 < size_qp18 && "QP 40 output must be more compressed than QP 18");

    /* Test Rate Control Mode and Parameter Setters */
    hevc_encoder_set_rc_mode(enc, RC_VBR);
    assert(hevc_encoder_get_rc_mode(enc) == RC_VBR);

    hevc_encoder_set_bitrate(enc, 6000000);
    assert(hevc_encoder_get_bitrate(enc) == 6000000);

    hevc_encoder_set_fps(enc, 60);
    assert(hevc_encoder_get_fps(enc) == 60);

    hevc_encoder_set_rc_mode(enc, RC_LOW_LATENCY);
    assert(hevc_encoder_get_rc_mode(enc) == RC_LOW_LATENCY);

    /* Encode frames under rate control */
    for (int f = 0; f < 5; f++) {
        int w = hevc_encoder_encode_raw(enc, y_plane, (int)width, uv_plane, (int)width, out_buf, out_cap);
        assert(w > 0);
    }

    free(y_plane); free(uv_plane); free(out_buf);
    hevc_encoder_destroy(enc);

    /* Naming a QP is asking for that QP: BC250_HEVC_QP has to start the
     * encoder in RC_CQP, or the loop would quietly override the number the
     * caller went out of their way to set. Read at create time, so it needs
     * an encoder of its own. */
    setenv("BC250_HEVC_QP", "23", 1);
    hevc_encoder_t *pinned = hevc_encoder_create(NULL, width, height, fps, bitrate);
    assert(pinned != NULL);
    assert(hevc_encoder_get_rc_mode(pinned) == RC_CQP);
    assert(hevc_encoder_get_qp(pinned) == 23);
    hevc_encoder_destroy(pinned);
    unsetenv("BC250_HEVC_QP");

    printf("[test_hevc_encode] Dynamic QP and rate control OK.\n");
}

/* The encoder gives the GPU no work - the motion search it used to run
 * there was waited for on every P picture and its vectors changed nothing
 * - so there is no governor behind hevc_encoder_get_governor_tier(), and
 * the tier is the first one with or without a GPU. What is left to check
 * is that an encoder with no GPU encodes and reports that tier. */
static void test_hevc_governor(void) {
    printf("[test_hevc_encode] Testing the governor's GPU-free path...\n");
    uint32_t width = 64, height = 64;
    hevc_encoder_t *enc = hevc_encoder_create(NULL, width, height, 30, 2000000);
    assert(enc);

    /* With no GPU there is nothing to measure, so the tier must stay at
     * its default and must not move however many frames go through. */
    assert(hevc_encoder_get_governor_tier(enc) == 0);

    /* Raw frame encoding must work cleanly without governor regressions */
    size_t out_cap = (size_t)width * height * 2;
    uint8_t *out_buf = malloc(out_cap);
    uint8_t *y_plane = calloc(1, (size_t)width * height);
    uint8_t *uv_plane = calloc(1, (size_t)width * (height / 2));
    assert(out_buf && y_plane && uv_plane);

    int w = hevc_encoder_encode_raw(enc, y_plane, (int)width, uv_plane, (int)width, out_buf, out_cap);
    assert(w > 0);
    assert(hevc_encoder_get_governor_tier(enc) == 0);

    free(y_plane); free(uv_plane); free(out_buf);
    hevc_encoder_destroy(enc);
    printf("[test_hevc_encode] Governor's GPU-free path OK.\n");
}

/* Planar reads p[-1][4], the sample just below the left column, and a
 * decoder takes it from the picture whenever the block it sits in has
 * already been coded. The encoder used left[3] there every time, and its
 * reconstruction parted from every decoder's.
 *
 * The expected values are Rec. ITU-T H.265 8.4.4.2.5 written out with the
 * real neighbours, not derived from the encoder's own gathering. Two
 * blocks: one whose bottom-left is in the CTU to its left (coded, so the
 * real sample), and one whose bottom-left is the next PU of its own CU
 * (not coded yet, so substituted from left[3]). */
static void planar_expected(const uint8_t *pl, int stride, int x0, int y0,
                            int left4, uint8_t out[16]) {
    int left[4], top[5];
    for (int i = 0; i < 4; i++) left[i] = pl[(y0 + i) * stride + x0 - 1];
    for (int i = 0; i < 5; i++) top[i] = pl[(y0 - 1) * stride + x0 + i];
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 4; x++)
            out[y * 4 + x] = (uint8_t)(((3 - x) * left[y] + (x + 1) * top[4] +
                                        (3 - y) * top[x] + (y + 1) * left4 + 4) >> 3);
}

static void test_planar_bottom_left(void) {
    printf("[test_hevc_encode] Planar's bottom-left reference sample...\n");
    enum { W = 32, H = 32 };
    uint8_t plane[W * H];
    unsigned s = 1;
    for (int i = 0; i < W * H; i++) {
        s = s * 1103515245u + 12345u;
        plane[i] = (uint8_t)(s >> 16);
    }

    /* (16,16): its bottom-left, (15,20), is in the CTU to the left. */
    uint8_t got[16], want[16];
    hevc_predict_4x4(plane, W, W, H, 16, 16, HEVC_MODE_PLANAR, 1, 0, got);
    planar_expected(plane, W, 16, 16, plane[20 * W + 15], want);
    assert(memcmp(got, want, 16) == 0 && "bottom-left in a coded CTU must be read");

    /* (20,16): its bottom-left, (19,20), is PU 2 of its own CU. */
    hevc_predict_4x4(plane, W, W, H, 20, 16, HEVC_MODE_PLANAR, 1, 0, got);
    planar_expected(plane, W, 20, 16, plane[19 * W + 19], want);
    assert(memcmp(got, want, 16) == 0 && "bottom-left not yet coded must be left[3]");

    printf("[test_hevc_encode] Planar's bottom-left reference sample OK.\n");
}

/* Ten bits: the transform pair's shifts and the QP offset.
 *
 * A constant residual four times the eight-bit one, at Qp' = 4 + 12, has
 * to come back within the same couple of eight-bit levels - four ten-bit
 * ones. A shift off by one anywhere is off by a factor of two here. */
static void test_transform_round_trip_10(void) {
    printf("[test_hevc_encode] Ten-bit transform round-trip (DST + DCT, QP'=16)...\n");
    for (int use_dst = 0; use_dst <= 1; use_dst++) {
        int16_t residual[16], coeff[16], recon[16];
        for (int i = 0; i < 16; i++) residual[i] = 80;
        hevc_transform_quant_4x4_10(residual, 4 + 12, use_dst, HEVC_QUANT_ROUND_NEAREST, coeff);
        hevc_dequant_itransform_4x4_10(coeff, 4 + 12, use_dst, recon);
        for (int i = 0; i < 16; i++) {
            int diff = recon[i] - 80;
            if (diff < 0) diff = -diff;
            assert(diff <= 12 && "ten-bit transform/quant round trip drifted - shift/scale bug");
        }
        /* The same QP gives the same levels at either depth: that is what
         * the extra shifts are for. */
        int16_t residual8[16], coeff8[16];
        for (int i = 0; i < 16; i++) residual8[i] = 20;
        hevc_transform_quant_4x4(residual8, 4, use_dst, HEVC_QUANT_ROUND_NEAREST, coeff8);
        assert(memcmp(coeff, coeff8, sizeof(coeff)) == 0 && "ten-bit levels differ from eight-bit ones at the same QP");
    }
    printf("[test_hevc_encode] Ten-bit transform round-trip OK.\n");
}

/* Main 10: P010 in, a stream that says Main 10 and ten bits out. */
static void test_main10_stream(void) {
    printf("[test_hevc_encode] Main 10 stream...\n");
    assert(hevc_encoder_create_depth(NULL, 64, 64, 30, 2000000, 9) == NULL);
    assert(hevc_encoder_create_depth(NULL, 64, 64, 30, 2000000, 12) == NULL);

    const uint32_t width = 128, height = 96;
    hevc_encoder_t *enc = hevc_encoder_create_depth(NULL, width, height, 30, 2000000, 10);
    assert(enc != NULL);
    assert(hevc_encoder_get_bit_depth(enc) == 10);

    /* A gradient that uses the two bits eight-bit video does not have. */
    uint16_t *y_plane = malloc((size_t)width * height * 2);
    uint16_t *uv_plane = malloc((size_t)width * (height / 2) * 2);
    assert(y_plane && uv_plane);
    for (uint32_t r = 0; r < height; r++)
        for (uint32_t c = 0; c < width; c++)
            y_plane[r * width + c] = (uint16_t)(((c * 1023) / width) ^ ((r * 7) & 3)) << 6;
    for (uint32_t r = 0; r < height / 2; r++)
        for (uint32_t c = 0; c < width / 2; c++) {
            uv_plane[r * width + c * 2 + 0] = (uint16_t)(400 + c * 3) << 6;
            uv_plane[r * width + c * 2 + 1] = (uint16_t)(600 + r) << 6;
        }

    const size_t out_cap = (size_t)width * height * 4 + 65536;
    uint8_t *out_buf = malloc(out_cap);
    assert(out_buf);

    for (int frame = 0; frame < 3; frame++) {
        int written = hevc_encoder_encode_raw(enc, (const uint8_t *)y_plane, (int)width * 2,
                                              (const uint8_t *)uv_plane, (int)width * 2,
                                              out_buf, out_cap);
        assert(written > 0);
        if (frame == 0) {
            int expected[] = { 35, 32, 33, 34, 19 };
            assert(check_nal_sequence(out_buf, (size_t)written, expected, 5));
            /* The SPS: two bytes of NAL header, then a byte of ids and
             * flags, then profile_space(2) tier(1) profile_idc(5). */
            size_t sps = 0;
            for (size_t i = 0; i + 5 < (size_t)written; i++)
                if (out_buf[i] == 0 && out_buf[i + 1] == 0 && out_buf[i + 2] == 1 &&
                    ((out_buf[i + 3] >> 1) & 0x3f) == 33) { sps = i + 3; break; }
            assert(sps && "no SPS");
            assert((out_buf[sps + 3] & 0x1f) == 2 && "general_profile_idc is not Main 10");
        } else {
            int expected[] = { 35, 1 };
            assert(check_nal_sequence(out_buf, (size_t)written, expected, 2));
        }
    }

    /* The eight-bit profile is still Main. */
    hevc_encoder_t *enc8 = hevc_encoder_create(NULL, width, height, 30, 2000000);
    assert(hevc_encoder_get_bit_depth(enc8) == 8);
    hevc_encoder_destroy(enc8);

    free(y_plane); free(uv_plane); free(out_buf);
    hevc_encoder_destroy(enc);
    printf("[test_hevc_encode] Main 10 stream OK.\n");
}

static void set_env_var(const char *name, const char *val) {
#if defined(_WIN32)
    _putenv_s(name, val);
#else
    setenv(name, val, 1);
#endif
}

static void unset_env_var(const char *name) {
#if defined(_WIN32)
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

static void test_hevc_gpu_flags_and_fallback(void) {
    printf("[test_hevc_encode] GPU flags & CPU fallback sanity (multi-frame)...\n");
    const uint32_t width = 128, height = 96;
    const size_t y_size = (size_t)width * height;
    const size_t uv_size = (size_t)width * (height / 2);
    uint8_t *y_plane = malloc(y_size);
    uint8_t *uv_plane = malloc(uv_size);
    const size_t out_cap = width * height * 4 + 65536;
    uint8_t *out_buf = malloc(out_cap);
    assert(y_plane && uv_plane && out_buf);
    memset(y_plane, 0x80, y_size);
    memset(uv_plane, 0x80, uv_size);

    const char *flag_names[] = {
        "BC250_HEVC_FORCE_CPU",
        "BC250_HEVC_GPU_ME",
        "BC250_HEVC_GPU_PIPELINE"
    };

    for (int mode = 0; mode < 3; mode++) {
        set_env_var(flag_names[mode], "1");
        hevc_encoder_t *enc = hevc_encoder_create(NULL, width, height, 30, 2000000);
        assert(enc != NULL);

        for (int frame = 0; frame < 5; frame++) {
            if (frame > 0) {
                /* Moving gradient pattern for P-frames to exercise motion estimation */
                for (uint32_t r = 0; r < height; r++) {
                    for (uint32_t c = 0; c < width; c++) {
                        y_plane[r * width + c] = (uint8_t)((r * 4 + c * 2 + frame * 8) & 0xFF);
                    }
                }
            }

            int written = hevc_encoder_encode_raw(enc, y_plane, (int)width, uv_plane, (int)width, out_buf, out_cap);
            assert(written > 0);

            if (frame == 0) {
                int expected_types[] = { 35 /* AUD */, 32 /* VPS */, 33 /* SPS */, 34 /* PPS */, 19 /* IDR_W_RADL */ };
                int ok = check_nal_sequence(out_buf, (size_t)written, expected_types, 5);
                assert(ok && "expected AUD,VPS,SPS,PPS,IDR sequence on frame 0");
            } else {
                int expected_types[] = { 35 /* AUD */, 1 /* TRAIL_R */ };
                int ok = check_nal_sequence(out_buf, (size_t)written, expected_types, 2);
                assert(ok && "expected AUD,TRAIL_R P-slice NAL");
            }
        }

        hevc_encoder_destroy(enc);
        unset_env_var(flag_names[mode]);
    }

    free(y_plane);
    free(uv_plane);
    free(out_buf);
    printf("[test_hevc_encode] GPU flags & CPU fallback multi-frame OK.\n");
}

static size_t build_test_hevc_sps(uint8_t *out, size_t cap, int bit_depth,
                                  bool extended_sar, uint8_t video_format,
                                  bool full_range, uint8_t primaries,
                                  uint8_t transfer, uint8_t matrix)
{
    uint8_t rbsp[256];
    bitstream_t bs;
    bs_init(&bs, rbsp, sizeof(rbsp));

    bs_write_u(&bs, 4, 0);   /* sps_video_parameter_set_id */
    bs_write_u(&bs, 3, 0);   /* sps_max_sub_layers_minus1 */
    bs_write1(&bs, 1);       /* sps_temporal_id_nesting_flag */

    /* Minimal profile_tier_level (88 + 8 bits) */
    bs_write_u(&bs, 2, 0);   /* general_profile_space */
    bs_write1(&bs, 0);       /* general_tier_flag */
    bs_write_u(&bs, 5, bit_depth > 8 ? 2 : 1);
    bs_write_u(&bs, 32, 1u << (31 - (bit_depth > 8 ? 2 : 1)));
    bs_write1(&bs, 1);       /* general_progressive_source_flag */
    bs_write_u(&bs, 31, 0);
    bs_write_u(&bs, 16, 0);
    bs_write_u(&bs, 8, 93);  /* general_level_idc */

    bs_write_ue(&bs, 0);     /* sps_seq_parameter_set_id */
    bs_write_ue(&bs, 1);     /* chroma_format_idc = 4:2:0 */
    bs_write_ue(&bs, 64);    /* width */
    bs_write_ue(&bs, 64);    /* height */
    bs_write1(&bs, 0);       /* conformance_window_flag */
    bs_write_ue(&bs, (uint32_t)(bit_depth - 8));
    bs_write_ue(&bs, (uint32_t)(bit_depth - 8));
    bs_write_ue(&bs, 4);     /* log2_max_pic_order_cnt_lsb_minus4 */
    bs_write1(&bs, 1);       /* sps_sub_layer_ordering_info_present_flag */
    bs_write_ue(&bs, 1);
    bs_write_ue(&bs, 0);
    bs_write_ue(&bs, 0);
    bs_write_ue(&bs, 0);     /* min cb = 8 */
    bs_write_ue(&bs, 1);     /* ctb = 16 */
    bs_write_ue(&bs, 0);     /* min tb = 4 */
    bs_write_ue(&bs, 0);     /* max tb = 4 */
    bs_write_ue(&bs, 0);
    bs_write_ue(&bs, 0);
    bs_write1(&bs, 0);       /* scaling_list_enabled */
    bs_write1(&bs, 0);       /* amp_enabled */
    bs_write1(&bs, 0);       /* sao_enabled */
    bs_write1(&bs, 0);       /* pcm_enabled */
    bs_write_ue(&bs, 0);     /* num_short_term_ref_pic_sets */
    bs_write1(&bs, 0);       /* long_term_ref_pics_present */
    bs_write1(&bs, 0);       /* temporal_mvp */
    bs_write1(&bs, 0);       /* strong_intra_smoothing */

    bs_write1(&bs, 1);       /* vui_parameters_present_flag */
    if (extended_sar) {
        bs_write1(&bs, 1);   /* aspect_ratio_info_present_flag */
        bs_write_u(&bs, 8, 255); /* EXTENDED_SAR */
        bs_write_u(&bs, 16, 16);
        bs_write_u(&bs, 16, 9);
        bs_write1(&bs, 1);   /* overscan_info_present_flag */
        bs_write1(&bs, 1);   /* overscan_appropriate_flag */
    } else {
        bs_write1(&bs, 0);
        bs_write1(&bs, 0);
    }
    bs_write1(&bs, 1);       /* video_signal_type_present_flag */
    bs_write_u(&bs, 3, video_format);
    bs_write1(&bs, full_range ? 1 : 0);
    bs_write1(&bs, 1);       /* colour_description_present_flag */
    bs_write_u(&bs, 8, primaries);
    bs_write_u(&bs, 8, transfer);
    bs_write_u(&bs, 8, matrix);
    bs_write1(&bs, 0); bs_write1(&bs, 0); bs_write1(&bs, 0);
    bs_write1(&bs, 0); bs_write1(&bs, 0); bs_write1(&bs, 0); bs_write1(&bs, 0);
    bs_write1(&bs, 0);       /* sps_extension_present_flag */
    bs_rbsp_trailing_bits(&bs);

    bitstream_t ob;
    bs_init(&ob, out, cap);
    bs_write_nal_header_hevc(&ob, HEVC_NAL_SPS);
    size_t off = bs_bytes_written(&ob);
    return off + bs_rbsp_to_ebsp(out + off, cap - off, rbsp, bs_bytes_written(&bs));
}

static void test_hevc_vui_roundtrip(void)
{
    printf("[test_hevc_encode] HEVC VUI / HDR10 colourimetry round-trip...\n");
    const uint32_t w = 64, h = 64;
    uint8_t sps_in[256], out[262144];
    uint8_t y8[64 * 64], uv8[64 * 32];
    uint16_t y10[64 * 64], uv10[64 * 32];
    memset(y8, 128, sizeof(y8));
    memset(uv8, 128, sizeof(uv8));
    for (size_t i = 0; i < 64 * 64; i++) y10[i] = 512 << 6;
    for (size_t i = 0; i < 64 * 32; i++) uv10[i] = 512 << 6;

    /* Invalid/short buffers must fail safely */
    hevc_sps_t parsed = {0};
    assert(hevc_parse_sps_video_signal(NULL, 0, &parsed) == 0);
    const uint8_t junk[] = { 0, 0, 1, 0x42, 0x01, 0x00 };
    assert(hevc_parse_sps_video_signal(junk, sizeof(junk), &parsed) == 0);

    /* 1. 8-bit Main: BT.709 full-range with EXTENDED_SAR + overscan in input SPS */
    size_t n_sps = build_test_hevc_sps(sps_in, sizeof(sps_in), 8, true, 5, true, 1, 1, 1);
    hevc_encoder_t *enc8 = hevc_encoder_create_depth(NULL, w, h, 30, 1000000, 8);
    assert(enc8 != NULL);
    hevc_encoder_set_gop_size(enc8, 30);
    hevc_encoder_set_video_signal_from_sps(enc8, sps_in, n_sps);
    int written = hevc_encoder_encode_raw(enc8, y8, (int)w, uv8, (int)w, out, sizeof(out));
    assert(written > 0);
    memset(&parsed, 0, sizeof(parsed));
    assert(hevc_parse_sps_video_signal(out, (size_t)written, &parsed) == 1);
    assert(parsed.video_format == 5 && parsed.video_full_range == true);
    assert(parsed.colour_description_present == true);
    assert(parsed.colour_primaries == 1 && parsed.transfer_characteristics == 1 && parsed.matrix_coeffs == 1);

    /* Mid-GOP P-frame stays TRAIL_R */
    written = hevc_encoder_encode_raw(enc8, y8, (int)w, uv8, (int)w, out, sizeof(out));
    assert(written > 0);
    int p_types[] = { 35, 1 };
    assert(check_nal_sequence(out, (size_t)written, p_types, 2));

    /* Updating VUI mid-GOP must force an IDR carrying the new SPS VUI */
    n_sps = build_test_hevc_sps(sps_in, sizeof(sps_in), 8, false, 5, false, 9, 16, 9);
    hevc_encoder_set_video_signal_from_sps(enc8, sps_in, n_sps);
    written = hevc_encoder_encode_raw(enc8, y8, (int)w, uv8, (int)w, out, sizeof(out));
    assert(written > 0);
    int idr_types[] = { 35, 32, 33, 34, 19 };
    assert(check_nal_sequence(out, (size_t)written, idr_types, 5));
    memset(&parsed, 0, sizeof(parsed));
    assert(hevc_parse_sps_video_signal(out, (size_t)written, &parsed) == 1);
    assert(parsed.video_full_range == false);
    assert(parsed.colour_primaries == 9 && parsed.transfer_characteristics == 16 && parsed.matrix_coeffs == 9);
    hevc_encoder_destroy(enc8);

    /* 2. 10-bit Main 10: HDR10 BT.2020 + PQ (9/16/9) */
    n_sps = build_test_hevc_sps(sps_in, sizeof(sps_in), 10, false, 5, false, 9, 16, 9);
    hevc_encoder_t *enc10 = hevc_encoder_create_depth(NULL, w, h, 30, 1000000, 10);
    assert(enc10 != NULL);
    hevc_encoder_set_video_signal_from_sps(enc10, sps_in, n_sps);
    written = hevc_encoder_encode_raw(enc10, (const uint8_t *)y10, (int)(w * 2),
                                      (const uint8_t *)uv10, (int)(w * 2), out, sizeof(out));
    assert(written > 0);
    memset(&parsed, 0, sizeof(parsed));
    assert(hevc_parse_sps_video_signal(out, (size_t)written, &parsed) == 1);
    assert(parsed.video_full_range == false);
    assert(parsed.colour_primaries == 9 && parsed.transfer_characteristics == 16 && parsed.matrix_coeffs == 9);
    hevc_encoder_destroy(enc10);

    /* Invalid HEVC env vars must be ignored rather than pinning QP or corrupting GOP */
    set_env_var("BC250_HEVC_QP", "abc");
    set_env_var("BC250_HEVC_GOP", "abc");
    set_env_var("BC250_HEVC_SLICES", "999");
    hevc_encoder_t *enc_bad = hevc_encoder_create_depth(NULL, w, h, 30, 1000000, 8);
    assert(enc_bad != NULL);
    assert(hevc_encoder_get_rc_mode(enc_bad) == RC_LOW_LATENCY);
    assert(hevc_encoder_get_qp(enc_bad) == 27);
    assert(hevc_encoder_get_gop_size(enc_bad) == 30);
    hevc_encoder_destroy(enc_bad);
    unset_env_var("BC250_HEVC_QP");
    unset_env_var("BC250_HEVC_GOP");
    unset_env_var("BC250_HEVC_SLICES");

    printf("[test_hevc_encode] HEVC VUI / HDR10 colourimetry round-trip OK.\n");
}

int main(void) {
    test_transform_round_trip();
    test_mpm_derivation();
    test_planar_bottom_left();
    test_multi_frame_gop();
    test_dynamic_qp_and_rate_control();
    test_hevc_governor();
    test_transform_round_trip_10();
    test_main10_stream();
    test_hevc_gpu_flags_and_fallback();
    test_hevc_vui_roundtrip();

    printf("[test_hevc_encode] ALL HEVC BITSTREAM STRUCTURE TESTS PASSED!\n");
    return 0;
}
