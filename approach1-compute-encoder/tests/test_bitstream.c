/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * test_bitstream.c - Unit tests for H.264 Bitstream & Exp-Golomb Writer
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "bitstream.h"

static void test_exp_golomb_unsigned(void) {
    uint8_t buf[16];
    bitstream_t bs;

    /* ue(0) -> '1' (1 bit) */
    bs_init(&bs, buf, sizeof(buf));
    bs_write_ue(&bs, 0);
    bs_rbsp_trailing_bits(&bs);
    assert(buf[0] == 0xC0);

    /* ue(1) -> '010' */
    bs_init(&bs, buf, sizeof(buf));
    bs_write_ue(&bs, 1);
    bs_rbsp_trailing_bits(&bs);
    assert((buf[0] & 0xe0) == 0x40);

    /* ue(2) -> '011' */
    bs_init(&bs, buf, sizeof(buf));
    bs_write_ue(&bs, 2);
    bs_rbsp_trailing_bits(&bs);
    assert((buf[0] & 0xe0) == 0x60);

    /* Extreme unsigned edge case: UINT32_MAX must not cause unsigned 32-bit overflow */
    uint8_t large_buf[32];
    bs_init(&bs, large_buf, sizeof(large_buf));
    bs_write_ue(&bs, 0xFFFFFFFFU);
    bs_rbsp_trailing_bits(&bs);
    assert(bs_bytes_written(&bs) > 0);

    printf("[PASS] Exp-Golomb Unsigned (ue) tests\n");
}

static void test_exp_golomb_signed(void) {
    uint8_t buf[16];
    bitstream_t bs;

    /* se(0) -> ue(0) -> '1' */
    bs_init(&bs, buf, sizeof(buf));
    bs_write_se(&bs, 0);
    bs_rbsp_trailing_bits(&bs);
    assert(buf[0] == 0xC0);

    /* se(1) -> ue(1) -> '010' */
    bs_init(&bs, buf, sizeof(buf));
    bs_write_se(&bs, 1);
    bs_rbsp_trailing_bits(&bs);
    assert((buf[0] & 0xe0) == 0x40);

    /* se(-1) -> ue(2) -> '011' */
    bs_init(&bs, buf, sizeof(buf));
    bs_write_se(&bs, -1);
    bs_rbsp_trailing_bits(&bs);
    assert((buf[0] & 0xe0) == 0x60);

    /* Extreme signed edge case: INT32_MIN must not cause signed integer overflow or crash */
    uint8_t s_large_buf[32];
    bs_init(&bs, s_large_buf, sizeof(s_large_buf));
    bs_write_se(&bs, -2147483647 - 1);
    bs_rbsp_trailing_bits(&bs);
    assert(bs_bytes_written(&bs) > 0);

    printf("[PASS] Exp-Golomb Signed (se) tests\n");
}

static void test_emulation_prevention(void) {
    uint8_t raw[4] = {0x00, 0x00, 0x01, 0xAA};
    uint8_t escaped[8];
    size_t out_len = bs_rbsp_to_ebsp(escaped, sizeof(escaped), raw, sizeof(raw));

    /* Expected: 00 00 03 01 AA (5 bytes) */
    assert(out_len == 5);
    (void)out_len;
    assert(escaped[0] == 0x00);
    assert(escaped[1] == 0x00);
    assert(escaped[2] == 0x03);
    assert(escaped[3] == 0x01);
    assert(escaped[4] == 0xAA);

    printf("[PASS] Emulation prevention (EBSP) test\n");
}

static void test_sps_pps_generation(void) {
    uint8_t sps_buf[512];
    uint8_t pps_buf[512];
    h264_sps_t sps;
    h264_pps_t pps;

    h264_sps_default(&sps, 1920, 1080, 60, PROFILE_HIGH);
    size_t sps_bytes = bs_write_sps(sps_buf, sizeof(sps_buf), &sps);

    /* Verify NAL start code (0x00000001) and SPS NAL type (0x67 for High profile) */
    assert(sps_bytes > 10);
    assert(sps_buf[0] == 0x00 && sps_buf[1] == 0x00 && sps_buf[2] == 0x00 && sps_buf[3] == 0x01);
    assert((sps_buf[4] & 0x1F) == NAL_TYPE_SPS);

    h264_pps_default(&pps, sps.sps_id, false, 26);
    size_t pps_bytes = bs_write_pps(pps_buf, sizeof(pps_buf), &pps);

    assert(pps_bytes > 5);
    assert(pps_buf[0] == 0x00 && pps_buf[1] == 0x00 && pps_buf[2] == 0x00 && pps_buf[3] == 0x01);
    assert((pps_buf[4] & 0x1F) == NAL_TYPE_PPS);

    printf("[PASS] SPS/PPS serialization test: SPS %zu bytes, PPS %zu bytes\n", sps_bytes, pps_bytes);
}

static void test_sps_vui_video_signal(void) {
    /* 1. High-profile SPS with timing info, custom SAR, and full BT.709 VUI colour metadata */
    h264_sps_t src;
    h264_sps_default(&src, 1920, 1080, 60, PROFILE_HIGH);
    src.vui_present = true;
    src.sar_width = 16;
    src.sar_height = 9;
    src.timing_info_present = true;
    src.num_units_in_tick = 1;
    src.time_scale = 120;
    src.video_signal_type_present = true;
    src.video_format = 2; /* NTSC */
    src.video_full_range = true;
    src.colour_description_present = true;
    src.colour_primaries = 1;         /* BT.709 */
    src.transfer_characteristics = 1; /* BT.709 */
    src.matrix_coefficients = 1;      /* BT.709 */

    uint8_t buf[256];
    size_t len = bs_write_sps(buf, sizeof(buf), &src);
    assert(len > 5);

    h264_sps_t dst = {0};
    assert(h264_parse_sps_video_signal(buf, len, &dst) == 1);
    assert(dst.video_signal_type_present == true);
    assert(dst.video_format == 2);
    assert(dst.video_full_range == true);
    assert(dst.colour_description_present == true);
    assert(dst.colour_primaries == 1);
    assert(dst.transfer_characteristics == 1);
    assert(dst.matrix_coefficients == 1);

    /* 2. Baseline profile with video_signal_type_present but no colour_description */
    h264_sps_default(&src, 1280, 720, 30, PROFILE_BASELINE);
    src.vui_present = true;
    src.sar_width = 1;
    src.sar_height = 1;
    src.video_signal_type_present = true;
    src.video_format = 5; /* unspecified */
    src.video_full_range = true;
    src.colour_description_present = false;
    len = bs_write_sps(buf, sizeof(buf), &src);
    assert(len > 5);

    dst = (h264_sps_t){0};
    assert(h264_parse_sps_video_signal(buf, len, &dst) == 1);
    assert(dst.video_signal_type_present == true);
    assert(dst.video_format == 5);
    assert(dst.video_full_range == true);
    assert(dst.colour_description_present == false);

    /* 3. SPS without video_signal_type_present returns 0 */
    h264_sps_default(&src, 640, 480, 30, PROFILE_MAIN);
    src.video_signal_type_present = false;
    len = bs_write_sps(buf, sizeof(buf), &src);
    assert(len > 5);
    dst = (h264_sps_t){0};
    assert(h264_parse_sps_video_signal(buf, len, &dst) == 0);

    /* 4. Non-SPS NAL (PPS) and invalid inputs return 0 safely */
    h264_pps_t pps;
    h264_pps_default(&pps, 0, true, 26);
    len = bs_write_pps(buf, sizeof(buf), &pps);
    assert(len > 5);
    assert(h264_parse_sps_video_signal(buf, len, &dst) == 0);
    assert(h264_parse_sps_video_signal(NULL, 0, &dst) == 0);
    assert(h264_parse_sps_video_signal(buf, 3, &dst) == 0);
    assert(h264_parse_sps_video_signal(buf, len, NULL) == 0);

    printf("[PASS] SPS VUI video signal parsing & serialization test\n");
}

int main(void) {
    printf("=== Running BC-250 Bitstream Unit Tests ===\n");
    test_exp_golomb_unsigned();
    test_exp_golomb_signed();
    test_emulation_prevention();
    test_sps_pps_generation();
    test_sps_vui_video_signal();
    printf("=== All Bitstream Tests Passed Successfully! ===\n");
    return 0;
}
