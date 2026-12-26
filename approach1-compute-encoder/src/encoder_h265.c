/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project Contributors
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * encoder_h265.c - H.265/HEVC encoder supporting IDR (I-slices) and
 *                  inter-frame prediction (P-slices with zero-motion CU skip).
 *
 * ============================================================================
 * DESIGN, in one place (see docs/hevc_scope_note.md and DEVLOG.md Sec. 6/8/27
 * for the history of why this replaced a non-functional stub)
 * ============================================================================
 *
 * This encoder supports GOP structures with periodic/forced IDR frames and
 * inter-predicted P-frames. For P-frames:
 *   - Reference picture set (RPS) is configured with DeltaPOC = -1 pointing
 *     to the previous reconstructed frame in the DPB.
 *   - NAL unit type is NAL_UNIT_CODED_SLICE_TRAIL_R (1) with 4-bit POC LSB.
 *   - Each 8x8 CU evaluates temporal difference against the reference picture.
 *     Static / low-motion blocks are coded as SKIP CUs (cu_skip_flag = 1,
 *     merge_idx = 0) with zero residual and zero motion vector, yielding
 *     immense bitrate reduction on typical desktop / streaming video.
 *   - Dynamic blocks are coded with cu_skip_flag = 0 and pred_mode_flag = 1
 *     (MODE_INTRA) falling back to full intra prediction and transform coding.
 *
 * Picture structure, chosen to keep every stage genuinely simple AND
 * genuinely spec-correct at the same time (see hevc_intra.h's top comment
 * for why this is NOT a case of reusing the existing GPU DCT/quantize
 * shaders - HEVC's mandatory 4x4-luma-intra DST-VII transform and its own
 * QP-to-quantizer-step mapping make that numerically wrong, not just a
 * block-size mismatch):
 *
 *   - CTU size = 16x16 (the minimum ITU-T H.265 allows - CtbLog2SizeY must
 *     be 4..6). One split_cu_flag=1 per CTU (always forced - condL/condA
 *     context still real, computed from real neighbor availability), giving
 *     exactly four 8x8 CUs per CTU, in z-order (TL,TR,BL,BR).
 *   - Every CU is intra, PartMode=PART_NxN (legal only at minimum CU size,
 *     which 8x8 always is here) - four independent 4x4 luma PUs per CU, each
 *     with its own real intra_luma_pred_mode. PartMode=NxN makes
 *     IntraSplitFlag=1, which per 7.4.9.8 FORCES (infers, no bit spent) the
 *     transform tree to split once at trafoDepth==0, landing exactly on the
 *     four 4x4 luma PUs as their own leaf TUs - no separate transform-size
 *     decision needed anywhere in this encoder.
 *   - Chroma (4:2:0) is one 4x4 Cb + one 4x4 Cr block per CU (8x8 luma / 1
 *     chroma shift = 4x4 chroma, coded once at the CU's own transform-tree
 *     root per the spec's "chroma stops splitting at the 4x4 floor" rule -
 *     see encode_cu()'s comment).
 *   - Every 4x4 TU (luma AND chroma) is therefore always exactly one
 *     coefficient group - no sig_coeff_group_flag/coded_sub_block_flag
 *     complexity anywhere (see hevc_cabac.h's scope note).
 *
 * Real per-4x4-block intra prediction (Planar/DC/Horizontal/Vertical, the
 * same four candidates the GPU's own I16x16 SAD decision already knows how
 * to choose between, conceptually) with proper z-scan reconstruction
 * chaining, real DST-VII (luma) / DCT-II (chroma) transform + real HEVC
 * quantization, and real CABAC entropy coding are implemented in
 * hevc_intra.c and hevc_cabac.c respectively - see those files.
 *
 * The one piece of the existing GPU/Vulkan infrastructure this file DOES
 * reuse is gpu_compute_download_nv12(): the picture is read back from the
 * surface into host memory once per frame, the way va_backend.c's own
 * CPU-side surface access (bc250_MapBuffer et al) does. The GPU does no
 * other work for this encoder - see hevc_encoder_encode_frame().
 */

#include "encoder_h265.h"
#include "bc250_env.h"
#include "encoder_x265.h"
#include "bitstream.h"
#include "hevc_cabac.h"
#include "hevc_intra.h"
#include "hevc_inter.h"
#include "hevc_ps.h"
#include "dynamic_governor.h"
#include "telemetry.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__linux__)
extern char *program_invocation_short_name;
static bool is_live_caller(void)
{
    if (!program_invocation_short_name) return false;
    return (strcmp(program_invocation_short_name, "sunshine") == 0 ||
            strcmp(program_invocation_short_name, "steam") == 0 ||
            strcmp(program_invocation_short_name, "streaming_client") == 0 ||
            strcmp(program_invocation_short_name, "steamwebhelper") == 0 ||
            strcmp(program_invocation_short_name, "wivrn-server") == 0 ||
            strcmp(program_invocation_short_name, "gamescope") == 0 ||
            strcmp(program_invocation_short_name, "obs") == 0 ||
            strcmp(program_invocation_short_name, "obs-studio") == 0 ||
            strstr(program_invocation_short_name, "obs") != NULL ||
            strstr(program_invocation_short_name, "sunshine") != NULL ||
            strstr(program_invocation_short_name, "steam") != NULL ||
            strstr(program_invocation_short_name, "wivrn") != NULL ||
            strstr(program_invocation_short_name, "gamescope") != NULL);
}
#else
static bool is_live_caller(void) { return false; }
#endif
#include <math.h>
#include <sched.h>
#include <stdatomic.h>
#include <immintrin.h>
#include <limits.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include "worker_pool.h"
#if defined(__SSE2__) || defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

#define NAL_UNIT_CODED_SLICE_TRAIL_R     1
#define NAL_UNIT_CODED_SLICE_IDR_W_RADL 19
#define NAL_UNIT_VPS               32
#define NAL_UNIT_SPS               33
#define NAL_UNIT_PPS               34
#define NAL_UNIT_AUD               35

#define HEVC_MAX_SLICES 16
#define HEVC_CTU_SIZE 16
#define HEVC_CU_SIZE   8
#define HEVC_PU_SIZE   4
/* Samples of repeated edge around the search planes - see build_hpel(). */
#define HPEL_MARGIN   16
/* Rows a slice's entry point list is sized for: 8192 samples of CTU rows. */
#define HEVC_WPP_MAX_ROWS 512

/* ============================================================================
 * Level selection (Annex A.3 MaxLumaPs table, picture-size-only heuristic -
 * a real encoder would also check bitrate/CPB constraints; this project's
 * one-QP-for-the-whole-stream design has no rate-control loop to check
 * against, so this picks the smallest level whose MaxLumaPs covers the
 * picture, which is what every simple/embedded HEVC encoder does in
 * practice for a "just make it playable" level tag).
 * ==========================================================================*/
static int hevc_pick_level_idc(uint32_t width, uint32_t height) {
    static const struct { uint64_t max_luma_ps; int level_idc; } table[] = {
        { 36864UL,        30 },
        { 122880UL,       60 },
        { 245760UL,       63 },
        { 552960UL,       90 },
        { 983040UL,       93 },
        { 2228224UL,     120 },
        { 2228224UL,     123 },
        { 8912896UL,     150 },
        { 8912896UL,     153 },
        { 8912896UL,     156 },
        { 35651584UL,    180 },
        { 35651584UL,    183 },
        { 35651584UL,    186 },
    };
    uint64_t pic_size = (uint64_t)width * (uint64_t)height;
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); i++)
        if (pic_size <= table[i].max_luma_ps) return table[i].level_idc;
    return 186;
}

/* ============================================================================
 * VPS / SPS / PPS
 * ==========================================================================*/

/* Main (1) at eight bits, Main 10 (2) at ten - Annex A.3.2/A.3.3. A Main 10
 * stream claims only Main 10: its samples do not fit a Main decoder. */
static void write_profile_tier_level(bitstream_t *bs, int level_idc, int bit_depth) {
    const int profile_idc = bit_depth > 8 ? 2 : 1;
    bs_write_u(bs, 2, 0);   /* general_profile_space */
    bs_write1(bs, 0);       /* general_tier_flag (Main tier) */
    bs_write_u(bs, 5, profile_idc); /* general_profile_idc */
    for (int i = 0; i < 32; i++)
        bs_write1(bs, i == profile_idc ? 1 : 0); /* general_profile_compatibility_flag[] */
    bs_write1(bs, 1); /* general_progressive_source_flag */
    bs_write1(bs, 0); /* general_interlaced_source_flag */
    bs_write1(bs, 0); /* general_non_packed_constraint_flag */
    bs_write1(bs, 1); /* general_frame_only_constraint_flag */
    bs_write_u(bs, 16, 0);
    bs_write_u(bs, 16, 0);
    bs_write_u(bs, 12, 0); /* reserved_zero_44bits */
    bs_write_u(bs, 8, level_idc);
}

static size_t write_aud_hevc(uint8_t *buf, size_t buf_size, bool is_idr) {
    uint8_t rbsp[8];
    bitstream_t bs;
    bs_init(&bs, rbsp, sizeof(rbsp));
    /* pic_type: 0 for I-slices only, 1 for P and I slices */
    bs_write_u(&bs, 3, is_idr ? 0 : 1);
    bs_rbsp_trailing_bits(&bs);

    bitstream_t out_bs;
    bs_init(&out_bs, buf, buf_size);
    bs_write_nal_header_hevc(&out_bs, NAL_UNIT_AUD);
    size_t off = bs_bytes_written(&out_bs);
    if (off >= buf_size) return 0;
    return off + bs_rbsp_to_ebsp(buf + off, buf_size - off, rbsp, bs_bytes_written(&bs));
}

static size_t write_vps(uint8_t *buf, size_t buf_size, int bit_depth) {
    uint8_t rbsp[128];
    bitstream_t bs;
    bs_init(&bs, rbsp, sizeof(rbsp));

    bs_write_u(&bs, 4, 0);   /* vps_video_parameter_set_id */
    bs_write_u(&bs, 2, 3);   /* vps_base_layer_internal/available_flag */
    bs_write_u(&bs, 6, 0);   /* vps_max_layers_minus1 */
    bs_write_u(&bs, 3, 0);   /* vps_max_sub_layers_minus1 */
    bs_write1(&bs, 1);       /* vps_temporal_id_nesting_flag */
    bs_write_u(&bs, 16, 0xffff);

    write_profile_tier_level(&bs, 30, bit_depth); /* level is irrelevant here; SPS carries the real one */

    bs_write1(&bs, 1); /* vps_sub_layer_ordering_info_present_flag */
    bs_write_ue(&bs, 1); /* vps_max_dec_pic_buffering_minus1 = 1 (1 ref + 1 current pic) */
    bs_write_ue(&bs, 0); /* vps_num_reorder_pics */
    bs_write_ue(&bs, 0); /* vps_max_latency_increase_plus1 */

    bs_write_u(&bs, 6, 0); /* vps_max_nuh_reserved_zero_layer_id */
    bs_write_ue(&bs, 0);   /* vps_max_op_sets_minus1 */
    bs_write1(&bs, 0);     /* vps_timing_info_present_flag */
    bs_write1(&bs, 0);     /* vps_extension_flag */

    bs_rbsp_trailing_bits(&bs);

    bitstream_t out_bs;
    bs_init(&out_bs, buf, buf_size);
    bs_write_nal_header_hevc(&out_bs, NAL_UNIT_VPS);
    size_t off = bs_bytes_written(&out_bs);
    if (off >= buf_size) return 0;
    return off + bs_rbsp_to_ebsp(buf + off, buf_size - off, rbsp, bs_bytes_written(&bs));
}

typedef struct {
    bool video_signal_type_present;
    uint8_t video_format;
    bool video_full_range;
    bool colour_description_present;
    uint8_t colour_primaries;
    uint8_t transfer_characteristics;
    uint8_t matrix_coeffs;
} hevc_vui_signal_t;

static size_t write_sps(uint8_t *buf, size_t buf_size, uint32_t coded_w, uint32_t coded_h,
                         uint32_t real_w, uint32_t real_h, int level_idc, int bit_depth,
                         int tu8, const hevc_vui_signal_t *vui) {
    uint8_t rbsp[256];
    bitstream_t bs;
    bs_init(&bs, rbsp, sizeof(rbsp));

    bs_write_u(&bs, 4, 0);  /* sps_video_parameter_set_id */
    bs_write_u(&bs, 3, 0);  /* sps_max_sub_layers_minus1 */
    bs_write1(&bs, 1);      /* sps_temporal_id_nesting_flag */

    write_profile_tier_level(&bs, level_idc, bit_depth);

    bs_write_ue(&bs, 0); /* sps_seq_parameter_set_id */
    bs_write_ue(&bs, 1); /* chroma_format_idc = 1 (4:2:0) */

    bs_write_ue(&bs, coded_w);
    bs_write_ue(&bs, coded_h);

    int need_crop = (coded_w != real_w) || (coded_h != real_h);
    bs_write1(&bs, need_crop ? 1 : 0);
    if (need_crop) {
        bs_write_ue(&bs, 0);
        bs_write_ue(&bs, (coded_w - real_w) / 2);
        bs_write_ue(&bs, 0);
        bs_write_ue(&bs, (coded_h - real_h) / 2);
    }

    bs_write_ue(&bs, bit_depth - 8); /* bit_depth_luma_minus8 */
    bs_write_ue(&bs, bit_depth - 8); /* bit_depth_chroma_minus8 */
    bs_write_ue(&bs, 4); /* log2_max_pic_order_cnt_lsb_minus4 = 4 -> log2=8 (0..255) */

    bs_write1(&bs, 1); /* sps_sub_layer_ordering_info_present_flag */
    bs_write_ue(&bs, 1); /* sps_max_dec_pic_buffering_minus1 = 1 (1 ref + 1 current pic) */
    bs_write_ue(&bs, 0); /* sps_num_reorder_pics */
    bs_write_ue(&bs, 0); /* sps_max_latency_increase_plus1 */

    bs_write_ue(&bs, 0); /* log2_min_luma_coding_block_size_minus3 -> MinCb = 8 */
    bs_write_ue(&bs, 1); /* log2_diff_max_min_coding_block_size -> Ctb = 16 */
    bs_write_ue(&bs, 0); /* log2_min_luma_transform_block_size_minus2 -> MinTb = 4 */
    /* With 8x8 transforms, MaxTb is 8 and an inter CU's transform tree may
     * split once: split_transform_flag is coded and chooses. Intra NxN
     * splits to 4x4 regardless (IntraSplitFlag). */
    bs_write_ue(&bs, tu8 ? 1 : 0); /* log2_diff_max_min_transform_block_size */
    bs_write_ue(&bs, tu8 ? 1 : 0); /* max_transform_hierarchy_depth_inter */
    bs_write_ue(&bs, 0); /* max_transform_hierarchy_depth_intra (IntraSplitFlag adds +1 -> MaxTrafoDepth=1) */

    bs_write1(&bs, 0); /* scaling_list_enabled_flag */
    bs_write1(&bs, 0); /* amp_enabled_flag */
    bs_write1(&bs, 0); /* sample_adaptive_offset_enabled_flag */
    bs_write1(&bs, 0); /* pcm_enabled_flag */

    bs_write_ue(&bs, 1); /* num_short_term_ref_pic_sets = 1 */
    /* short_term_ref_pic_set(0) per Rec. ITU-T H.265 7.3.7 */
    bs_write_ue(&bs, 1); /* num_negative_pics = 1 */
    bs_write_ue(&bs, 0); /* num_positive_pics = 0 */
    bs_write_ue(&bs, 0); /* delta_poc_s0_minus1[0] = 0 -> DeltaPoc = -(0+1) = -1 */
    bs_write1(&bs, 1);   /* used_by_curr_pic_s0_flag[0] = 1 */

    bs_write1(&bs, 0);   /* long_term_ref_pics_present_flag */
    bs_write1(&bs, 0);   /* sps_temporal_mvp_enable_flag */
    bs_write1(&bs, 0);   /* sps_strong_intra_smoothing_enable_flag */
    if (vui && vui->video_signal_type_present) {
        bs_write1(&bs, 1); /* vui_parameters_present_flag */
        bs_write1(&bs, 0); /* aspect_ratio_info_present_flag */
        bs_write1(&bs, 0); /* overscan_info_present_flag */
        bs_write1(&bs, 1); /* video_signal_type_present_flag */
        bs_write_u(&bs, 3, vui->video_format & 0x07u);
        bs_write1(&bs, vui->video_full_range ? 1 : 0);
        bs_write1(&bs, vui->colour_description_present ? 1 : 0);
        if (vui->colour_description_present) {
            bs_write_u(&bs, 8, vui->colour_primaries);
            bs_write_u(&bs, 8, vui->transfer_characteristics);
            bs_write_u(&bs, 8, vui->matrix_coeffs);
        }
        bs_write1(&bs, 0); /* chroma_loc_info_present_flag */
        bs_write1(&bs, 0); /* neutral_chroma_indication_flag */
        bs_write1(&bs, 0); /* field_seq_flag */
        bs_write1(&bs, 0); /* frame_field_info_present_flag */
        bs_write1(&bs, 0); /* default_display_window_flag */
        bs_write1(&bs, 0); /* vui_timing_info_present_flag */
        bs_write1(&bs, 0); /* bitstream_restriction_flag */
    } else {
        bs_write1(&bs, 0); /* vui_parameters_present_flag */
    }
    bs_write1(&bs, 0);   /* sps_extension_present_flag */

    bs_rbsp_trailing_bits(&bs);

    bitstream_t out_bs;
    bs_init(&out_bs, buf, buf_size);
    bs_write_nal_header_hevc(&out_bs, NAL_UNIT_SPS);
    size_t off = bs_bytes_written(&out_bs);
    if (off >= buf_size) return 0;
    return off + bs_rbsp_to_ebsp(buf + off, buf_size - off, rbsp, bs_bytes_written(&bs));
}

static size_t write_pps(uint8_t *buf, size_t buf_size, int init_qp, int wpp) {
    uint8_t rbsp[64];
    bitstream_t bs;
    bs_init(&bs, rbsp, sizeof(rbsp));

    bs_write_ue(&bs, 0); /* pps_pic_parameter_set_id */
    bs_write_ue(&bs, 0); /* pps_seq_parameter_set_id */
    bs_write1(&bs, 0);   /* dependent_slice_segments_enabled_flag */
    bs_write1(&bs, 0);   /* output_flag_present_flag */
    bs_write_u(&bs, 3, 0); /* num_extra_slice_header_bits */
    bs_write1(&bs, 0);   /* sign_data_hiding_flag */
    bs_write1(&bs, 0);   /* cabac_init_present_flag */
    bs_write_ue(&bs, 0); /* num_ref_idx_l0_default_active_minus1 */
    bs_write_ue(&bs, 0); /* num_ref_idx_l1_default_active_minus1 */
    bs_write_se(&bs, init_qp - 26); /* init_qp_minus26 */
    bs_write1(&bs, 0);   /* constrained_intra_pred_flag */
    bs_write1(&bs, 0);   /* transform_skip_enabled_flag */
    bs_write1(&bs, 0);   /* cu_qp_delta_enabled_flag */
    bs_write_se(&bs, 0); /* pps_cb_qp_offset */
    bs_write_se(&bs, 0); /* pps_cr_qp_offset */
    bs_write1(&bs, 0);   /* pps_slice_chroma_qp_offsets_present_flag */
    bs_write1(&bs, 0);   /* weighted_pred_flag */
    bs_write1(&bs, 0);   /* weighted_bipred_flag */
    bs_write1(&bs, 0);   /* transquant_bypass_enable_flag */
    bs_write1(&bs, 0);   /* tiles_enabled_flag */
    bs_write1(&bs, wpp ? 1 : 0); /* entropy_coding_sync_enabled_flag */
    bs_write1(&bs, 0);   /* pps_loop_filter_across_slices_enabled_flag = 0 */
    bs_write1(&bs, 1);   /* deblocking_filter_control_present_flag = 1 (we need to disable deblock) */
    bs_write1(&bs, 0);   /* deblocking_filter_override_enabled_flag = 0 */
    bs_write1(&bs, 1);   /* pps_deblocking_filter_disabled_flag = 1 (encoder has no deblock filter;
                           * leaving this enabled causes reference-frame mismatch drift on P-frames
                           * because the decoder deblocks its reference but our encoder doesn't) */
    bs_write1(&bs, 0);   /* pps_scaling_list_data_present_flag */
    bs_write1(&bs, 0);   /* lists_modification_present_flag */
    bs_write_ue(&bs, 0); /* log2_parallel_merge_level_minus2 */
    bs_write1(&bs, 0);   /* slice_segment_header_extension_present_flag */
    bs_write1(&bs, 0);   /* pps_extension_present_flag */

    bs_rbsp_trailing_bits(&bs);

    bitstream_t out_bs;
    bs_init(&out_bs, buf, buf_size);
    bs_write_nal_header_hevc(&out_bs, NAL_UNIT_PPS);
    size_t off = bs_bytes_written(&out_bs);
    if (off >= buf_size) return 0;
    return off + bs_rbsp_to_ebsp(buf + off, buf_size - off, rbsp, bs_bytes_written(&bs));
}

/* ============================================================================
 * Encoder state
 * ==========================================================================*/

struct hevc_encoder {
    bc250_gpu_context_t *gpu;
    uint32_t width, height;               /* real: the picture being coded */
    uint32_t ctx_width, ctx_height;       /* what the context was opened for */
    uint32_t coded_width, coded_height;   /* rounded up to a 16px CTU multiple */
    uint32_t width_ctu, height_ctu;
    uint32_t fps, bitrate;
    uint32_t frame_count;
    uint32_t gop_size;
    uint32_t poc;
    bool     force_idr;
    bool     has_ref;
    int qp;
    int pps_init_qp;
    int qp_hint_applied;         /* Last QP explicitly handed to hevc_encoder_set_qp(), or -1 if never called yet */
    rate_control_t rc;
    bool cbr_intent;
    uint32_t quality_level;      /* 1..7 (1 = Quality, 4 = Balanced, 7 = Speed) */
    uint32_t max_frame_bits;     /* Maximum frame size in bits (0 = unlimited) */

    /* 8 or 10. It decides what a sample is in the planes below, the
     * profile the stream declares, and which copy of hevc_enc_template.c
     * encodes it. */
    int bit_depth;

    /* Source (post-download, padded/replicated to coded dimensions) and
     * reconstructed planes. Luma at coded_w x coded_h; chroma at
     * coded_w/2 x coded_h/2 (4:2:0). A sample is a uint8_t at eight bits
     * and a uint16_t at ten, which is why these are void: only the
     * template, which knows which, reads them. */
    void *src_y, *src_cb, *src_cr;
    void *recon_y, *recon_cb, *recon_cr;
    void *prev_recon_y, *prev_recon_cb, *prev_recon_cr;

    /* Per-CU skip tracking for current frame (for condL/condA context derivation).
     * Size: (width_ctu * 2) * (height_ctu * 2). */
    uint8_t *cu_skip_map;

    /* Inter prediction & motion vector maps (for spatial merge candidate derivation).
     * Size: (width_ctu * 2) * (height_ctu * 2). MVs in 1/4-pel units. */
    uint8_t *cu_is_inter;
    /* Quadtree depth of the CU covering each 8x8 cell: 0 for a whole-CTU
     * CU, 1 for an 8x8 one. split_cu_flag's context reads it. */
    uint8_t *cu_depth;
    /* Whole-CTU skips: on unless BC250_HEVC_CU16=0. */
    bool cu16;
    /* 8x8 transforms for inter CUs: on unless BC250_HEVC_TU8=0. */
    int tu8;
    /* The quantizer's dead zone: on unless BC250_HEVC_DEADZONE=0, which
     * rounds every level to nearest. The offsets, in twelfths of a step
     * (hevc_intra.h), are set per picture by encode_core(). */
    bool deadzone;
    int quant_round_inter, quant_round_intra;
    /* A CU whose merge residual quantizes to nothing is a skip, decided
     * there: on unless BC250_HEVC_EARLY_SKIP=0. */
    bool early_skip;
    /* The live preset, for a caller streaming while something else - the
     * game - needs the processor too. Each part trades a little compression
     * for time; see hevc_encoder_create_depth(). */
    bool live;
    bool rough_rd;      /* candidates costed by rough bits, not through CABAC */
    bool intra_in_p;    /* intra tried in P pictures */
    bool inter_tu4;     /* inter luma also tried as four 4x4 transforms */
    bool qpel;          /* motion refined to quarter samples */
    int16_t *mv_x_map;
    int16_t *mv_y_map;
    uint32_t last_frame_sad;

    /* GPU compute pipeline feature flags */
    bool force_cpu;
    bool debug_gpu;
    bool enable_gpu_me;
    bool enable_gpu_transform;
    bool enable_gpu_quant;
    bool enable_gpu_pred;
    bool enable_gpu_filter;
    bool enable_gpu_pipeline;
    gpu_mv_t *gpu_mvs;
    uint32_t num_gpu_mvs;

    /* Real per-4x4-luma-PU intra mode, for MPM derivation - one entry per
     * 4x4 position, persistent scratch (positional availability checks
     * gate every read, so stale cross-frame content is never read - see
     * hevc_derive_mpm() call sites below). */
    int8_t *luma_mode_map;
    uint32_t mode_map_stride;

    /* The previous picture's luma at whole and half samples, for the
     * motion search only - see build_hpel() in hevc_enc_template.c. */
    void *hpel[4];
    int32_t *hpel_tmp;
    int hpel_stride;

    /* Wavefront parallel processing: one substream per CTU row, see
     * encode_wpp_row(). On unless BC250_HEVC_WPP=0. */
    bool wpp;
    uint8_t **row_buf;
    size_t row_buf_cap;
    size_t *row_len;
    uint32_t *row_sad;
    uint8_t (*row_ctx)[HEVC_NUM_CTX];
    atomic_int *row_progress;
    /* Threads asleep on a row's progress; see wpp_wait(). */
    atomic_int *row_waiters;

    /* The threads a picture is encoded on - created with the first
     * picture, joined in hevc_encoder_destroy() - and how many to use. */
    worker_pool_t *pool;
    int threads;

    /* This frame's Lagrange multipliers - see lambda_sse_q8(). */
    int64_t lambda_sse_q8;
    int lambda_sad_q8;


    /* Raw NV12 download scratch, real width x height - P010 at ten bits,
     * so two bytes a sample. */
    uint8_t *dl_y;
    uint8_t *dl_uv;

    /* Every eighth row of the last picture's luma and chroma, as it came
     * in, for telling a repeated picture from a new one - see
     * same_as_last(). */
    uint8_t *last_rows;
    bool have_last_rows;

    uint8_t *slice_rbsp;
    size_t   slice_rbsp_cap;

    /* One slice per thread's worth of state. A slice is a whole number of CTU
     * rows, which is what makes a slice boundary also a CTU-row boundary - the
     * MPM derivation already refuses to look above a CTU row, so that part was
     * slice-safe before this existed. */
    int      num_slices;
    uint8_t *slice_buf[HEVC_MAX_SLICES];
    size_t   slice_len[HEVC_MAX_SLICES];
    uint32_t slice_sad[HEVC_MAX_SLICES];

    size_t   slice_buf_cap;
    uint8_t *scratch_out;
    size_t   scratch_out_cap;

    /* libx265 CPU fallback encoder */
    hevc_x265_t *x265;
    uint8_t *x265_y;
    uint8_t *x265_uv;
    size_t x265_cap;
    int icq_quality;
    bool intra_refresh;
    hevc_vui_signal_t vui;
    bc250_latency_tracker_t telem_tracker;
    double telem_ema_ms;
};

static uint32_t round_up16(uint32_t v) { return (v + 15u) & ~15u; }

hevc_encoder_t *hevc_encoder_create(bc250_gpu_context_t *gpu_ctx,
                                    uint32_t width, uint32_t height,
                                    uint32_t fps, uint32_t bitrate)
{
    return hevc_encoder_create_depth(gpu_ctx, width, height, fps, bitrate, 8);
}

hevc_encoder_t *hevc_encoder_create_depth(bc250_gpu_context_t *gpu_ctx,
                                          uint32_t width, uint32_t height,
                                          uint32_t fps, uint32_t bitrate,
                                          int bit_depth)
{
    if (width == 0 || height == 0) return NULL;
    if (bit_depth != 8 && bit_depth != 10) return NULL;
    hevc_encoder_t *enc = calloc(1, sizeof(hevc_encoder_t));
    if (!enc) return NULL;

    enc->gpu = gpu_ctx;
    enc->ctx_width = width;
    enc->ctx_height = height;
    enc->bit_depth = bit_depth;
    enc->width = width;
    enc->height = height;
    enc->fps = fps ? fps : 30;
    enc->bitrate = bitrate;
    enc->qp = 27;
    bool qp_pinned = false;
    {
        const char *qp_env = getenv("BC250_HEVC_QP");
        long q = 0;
        if (qp_env && bc250_parse_strict_long(qp_env, 1, 51, &q)) {
            enc->qp = (int)q;
            qp_pinned = true;
        }
    }
    enc->pps_init_qp = enc->qp;
    /* The rate control was built and then switched off.
     *
     * encode_core() already asks rc_get_frame_qp() for this frame's QP, the
     * tail already calls rc_update_stats() with the bits produced, and the
     * slice header already writes slice_qp_delta so a per-frame QP reaches
     * the decoder. All three are guarded by `rc.mode != RC_CQP`, and this
     * call passed RC_CQP - so none of them ever ran: every frame went out at
     * QP 27 no matter what bitrate the caller asked for, and asking for more
     * bitrate changed nothing.
     *
     * Measured on a BC-250 at 1920x1080, testsrc, 8 Mbit/s requested: the
     * stream came out at 1.5 Mbit/s and 25.3 dB PSNR, where h264_vaapi on the
     * same clip and the same request gives 51.4 dB. The H.264 path defaults
     * to RC_LOW_LATENCY (see its rc_init() call), so HEVC now does the same.
     *
     * BC250_HEVC_QP still pins the QP: somebody who names a QP is asking for
     * constant QP, and that is what RC_CQP is for.
     */
    rc_init(&enc->rc, qp_pinned ? RC_CQP : RC_LOW_LATENCY, bitrate,
            (double)enc->fps, width, height);
    /* QP from a model of what pictures cost (rate_control.c), unless
     * BC250_HEVC_RC_MODEL=0 asks for the old buffer-feedback loop. */
    {
        const char *m = getenv("BC250_HEVC_RC_MODEL");
        enc->rc.model = !(m && strcmp(m, "0") == 0);
    }
    if (qp_pinned) {
        enc->rc.current_qp = enc->qp;
        enc->rc.base_qp = enc->qp;
    } else {
        /* HEVC achieves target bitrates at roughly ~3 to 5 QP higher than H.264
         * for the same content complexity. Offset initial base_qp so the first
         * GOP doesn't start severely over-quantized at QP 12. */
        if (enc->rc.base_qp + 4 <= enc->rc.qp_max) {
            enc->rc.base_qp += 4;
            enc->rc.current_qp = enc->rc.base_qp;
        }
    }
    enc->pps_init_qp = enc->qp;
    enc->cbr_intent = false;
    enc->icq_quality = 0;
    {
        const char *ir = getenv("BC250_X265_INTRA_REFRESH");
        if (!ir || !*ir) ir = getenv("BC250_INTRA_REFRESH");
        enc->intra_refresh = (ir && (strcmp(ir, "1") == 0 || strcmp(ir, "true") == 0));
    }
    enc->qp_hint_applied = -1; /* no explicit QP hint applied yet - see hevc_encoder_set_qp() */
    enc->quality_level = 4;
    enc->max_frame_bits = 0;

    enc->gop_size = (uint32_t)bc250_env_long("BC250_HEVC_GOP", 1, INT_MAX, (long)enc->fps);
    enc->poc = 0;
    enc->force_idr = false;
    enc->has_ref = false;

    enc->coded_width = round_up16(width);
    enc->coded_height = round_up16(height);
    enc->width_ctu = enc->coded_width / HEVC_CTU_SIZE;
    enc->height_ctu = enc->coded_height / HEVC_CTU_SIZE;

    /* Bytes, not samples: every buffer below that holds samples is sized
     * with this. */
    const size_t bps = bit_depth > 8 ? 2 : 1;
    size_t luma_size = (size_t)enc->coded_width * enc->coded_height;
    size_t chroma_size = (size_t)(enc->coded_width / 2) * (enc->coded_height / 2);
    luma_size *= bps;
    chroma_size *= bps;

    enc->src_y = malloc(luma_size);
    enc->src_cb = malloc(chroma_size);
    enc->src_cr = malloc(chroma_size);
    enc->recon_y = malloc(luma_size);
    enc->recon_cb = malloc(chroma_size);
    enc->recon_cr = malloc(chroma_size);
    enc->prev_recon_y = malloc(luma_size);
    enc->prev_recon_cb = malloc(chroma_size);
    enc->prev_recon_cr = malloc(chroma_size);

    size_t num_cus = (size_t)(enc->width_ctu * 2) * (enc->height_ctu * 2);
    enc->cu_skip_map = calloc(num_cus, 1);
    enc->cu_is_inter = calloc(num_cus, 1);
    enc->cu_depth = calloc(num_cus, 1);
    {
        const char *e = getenv("BC250_HEVC_CU16");
        enc->cu16 = !(e && strcmp(e, "0") == 0);
        e = getenv("BC250_HEVC_TU8");
        enc->tu8 = !(e && strcmp(e, "0") == 0);
        e = getenv("BC250_HEVC_DEADZONE");
        enc->deadzone = !(e && strcmp(e, "0") == 0);
        e = getenv("BC250_HEVC_EARLY_SKIP");
        enc->early_skip = !(e && strcmp(e, "0") == 0);

        /* Live: on for the callers is_live_caller() knows - Sunshine,
         * Steam, Gamescope, WiVRn - and BC250_HEVC_PRESET=live or quality
         * says so for anyone. On a BC-250, 1080p, three derf clips, one
         * thread, against the quality preset:
         *
         *                                   cycles    bits
         *   candidates by rough bits         -12%    +0.7%
         *   + no intra trial in P pictures   -25%    +6.8%
         *   + no 4x4 inter transforms        -32%    +8.9%
         *   + no quarter-sample motion       -42%   +15.1%
         *
         * Streaming 1080p60 with a game running, the quality preset kept up
         * with 56 frames a second and the live one with all 60, on six
         * cores. Lighter mixes - quarter samples back, 4x4 transforms back -
         * held 59-60 with nothing to spare. */
        e = getenv("BC250_HEVC_PRESET");
        enc->live = e && strcmp(e, "live") == 0 ? true
                  : e && strcmp(e, "quality") == 0 ? false
                  : is_live_caller();
        enc->rough_rd = enc->live;
        enc->intra_in_p = !enc->live;
        enc->inter_tu4 = !enc->live;
        enc->qpel = !enc->live;
        if (enc->live)
            fprintf(stderr, "[bc250-hevc] live preset: rough bits, no intra in P pictures, "
                            "8x8 inter transforms, half-sample motion\n");
    }
    enc->mv_x_map = calloc(num_cus, sizeof(int16_t));
    enc->mv_y_map = calloc(num_cus, sizeof(int16_t));

    const char *env_force_cpu = getenv("BC250_HEVC_FORCE_CPU");
    enc->force_cpu = (env_force_cpu && (strcmp(env_force_cpu, "1") == 0 || strcmp(env_force_cpu, "true") == 0));

    const char *env_debug_gpu = getenv("BC250_HEVC_GPU_DEBUG");
    enc->debug_gpu = (env_debug_gpu && (strcmp(env_debug_gpu, "1") == 0 || strcmp(env_debug_gpu, "true") == 0));

    const char *env_pipeline = getenv("BC250_HEVC_GPU_PIPELINE");
    enc->enable_gpu_pipeline = (!enc->force_cpu && env_pipeline && (strcmp(env_pipeline, "1") == 0 || strcmp(env_pipeline, "true") == 0));

    const char *env_gpu_me = getenv("BC250_HEVC_GPU_ME");
    enc->enable_gpu_me = (!enc->force_cpu && (enc->enable_gpu_pipeline || (env_gpu_me && (strcmp(env_gpu_me, "1") == 0 || strcmp(env_gpu_me, "true") == 0))));

    const char *env_gpu_trans = getenv("BC250_HEVC_GPU_TRANSFORM");
    enc->enable_gpu_transform = (!enc->force_cpu && (enc->enable_gpu_pipeline || (env_gpu_trans && (strcmp(env_gpu_trans, "1") == 0 || strcmp(env_gpu_trans, "true") == 0))));

    const char *env_gpu_quant = getenv("BC250_HEVC_GPU_QUANT");
    enc->enable_gpu_quant = (!enc->force_cpu && (enc->enable_gpu_pipeline || (env_gpu_quant && (strcmp(env_gpu_quant, "1") == 0 || strcmp(env_gpu_quant, "true") == 0))));

    const char *env_gpu_pred = getenv("BC250_HEVC_GPU_PRED");
    enc->enable_gpu_pred = (!enc->force_cpu && (enc->enable_gpu_pipeline || (env_gpu_pred && (strcmp(env_gpu_pred, "1") == 0 || strcmp(env_gpu_pred, "true") == 0))));

    const char *env_gpu_filter = getenv("BC250_HEVC_GPU_FILTER");
    enc->enable_gpu_filter = (!enc->force_cpu && (enc->enable_gpu_pipeline || (env_gpu_filter && (strcmp(env_gpu_filter, "1") == 0 || strcmp(env_gpu_filter, "true") == 0))));

    enc->gpu_mvs = calloc(num_cus, sizeof(gpu_mv_t));
    enc->num_gpu_mvs = 0;
    if (enc->enable_gpu_me) {
        fprintf(stderr, "[bc250-hevc] GPU compute motion estimation enabled (8x8 Wave64 compute shaders on 40 CUs)\n");
    }
    if (enc->enable_gpu_pipeline) {
        fprintf(stderr, "[bc250-hevc] Full GPU compute pipeline enabled (BC250_HEVC_GPU_PIPELINE=1)\n");
    }

    enc->mode_map_stride = enc->coded_width / HEVC_PU_SIZE;
    enc->luma_mode_map = malloc((size_t)enc->mode_map_stride * (enc->coded_height / HEVC_PU_SIZE));

    enc->row_buf_cap = (size_t)enc->coded_width * HEVC_CTU_SIZE * bps * 3 + 65536;
    enc->row_buf = calloc(enc->height_ctu, sizeof(*enc->row_buf));
    enc->row_len = calloc(enc->height_ctu, sizeof(*enc->row_len));
    enc->row_sad = calloc(enc->height_ctu, sizeof(*enc->row_sad));
    enc->row_ctx = calloc(enc->height_ctu, sizeof(*enc->row_ctx));
    enc->row_progress = calloc(enc->height_ctu, sizeof(*enc->row_progress));
    enc->row_waiters = calloc(enc->height_ctu, sizeof(*enc->row_waiters));
    if (enc->row_buf)
        for (uint32_t r = 0; r < enc->height_ctu; r++) enc->row_buf[r] = malloc(enc->row_buf_cap);
    enc->hpel_stride = (int)enc->coded_width + 2 * HPEL_MARGIN;
    {
        const size_t rows = enc->coded_height + 2 * HPEL_MARGIN;
        for (int i = 0; i < 4; i++) enc->hpel[i] = malloc((size_t)enc->hpel_stride * rows * bps);
        enc->hpel_tmp = malloc((size_t)enc->hpel_stride * (rows + 7) * sizeof(int32_t));
    }
    enc->dl_y = malloc((size_t)width * height * bps);
    enc->dl_uv = malloc((size_t)(width / 2) * (height / 2) * 2 * bps);
    enc->last_rows = malloc(((size_t)height / 8 + (size_t)height / 16 + 2) * width * bps);

    enc->slice_rbsp_cap = luma_size + 65536;
    enc->slice_rbsp = malloc(enc->slice_rbsp_cap);

    /* Four by default, measured rather than guessed.
     *
     * On a BC-250 at 1920x1080 at 60 fps, testsrc, 8 Mbit/s requested:
     *    1 slice    78.2 fps   46.41 dB   4.09 Mbit/s
     *    4 slices  111.2 fps   45.83 dB   3.85 Mbit/s
     *    8 slices  118.9 fps   45.63 dB   3.78 Mbit/s
     *   16 slices  138.7 fps   44.74 dB   3.31 Mbit/s
     * Prediction restarts at every slice boundary, so more slices cost
     * quality. Four buys 42% more speed for half a dB, which on a box whose
     * job is streaming a game while the game is running is a trade worth
     * making; sixteen gives up too much for the rest. BC250_HEVC_SLICES
     * overrides it, and 1 restores exactly the old single-slice bitstream. */
    {
        const char *e = getenv("BC250_HEVC_WPP");
        enc->wpp = !(e && strcmp(e, "0") == 0);
    }
    /* One thread per processor unless BC250_HEVC_THREADS (or the
     * driver-wide BC250_MAX_CPU_THREADS) says fewer. */
    {
        const char *e = getenv("BC250_HEVC_THREADS");
        if (!e || !*e) e = getenv("BC250_MAX_CPU_THREADS");
        bool valid_override = false;
        int n = (int)sysconf(_SC_NPROCESSORS_ONLN);
        if (e && *e) {
            char *end = NULL;
            errno = 0;
            long parsed = strtol(e, &end, 10);
            if (errno == 0 && end != e && *end == '\0' && parsed >= 1) {
                n = (parsed > WORKER_POOL_MAX_THREADS) ? WORKER_POOL_MAX_THREADS : (int)parsed;
                valid_override = true;
            }
        }
        if (n < 1) n = 1;
        if (n > WORKER_POOL_MAX_THREADS) n = WORKER_POOL_MAX_THREADS;
        if (!valid_override) {
            /* Measured on the BC-250's 12-thread Zen 2 APU: at 1080p60 four
             * wavefront workers are fastest and use the least total CPU, but
             * above 1080p the wider row-dependency graph has enough useful
             * parallelism that eight workers are needed for near/real-time
             * throughput (1440p60: ~66 fps vs ~52 fps). Twelve workers only
             * add wake/dispatch churn. Keep explicit
             * BC250_HEVC_THREADS/BC250_MAX_CPU_THREADS overrides untouched. */
            int default_cap = ((uint64_t)width * (uint64_t)height > 1920ull * 1080ull) ? 8 : 4;
            if (n > default_cap) n = default_cap;
        }
        enc->threads = n;
    }
    /* With the wavefront the rows run in parallel without cutting the
     * picture into slices, and every slice boundary is prediction lost. */
    enc->num_slices = enc->wpp ? 1 : 4;
    if (enc->num_slices > (int)enc->height_ctu) enc->num_slices = (int)enc->height_ctu;
    {
        long n = bc250_env_long("BC250_HEVC_SLICES", 1, HEVC_MAX_SLICES, (long)enc->num_slices);
        enc->num_slices = (int)n;
        if (enc->num_slices > (int)enc->height_ctu) enc->num_slices = (int)enc->height_ctu;
    }
    {
        size_t per = luma_size / (size_t)enc->num_slices + 262144;
        for (int i = 0; i < enc->num_slices; i++) enc->slice_buf[i] = malloc(per);
        enc->slice_buf_cap = per;
    }

    enc->scratch_out_cap = luma_size + 131072;
    enc->scratch_out = malloc(enc->scratch_out_cap);

    if (!enc->src_y || !enc->src_cb || !enc->src_cr ||
        !enc->recon_y || !enc->recon_cb || !enc->recon_cr ||
        !enc->prev_recon_y || !enc->prev_recon_cb || !enc->prev_recon_cr ||
        !enc->cu_skip_map || !enc->cu_is_inter || !enc->cu_depth || !enc->mv_x_map || !enc->mv_y_map ||
        !enc->luma_mode_map || !enc->dl_y || !enc->dl_uv || !enc->last_rows ||
        !enc->slice_rbsp || !enc->scratch_out ||
        !enc->hpel[0] || !enc->hpel[1] || !enc->hpel[2] || !enc->hpel[3] || !enc->hpel_tmp ||
        !enc->row_buf || !enc->row_len || !enc->row_sad || !enc->row_ctx || !enc->row_progress || !enc->row_waiters ||
        !enc->row_buf[enc->height_ctu - 1]) {
        hevc_encoder_destroy(enc);
        return NULL;
    }

    const char *hevc_backend = getenv("BC250_HEVC_BACKEND");
    if (hevc_backend && (strcmp(hevc_backend, "x265") == 0 || strcmp(hevc_backend, "cpu") == 0)) {
        enc->x265 = hevc_x265_create();
        if (enc->x265) {
            fprintf(stderr, "[bc250-hevc] Encoder initialized: %ux%u, profile %d, backend=x265 (CPU libx265)\n",
                    width, height, bit_depth > 8 ? 2 : 1);
        }
    }

    return enc;
}

void hevc_encoder_set_force_idr(hevc_encoder_t *encoder)
{
    if (encoder) encoder->force_idr = true;
}

void hevc_encoder_set_gop_size(hevc_encoder_t *encoder, uint32_t gop_size)
{
    if (encoder && gop_size >= 1) encoder->gop_size = gop_size;
}

uint32_t hevc_encoder_get_gop_size(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->gop_size : 30;
}

void hevc_encoder_set_qp(hevc_encoder_t *encoder, int qp)
{
    if (encoder) {
        if (qp < 0) qp = 0;
        if (qp > 51) qp = 51;
        if (qp != encoder->qp_hint_applied) {
            encoder->rc.base_qp = qp;
            encoder->rc.current_qp = qp;
            encoder->qp_hint_applied = qp;
        }
        encoder->qp = qp;
    }
}

void hevc_encoder_set_cbr_intent(hevc_encoder_t *encoder, bool cbr_intent)
{
    if (encoder) {
        encoder->cbr_intent = cbr_intent;
    }
}

void hevc_encoder_set_icq_quality(hevc_encoder_t *encoder, int quality)
{
    if (encoder) {
        encoder->icq_quality = (quality > 0 && quality <= 51) ? quality : 0;
    }
}

void hevc_encoder_set_video_signal_from_sps(hevc_encoder_t *encoder,
                                            const uint8_t *data, size_t size)
{
    if (!encoder || !data || size == 0) return;
    hevc_sps_t parsed = {0};
    if (!hevc_parse_sps_video_signal(data, size, &parsed)) return;

    hevc_vui_signal_t next = {
        .video_signal_type_present = true,
        .video_format = parsed.video_format,
        .video_full_range = parsed.video_full_range,
        .colour_description_present = parsed.colour_description_present,
        .colour_primaries = parsed.colour_primaries,
        .transfer_characteristics = parsed.transfer_characteristics,
        .matrix_coeffs = parsed.matrix_coeffs,
    };
    if (memcmp(&encoder->vui, &next, sizeof(next)) != 0) {
        encoder->vui = next;
        if (encoder->has_ref) encoder->force_idr = true;
    }
}

int hevc_encoder_get_qp(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->qp : 27;
}

void hevc_encoder_set_bitrate(hevc_encoder_t *encoder, uint32_t bitrate)
{
    if (encoder && bitrate > 0 && bitrate != encoder->rc.target_bitrate) {
        encoder->bitrate = bitrate;
        rc_update_bitrate(&encoder->rc, bitrate, encoder->width, encoder->height);
    }
}

uint32_t hevc_encoder_get_bitrate(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->bitrate : 0;
}

void hevc_encoder_set_fps(hevc_encoder_t *encoder, uint32_t fps)
{
    if (encoder && fps > 0 && fps != encoder->fps) {
        encoder->fps = fps;
        rc_init(&encoder->rc, encoder->rc.mode, encoder->rc.target_bitrate,
                (double)fps, encoder->width, encoder->height);
        if (encoder->rc.mode != RC_CQP && encoder->rc.base_qp + 4 <= encoder->rc.qp_max) {
            encoder->rc.base_qp += 4;
            encoder->rc.current_qp = encoder->rc.base_qp;
        }
    }
}

uint32_t hevc_encoder_get_fps(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->fps : 30;
}

void hevc_encoder_set_rc_mode(hevc_encoder_t *encoder, rc_mode_t mode)
{
    if (encoder) {
        encoder->rc.mode = mode;
        if (mode == RC_LOW_LATENCY) {
            encoder->rc.buffer_size = encoder->rc.target_bits_per_frame * 2;
        } else if (mode == RC_CBR || mode == RC_VBR) {
            encoder->rc.buffer_size = encoder->rc.target_bitrate;
        }
        if (encoder->rc.buffer_size < 1000) encoder->rc.buffer_size = 1000;
        encoder->rc.buffer_fullness = encoder->rc.buffer_size / 2;
        encoder->rc.error_integral = 0;
    }
}

rc_mode_t hevc_encoder_get_rc_mode(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->rc.mode : RC_CQP;
}

void hevc_encoder_pace_frame(hevc_encoder_t *encoder)
{
    if (!encoder || !encoder->rc.pacing.pacing_enabled) return;
    uint32_t delay_us = rc_calculate_pacing_delay_us(&encoder->rc);
    if (delay_us > 0) {
        struct timespec req = {
            .tv_sec = (time_t)(delay_us / 1000000ULL),
            .tv_nsec = (long)((delay_us % 1000000ULL) * 1000ULL)
        };
        nanosleep(&req, NULL);
    }
}

uint32_t hevc_encoder_get_last_frame_sad(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->last_frame_sad : 0;
}

void hevc_encoder_set_quality_level(hevc_encoder_t *encoder, uint32_t quality_level)
{
    if (encoder) {
        if (quality_level < 1) quality_level = 1;
        if (quality_level > 7) quality_level = 7;
        encoder->quality_level = quality_level;
        rc_set_quality_level(&encoder->rc, quality_level);
    }
}

uint32_t hevc_encoder_get_quality_level(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->quality_level : 4;
}

void hevc_encoder_set_max_frame_size(hevc_encoder_t *encoder, uint32_t max_frame_bits)
{
    if (encoder) {
        encoder->max_frame_bits = max_frame_bits;
        rc_set_max_frame_size(&encoder->rc, max_frame_bits);
    }
}

uint32_t hevc_encoder_get_max_frame_size(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->max_frame_bits : 0;
}

int hevc_encoder_get_bit_depth(const hevc_encoder_t *encoder)
{
    return encoder ? encoder->bit_depth : 8;
}

/* The encoder gives the GPU no work, so there is nothing for a governor to
 * move off it: the tier is always the first. */
int hevc_encoder_get_governor_tier(const hevc_encoder_t *encoder)
{
    (void)encoder;
    return 0;
}

void hevc_encoder_destroy(hevc_encoder_t *encoder)
{
    if (!encoder) return;
    free(encoder->src_y); free(encoder->src_cb); free(encoder->src_cr);
    free(encoder->recon_y); free(encoder->recon_cb); free(encoder->recon_cr);
    free(encoder->prev_recon_y); free(encoder->prev_recon_cb); free(encoder->prev_recon_cr);
    free(encoder->cu_skip_map);
    free(encoder->cu_is_inter);
    free(encoder->cu_depth);
    free(encoder->mv_x_map);
    free(encoder->mv_y_map);
    free(encoder->luma_mode_map);
    free(encoder->dl_y); free(encoder->dl_uv);
    free(encoder->last_rows);
    for (int i = 0; i < encoder->num_slices; i++) free(encoder->slice_buf[i]);
    free(encoder->slice_rbsp);
    free(encoder->scratch_out);
    free(encoder->gpu_mvs);
    for (int i = 0; i < 4; i++) free(encoder->hpel[i]);
    if (encoder->row_buf)
        for (uint32_t r = 0; r < encoder->height_ctu; r++) free(encoder->row_buf[r]);
    free(encoder->row_buf); free(encoder->row_len); free(encoder->row_sad);
    free(encoder->row_ctx); free((void *)encoder->row_progress);
    free((void *)encoder->row_waiters);
    worker_pool_destroy(encoder->pool);
    free(encoder->hpel_tmp);
    if (encoder->x265) {
        hevc_x265_destroy(encoder->x265);
    }
    free(encoder->x265_y);
    free(encoder->x265_uv);
    free(encoder);
}

/* ============================================================================
 * Per-CU encoding
 * ==========================================================================*/

static const int pu_off_x[4] = { 0, 4, 0, 4 };
static const int pu_off_y[4] = { 0, 0, 4, 4 };

static int any_nonzero16(const int16_t *c) {
    for (int i = 0; i < 16; i++) if (c[i]) return 1;
    return 0;
}

typedef struct {
    int16_t x;
    int16_t y;
} hevc_mv_t;

static inline uint32_t hevc_cu_rank(uint32_t width_ctu, int cux, int cuy) {
    uint32_t ctu_col = (uint32_t)cux / 2;
    uint32_t ctu_row = (uint32_t)cuy / 2;
    uint32_t cu_sub = ((uint32_t)cuy & 1) * 2 + ((uint32_t)cux & 1);
    return (ctu_row * width_ctu + ctu_col) * 4 + cu_sub;
}

static inline bool hevc_cu_is_available(uint32_t width_ctu, uint32_t height_ctu,
                                        int cur_cux, int cur_cuy,
                                        int nb_cux, int nb_cuy, int cuy_min)
{
    if (nb_cux < 0 || nb_cuy < cuy_min) return false;
    if (nb_cux >= (int)(width_ctu * 2) || nb_cuy >= (int)(height_ctu * 2)) return false;
    uint32_t cur_rank = hevc_cu_rank(width_ctu, cur_cux, cur_cuy);
    uint32_t nb_rank = hevc_cu_rank(width_ctu, nb_cux, nb_cuy);
    return nb_rank < cur_rank;
}

/* Derives spatial merge candidates matching ITU-T H.265 Section 8.5.3.2.2.
 * Output cand_mvs has exactly 5 candidates (padded with (0,0)), in 1/4-pel units.
 * All candidates are strictly derived from spatial neighbors or zero-vectors,
 * ensuring 100% bit-exact candidate derivation matching hardware decoders. */
static int derive_merge_candidates_n(int cuy_min, const hevc_encoder_t *enc,
                                     int cux, int cuy, int n,
                                     hevc_mv_t cand_mvs[5]){
    uint32_t w_cu = enc->width_ctu * 2;

    hevc_mv_t spatial_cand[5];
    int num_spatial = 0;

    /* 1. Candidate A1 (Left): (cux - 1, cuy) */
    bool a1_has_inter = false;
    hevc_mv_t mv_a1 = {0, 0};
    if (hevc_cu_is_available(enc->width_ctu, enc->height_ctu, cux, cuy, cux - 1, cuy + n - 1, cuy_min)) {
        uint32_t a1_idx = (uint32_t)(cuy + n - 1) * w_cu + (uint32_t)(cux - 1);
        if (enc->cu_is_inter[a1_idx]) {
            a1_has_inter = true;
            mv_a1.x = enc->mv_x_map[a1_idx];
            mv_a1.y = enc->mv_y_map[a1_idx];
            spatial_cand[num_spatial++] = mv_a1;
        }
    }

    /* 2. Candidate B1 (Above): (cux, cuy - 1) */
    bool b1_has_inter = false;
    hevc_mv_t mv_b1 = {0, 0};
    if (hevc_cu_is_available(enc->width_ctu, enc->height_ctu, cux, cuy, cux + n - 1, cuy - 1, cuy_min)) {
        uint32_t b1_idx = (uint32_t)(cuy - 1) * w_cu + (uint32_t)(cux + n - 1);
        if (enc->cu_is_inter[b1_idx]) {
            b1_has_inter = true;
            mv_b1.x = enc->mv_x_map[b1_idx];
            mv_b1.y = enc->mv_y_map[b1_idx];
            /* Pruning: B1 against A1 */
            if (!a1_has_inter || mv_b1.x != mv_a1.x || mv_b1.y != mv_a1.y) {
                spatial_cand[num_spatial++] = mv_b1;
            }
        }
    }

    /* 3. Candidate B0 (Above-Right): (cux + 1, cuy - 1) */
    hevc_mv_t mv_b0 = {0, 0};
    if (hevc_cu_is_available(enc->width_ctu, enc->height_ctu, cux, cuy, cux + n, cuy - 1, cuy_min)) {
        uint32_t b0_idx = (uint32_t)(cuy - 1) * w_cu + (uint32_t)(cux + n);
        if (enc->cu_is_inter[b0_idx]) {
            mv_b0.x = enc->mv_x_map[b0_idx];
            mv_b0.y = enc->mv_y_map[b0_idx];
            /* Pruning: B0 against B1 */
            if (!b1_has_inter || mv_b0.x != mv_b1.x || mv_b0.y != mv_b1.y) {
                spatial_cand[num_spatial++] = mv_b0;
            }
        }
    }

    /* 4. Candidate A0 (Below-Left): (cux - 1, cuy + 1) */
    hevc_mv_t mv_a0 = {0, 0};
    if (hevc_cu_is_available(enc->width_ctu, enc->height_ctu, cux, cuy, cux - 1, cuy + n, cuy_min)) {
        uint32_t a0_idx = (uint32_t)(cuy + n) * w_cu + (uint32_t)(cux - 1);
        if (enc->cu_is_inter[a0_idx]) {
            mv_a0.x = enc->mv_x_map[a0_idx];
            mv_a0.y = enc->mv_y_map[a0_idx];
            /* Pruning: A0 against A1 */
            if (!a1_has_inter || mv_a0.x != mv_a1.x || mv_a0.y != mv_a1.y) {
                spatial_cand[num_spatial++] = mv_a0;
            }
        }
    }

    /* 5. Candidate B2 (Above-Left): (cux - 1, cuy - 1) */
    if (num_spatial < 4) {
        if (hevc_cu_is_available(enc->width_ctu, enc->height_ctu, cux, cuy, cux - 1, cuy - 1, cuy_min)) {
            uint32_t b2_idx = (uint32_t)(cuy - 1) * w_cu + (uint32_t)(cux - 1);
            if (enc->cu_is_inter[b2_idx]) {
                hevc_mv_t mv_b2;
                mv_b2.x = enc->mv_x_map[b2_idx];
                mv_b2.y = enc->mv_y_map[b2_idx];
                /* Pruning: B2 against A1 and B1 */
                if ((!a1_has_inter || mv_b2.x != mv_a1.x || mv_b2.y != mv_a1.y) &&
                    (!b1_has_inter || mv_b2.x != mv_b1.x || mv_b2.y != mv_b1.y)) {
                    spatial_cand[num_spatial++] = mv_b2;
                }
            }
        }
    }

    int num_cand = 0;
    for (int i = 0; i < num_spatial && num_cand < 5; i++) {
        cand_mvs[num_cand++] = spatial_cand[i];
    }

    while (num_cand < 5) {
        cand_mvs[num_cand].x = 0;
        cand_mvs[num_cand].y = 0;
        num_cand++;
    }

    return num_cand;
}

/* The 8x8 CU case, which is every CU but a whole-CTU skip. */
static inline int derive_merge_candidates(int cuy_min, const hevc_encoder_t *enc,
                                          int cux, int cuy, hevc_mv_t cand_mvs[5])
{
    return derive_merge_candidates_n(cuy_min, enc, cux, cuy, 1, cand_mvs);
}

/* ============================================================================
 * Frame entry point
 * ==========================================================================*/

/* Core encode: assumes encoder->dl_y / encoder->dl_uv (real width x height,
 * NV12: dl_y row-pitch == width, dl_uv row-pitch == width with Cb/Cr
 * interleaved) are already populated. Both hevc_encoder_encode_frame()
 * (GPU-surface readback) and hevc_encoder_encode_raw() (direct host
 * pointers, no GPU involved - see encoder_h265.h) fill those in their own
 * way and then share everything from here on. */
/* Split NV12's interleaved chroma into separate Cb and Cr planes.
 *
 * This ran one byte at a time: 518400 iterations per 1080p frame, inside
 * encode_core(), which the profiler put at the top of the HEVC encode once
 * the surface readback had been dealt with. PSHUFB gathers the even bytes
 * into one half of a register and the odd bytes into the other, so sixteen
 * samples of each plane come out per pair of loads.
 *
 * Runtime-dispatched like cpu_simd_me.c, and the scalar tail keeps widths
 * that are not a multiple of sixteen working.
 */
#if defined(__x86_64__) || defined(_M_X64)
__attribute__((target("ssse3")))
static void deinterleava_uv_ssse3(uint8_t *cb, uint8_t *cr,
                                  const uint8_t *uv, size_t n) {
    const __m128i sh = _mm_setr_epi8(0, 2, 4, 6, 8, 10, 12, 14,
                                     1, 3, 5, 7, 9, 11, 13, 15);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i a = _mm_loadu_si128((const __m128i *)(uv + 2 * i));
        __m128i b = _mm_loadu_si128((const __m128i *)(uv + 2 * i + 16));
        a = _mm_shuffle_epi8(a, sh);
        b = _mm_shuffle_epi8(b, sh);
        _mm_storeu_si128((__m128i *)(cb + i), _mm_unpacklo_epi64(a, b));
        _mm_storeu_si128((__m128i *)(cr + i), _mm_unpackhi_epi64(a, b));
    }
    for (; i < n; i++) { cb[i] = uv[2 * i]; cr[i] = uv[2 * i + 1]; }
}
#endif

static void deinterleava_uv(uint8_t *cb, uint8_t *cr, const uint8_t *uv, size_t n) {
#if defined(__x86_64__) || defined(_M_X64)
    static int ha_ssse3 = -1;
    if (ha_ssse3 < 0) ha_ssse3 = __builtin_cpu_supports("ssse3") ? 1 : 0;
    if (ha_ssse3) { deinterleava_uv_ssse3(cb, cr, uv, n); return; }
#endif
    for (size_t i = 0; i < n; i++) { cb[i] = uv[2 * i]; cr[i] = uv[2 * i + 1]; }
}

/* ============================================================================
 * Inter prediction: what does not depend on the sample depth
 * ==========================================================================*/

/* Whether the CU at (nb_cux, nb_cuy) is there to lend its motion: coded
 * already, in this slice, and inter. 6.4.2 counts an intra neighbour as
 * unavailable for motion. */
static inline bool motion_available(const hevc_encoder_t *enc, int cuy_min,
                                    int cux, int cuy, int nb_cux, int nb_cuy)
{
    if (!hevc_cu_is_available(enc->width_ctu, enc->height_ctu, cux, cuy,
                              nb_cux, nb_cuy, cuy_min))
        return false;
    return enc->cu_is_inter[(uint32_t)nb_cuy * enc->width_ctu * 2 + (uint32_t)nb_cux] != 0;
}

static inline hevc_mv_t motion_at(const hevc_encoder_t *enc, int cux, int cuy)
{
    const uint32_t i = (uint32_t)cuy * enc->width_ctu * 2 + (uint32_t)cux;
    hevc_mv_t m = { enc->mv_x_map[i], enc->mv_y_map[i] };
    return m;
}

/* 8.5.3.2.6 and 8.5.3.2.7 for this encoder's only prediction unit shape, an
 * 8x8 2Nx2N CU, with one reference picture and no temporal candidate.
 *
 * With every neighbour pointing at the same picture, the spec's second,
 * scaled pass over each group finds exactly what the first one found, so
 * it reduces to this: A is the first of A0, A1 with motion; B the first of
 * B0, B1, B2. When neither A0 nor A1 is even there (isScaledFlag 0), A
 * takes B's vector and B is looked for again - the same one - so the list
 * collapses to B alone. A duplicate is dropped, and zeros fill the list to
 * two. */
static void derive_amvp_candidates(int cuy_min, const hevc_encoder_t *enc,
                                   int cux, int cuy, hevc_mv_t out[2])
{
    const bool a0 = motion_available(enc, cuy_min, cux, cuy, cux - 1, cuy + 1);
    const bool a1 = motion_available(enc, cuy_min, cux, cuy, cux - 1, cuy);
    bool has_a = false, has_b = false;
    hevc_mv_t mv_a = { 0, 0 }, mv_b = { 0, 0 };
    if (a0)      { has_a = true; mv_a = motion_at(enc, cux - 1, cuy + 1); }
    else if (a1) { has_a = true; mv_a = motion_at(enc, cux - 1, cuy); }

    static const int bx[3] = { 1, 0, -1 };
    for (int k = 0; k < 3 && !has_b; k++) {
        if (motion_available(enc, cuy_min, cux, cuy, cux + bx[k], cuy - 1)) {
            has_b = true;
            mv_b = motion_at(enc, cux + bx[k], cuy - 1);
        }
    }
    if (!a0 && !a1) {
        /* isScaledFlag 0: A takes B, and B found again is B. */
        has_a = has_b;
        mv_a = mv_b;
    }

    int n = 0;
    if (has_a) out[n++] = mv_a;
    if (has_b && !(has_a && mv_a.x == mv_b.x && mv_a.y == mv_b.y)) out[n++] = mv_b;
    while (n < 2) { out[n].x = 0; out[n].y = 0; n++; }
}

/* Rough bit counts, for choosing between candidates, not for the rate
 * control. One motion vector component in quarter samples, as mvd_coding()
 * spends it: greater0, greater1, an order-1 Exp-Golomb remainder, a sign. */
static inline int mvd_bits(int d)
{
    const unsigned a = (unsigned)(d < 0 ? -d : d);
    if (a == 0) return 1;
    if (a == 1) return 3;
    return 3 + 2 * (31 - __builtin_clz((a - 2) / 2 + 1)) + 2;
}

/* Bits a quantized 4x4 block costs, roughly: where the last coefficient
 * is, a significance flag up to it, and per coefficient a sign and its
 * size. */
static int coeff_bits(const int16_t c[16])
{
    int last = -1, bits = 0;
    for (int i = 15; i >= 0; i--) if (c[i]) { last = i; break; }
    if (last < 0) return 0;
    bits = 4 + last;
    for (int i = 0; i <= last; i++) {
        const int a = c[i] < 0 ? -c[i] : c[i];
        if (a) bits += 2 + (a > 1 ? 1 + 2 * (31 - __builtin_clz((unsigned)a)) : 0);
    }
    return bits;
}

/* The Lagrange multipliers for this frame's QP: for sums of squared errors
 * (0.57 * 2^((QP-12)/3), HM's value for P pictures) and for sums of absolute
 * differences, its square root. Eight-bit units: the ten-bit path scales
 * its distortions down before comparing. Fixed point, eight fraction bits. */
static inline int64_t lambda_sse_q8(int qp)
{
    return (int64_t)(0.57 * pow(2.0, (qp - 12) / 3.0) * 256.0 + 0.5);
}

static inline int lambda_sad_q8(int qp)
{
    return (int)(sqrt(0.57 * pow(2.0, (qp - 12) / 3.0)) * 256.0 + 0.5);
}

/* What an 8x8 CU of a P picture was decided to be. */
enum { CU_SKIP, CU_MERGE, CU_AMVP, CU_INTRA };

/* Everything that touches samples, once per bit depth. */
#define BIT_DEPTH 8
#include "hevc_pixel.h"
#include "hevc_enc_template.c"
#undef BIT_DEPTH

#define BIT_DEPTH 10
#include "hevc_pixel.h"
#include "hevc_enc_template.c"
#undef BIT_DEPTH

/* Waiting for row `row` to reach `need` CTUs: spin briefly, then sleep on
 * the row's progress until wpp_publish() wakes it.
 *
 * ⚠️ It used to spin and then sched_yield() in a loop. That gives nothing
 * away: the thread stays runnable and is scheduled straight back, so a
 * waiting row kept its core busy. On a BC-250 streaming 1080p60 with a game
 * running, the encoder kept twelve cores busy for 33 frames a second; with
 * these waits, and its threads asleep between pictures instead of in
 * OpenMP's spin, six for 56.
 *
 * No wake-up is lost: the waiter counts itself before reading the progress
 * again, and the publisher stores the progress before reading the count, so
 * one of the two sees the other (both sequentially consistent). FUTEX_WAIT
 * itself returns at once if the progress has moved since it was read. */
#define WPP_SPIN 256

static void wpp_wait(hevc_encoder_t *e, int row, int need)
{
    atomic_int *p = &e->row_progress[row];
    for (int i = 0; i < WPP_SPIN; i++) {
        if (atomic_load_explicit(p, memory_order_acquire) >= need) return;
        _mm_pause();
    }
    const char *sync_mode = getenv("BC250_HEVC_SYNC");
    if (sync_mode && strcmp(sync_mode, "spin") == 0) {
        while (atomic_load_explicit(p, memory_order_acquire) < need) {
            _mm_pause();
        }
        return;
    }
    atomic_fetch_add(&e->row_waiters[row], 1);
    int v;
    while ((v = atomic_load(p)) < need)
        syscall(SYS_futex, (int *)p, FUTEX_WAIT_PRIVATE, v, NULL, NULL, 0);
    atomic_fetch_sub(&e->row_waiters[row], 1);
}

static void wpp_publish(hevc_encoder_t *e, int row, int value)
{
    atomic_store(&e->row_progress[row], value);
    if (atomic_load(&e->row_waiters[row]))
        syscall(SYS_futex, (int *)&e->row_progress[row], FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

/* ============================================================================
 * Wavefront parallel processing
 * ==========================================================================*/

/* Emulation prevention over a run of RBSP bytes, continuing the zero count
 * across calls, so that a slice's data can be escaped row by row and each
 * row's escaped size known - the entry points count escaped bytes (7.4.7.1).
 * `out` may be NULL to count only. Returns the bytes written. */
static size_t ebsp_escape(const uint8_t *in, size_t n, uint8_t *out, int *zeros)
{
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t b = in[i];
        if (*zeros >= 2 && b <= 3) {
            if (out) out[o] = 0x03;
            o++;
            *zeros = 0;
        }
        if (out) out[o] = b;
        o++;
        *zeros = b == 0 ? *zeros + 1 : 0;
    }
    return o;
}

/* One CTU row of a WPP picture, into its own substream.
 *
 * The row waits for the one above to be two CTUs ahead: a CTU reads the
 * CTU above and to the right of it - intra reference samples, the B0 merge
 * and AMVP candidates. Its CABAC contexts start from those the row above had
 * after its second CTU (9.3.1: the synchronization), or fresh on the first
 * row of a slice, where the CTU above-right is in another slice. */
static void encode_wpp_row(hevc_encoder_t *e, int row, int r0, int r1, bool is_idr, bool ten_bit)
{
    const int w = (int)e->width_ctu;
    const int y_min = r0 * HEVC_CTU_SIZE;
    bitstream_t bs;
    bs_init(&bs, e->row_buf[row], e->row_buf_cap);
    hevc_cabac_t cab;
    hevc_cabac_init(&cab, &bs);
    uint32_t sad = 0;

    if (row == r0 || w < 2) {
        hevc_cabac_reset_contexts(&cab, e->qp, is_idr ? 2 : 1);
    } else {
        wpp_wait(e, row - 1, 2);
        memcpy(cab.ctx, e->row_ctx[row - 1], sizeof(cab.ctx));
    }
    hevc_cabac_start(&cab);

    for (int col = 0; col < w; col++) {
        if (row > r0) {
            wpp_wait(e, row - 1, col + 2 < w ? col + 2 : w);
        }
        if (ten_bit) encode_ctu_10(e, &cab, col, row, is_idr, y_min, &sad);
        else         encode_ctu_8(e, &cab, col, row, is_idr, y_min, &sad);
        if (col == 1) memcpy(e->row_ctx[row], cab.ctx, sizeof(cab.ctx));

        const bool last_of_slice = row == r1 - 1 && col == w - 1;
        hevc_cabac_encode_terminate(&cab, last_of_slice ? 1 : 0);   /* end_of_slice_segment_flag */
        if (!last_of_slice && col == w - 1) {
            hevc_cabac_encode_terminate(&cab, 1);                   /* end_of_subset_one_bit */
        }
        wpp_publish(e, row, col + 1);
    }
    hevc_cabac_finish(&cab);
    bs_rbsp_trailing_bits(&bs);   /* byte_alignment(), or the slice's trailing bits */
    e->row_len[row] = bs_bytes_written(&bs);
    e->row_sad[row] = sad;
}

/* The rows of a WPP picture, taken one at a time in increasing order by
 * whichever thread is free: a row only ever waits for one that a thread
 * already has. */
typedef struct {
    hevc_encoder_t *e;
    atomic_int next;
    int rows, ns;
    bool is_idr, ten_bit;
} wpp_job_t;

static void *wpp_worker(void *arg)
{
    wpp_job_t *j = arg;
    for (;;) {
        const int r = atomic_fetch_add_explicit(&j->next, 1, memory_order_relaxed);
        if (r >= j->rows) return NULL;
        const uint32_t ctu_rows = (uint32_t)j->rows;
        const int ns = j->ns;
        int s = 0;
        while (s + 1 < ns && (uint32_t)r >= (uint32_t)(((uint64_t)ctu_rows * (uint32_t)(s + 1)) / (uint32_t)ns)) s++;
        const int r0 = (int)(((uint64_t)ctu_rows * (uint32_t)s) / (uint32_t)ns);
        const int r1 = (int)(((uint64_t)ctu_rows * (uint32_t)(s + 1)) / (uint32_t)ns);
        encode_wpp_row(j->e, r, r0, r1, j->is_idr, j->ten_bit);
    }
}

/* Slices without the wavefront, each on its own thread. */
typedef struct {
    hevc_encoder_t *e;
    int ns;
    uint32_t ctu_rows, bit_address;
    int slice_qp_delta;
    bool is_idr, ten_bit;
} slice_job_t;

static void encode_slices(void *arg, int begin, int end);

static size_t maybe_append_filler_hevc(hevc_encoder_t *encoder, size_t total_written)
{
    if (!encoder->cbr_intent ||
        (encoder->rc.mode != RC_CBR && encoder->rc.mode != RC_LOW_LATENCY)) {
        return total_written;
    }

    uint32_t target_bytes = (encoder->rc.target_bits_per_frame + 7) / 8;
    /* With the rate model the stream's account decides, the way a real
     * buffer would: fill only what brings the debt back to zero. Filling
     * every small picture up to one picture's budget, while the large ones
     * stay large, put CBR 4-9% over its bitrate (and 34-57% with the old
     * loop). */
    if (encoder->rc.model) {
        const double want = (double)encoder->rc.target_bits_per_frame - encoder->rc.debt;
        target_bytes = want > 0.0 ? (uint32_t)(want / 8.0) : 0;
    }
    if (target_bytes <= total_written) {
        return total_written;
    }

    size_t shortfall = (size_t)target_bytes - total_written;
    if (shortfall < BS_HEVC_FILLER_MIN_NAL_SIZE) {
        return total_written;
    }

    size_t ff_count = shortfall - BS_HEVC_FILLER_MIN_NAL_SIZE;
    if (total_written + shortfall > encoder->scratch_out_cap) {
        size_t new_cap = total_written + shortfall + 131072;
        uint8_t *new_buf = realloc(encoder->scratch_out, new_cap);
        if (new_buf) {
            encoder->scratch_out = new_buf;
            encoder->scratch_out_cap = new_cap;
        } else {
            return total_written;
        }
    }

    size_t written = bs_write_filler_hevc(encoder->scratch_out + total_written,
                                          encoder->scratch_out_cap - total_written,
                                          ff_count);
    return total_written + written;
}

static void encode_slices(void *arg, int begin, int end)
{
    const slice_job_t *j = arg;
    hevc_encoder_t *encoder = j->e;
    const int ns = j->ns;
    const uint32_t ctu_rows = j->ctu_rows, bit_address = j->bit_address;
    const int slice_qp_delta = j->slice_qp_delta;
    const bool is_idr = j->is_idr, ten_bit = j->ten_bit;
    for (int s = begin; s < end; s++) {
        uint32_t r0 = (uint32_t)(((uint64_t)ctu_rows * (uint32_t)s) / (uint32_t)ns);
        uint32_t r1 = (uint32_t)(((uint64_t)ctu_rows * (uint32_t)(s + 1)) / (uint32_t)ns);
        int y_min = (int)(r0 * HEVC_CTU_SIZE);
        uint32_t sad = 0;

        bitstream_t slice_bs;
        bs_init(&slice_bs, encoder->slice_buf[s], encoder->slice_buf_cap);

        bs_write1(&slice_bs, s == 0 ? 1 : 0);   /* first_slice_segment_in_pic_flag */
        if (is_idr) {
            bs_write1(&slice_bs, 1);            /* no_output_of_prior_pics_flag */
        }
        bs_write_ue(&slice_bs, 0);              /* slice_pic_parameter_set_id */
        /* dependent_slice_segments_enabled_flag is 0 in the PPS, so no
         * dependent_slice_segment_flag here - just the address, in
         * Ceil(Log2(PicSizeInCtbsY)) bits, per Rec. ITU-T H.265 7.3.6.1. */
        if (s != 0) {
            bs_write_u(&slice_bs, (int)bit_address, r0 * encoder->width_ctu);
        }
        bs_write_ue(&slice_bs, is_idr ? 2 : 1); /* slice_type: 2 = I, 1 = P */

        if (!is_idr) {
            bs_write_u(&slice_bs, 8, encoder->poc & 0xFF);
            bs_write1(&slice_bs, 1);
            bs_write1(&slice_bs, 0);
            bs_write_ue(&slice_bs, 0);
        }

        bs_write_se(&slice_bs, slice_qp_delta);
        bs_rbsp_trailing_bits(&slice_bs);

        hevc_cabac_t cab;
        hevc_cabac_init(&cab, &slice_bs);
        hevc_cabac_reset_contexts(&cab, encoder->qp, is_idr ? 2 : 1);
        hevc_cabac_start(&cab);

        uint32_t ctus_slice = (r1 - r0) * encoder->width_ctu;
        uint32_t k = 0;
        for (uint32_t row = r0; row < r1; row++) {
            for (uint32_t col = 0; col < encoder->width_ctu; col++) {
                if (ten_bit) encode_ctu_10(encoder, &cab, (int)col, (int)row, is_idr, y_min, &sad);
                else         encode_ctu_8(encoder, &cab, (int)col, (int)row, is_idr, y_min, &sad);
                k++;
                /* end_of_slice_segment_flag: the last CTU of THIS slice */
                hevc_cabac_encode_terminate(&cab, k == ctus_slice ? 1 : 0);
            }
        }

        hevc_cabac_finish(&cab);
        bs_rbsp_trailing_bits(&slice_bs);
        encoder->slice_len[s] = bs_bytes_written(&slice_bs);
        encoder->slice_sad[s] = sad;
    }
}

/* Whether the picture in dl_y / dl_uv has the same samples as the last
 * one, on every eighth row of each plane - what a game rendering below the
 * stream's frame rate, a still screen, or a caller repeating pictures for
 * an encoder that fell behind all give. Natural video never repeats a
 * picture to the bit. Keeps this picture's rows for the next call. 30 us at
 * 1080p. */
static bool same_as_last(hevc_encoder_t *e)
{
    const size_t row = (size_t)e->width * (e->bit_depth > 8 ? 2 : 1);
    uint8_t *keep = e->last_rows;
    bool same = e->have_last_rows;
    for (int plane = 0; plane < 2; plane++) {
        const uint8_t *p = plane ? e->dl_uv : e->dl_y;
        const uint32_t rows = plane ? e->height / 2 : e->height;
        for (uint32_t r = 0; r < rows; r += 8, keep += row) {
            if (same && memcmp(keep, p + (size_t)r * row, row) != 0) same = false;
            memcpy(keep, p + (size_t)r * row, row);
        }
    }
    e->have_last_rows = true;
    return same;
}

static int encode_core(hevc_encoder_t *encoder, uint8_t *output_buf, size_t output_size,
                       uint64_t start_ns)
{
    bool is_idr = (encoder->frame_count % encoder->gop_size == 0) || encoder->force_idr || !encoder->has_ref;
    encoder->force_idr = false;
    if (is_idr) {
        encoder->poc = 0;
    }
    /* Every picture's rows are kept, an IDR's too, for the next one. */
    const bool same = same_as_last(encoder);
    const bool still = same && !is_idr;

    /* In VBR/CBR/LOW_LATENCY mode, update QP via rate control model */
    if (encoder->rc.mode != RC_CQP) {
        int target_qp = encoder->rc.model ? rc_model_frame_qp(&encoder->rc, is_idr, still)
                                          : rc_get_frame_qp(&encoder->rc, is_idr ? 0 : encoder->last_frame_sad);
        if (target_qp >= 1 && target_qp <= 51) {
            encoder->qp = target_qp;
        }
    }
    encoder->last_frame_sad = 0;
    encoder->lambda_sse_q8 = lambda_sse_q8(encoder->qp);
    encoder->lambda_sad_q8 = lambda_sad_q8(encoder->qp);
    /* Rounding to nearest cost a fifth more bits for the same picture than
     * the dead zone does. */
    encoder->quant_round_inter = encoder->deadzone ? HEVC_QUANT_ROUND_INTER : HEVC_QUANT_ROUND_NEAREST;
    encoder->quant_round_intra = !encoder->deadzone ? HEVC_QUANT_ROUND_NEAREST
                               : is_idr ? HEVC_QUANT_ROUND_INTRA_I : HEVC_QUANT_ROUND_INTRA_P;

    const bool ten_bit = encoder->bit_depth > 8;
    if (!encoder->pool && encoder->threads > 1)
        encoder->pool = worker_pool_create(encoder->threads);
    if (ten_bit) load_source_10(encoder);
    else         load_source_8(encoder);

    size_t num_cus = (size_t)(encoder->width_ctu * 2) * (encoder->height_ctu * 2);
    memset(encoder->luma_mode_map, 0, (size_t)encoder->mode_map_stride * (encoder->coded_height / HEVC_PU_SIZE));
    memset(encoder->cu_skip_map, 0, num_cus);
    memset(encoder->cu_is_inter, 0, num_cus);
    memset(encoder->cu_depth, 0, num_cus);
    memset(encoder->mv_x_map, 0, num_cus * sizeof(int16_t));
    memset(encoder->mv_y_map, 0, num_cus * sizeof(int16_t));

    bool write_param_sets = is_idr;
    if (getenv("BC250_HEVC_REPEAT_HEADERS")) {
        write_param_sets = true;
    }
    if (write_param_sets) {
        encoder->pps_init_qp = encoder->qp;
    }
    int slice_qp_delta = encoder->qp - encoder->pps_init_qp;

    /* One slice per region of CTU rows.
     *
     * A slice is a whole number of CTU rows, so a slice boundary is also a CTU
     * row boundary - which is why the MPM derivation, which already refuses to
     * look above a CTU row, needed nothing. Everything else that reads a
     * neighbour takes y_min and stops there: the intra reference samples, the
     * merge candidates and the two CABAC contexts that ask whether the block
     * above was skipped.
     *
     * Each slice gets its own CABAC engine, its own buffer and its own SAD
     * accumulator, so nothing is shared while a slice is being encoded. That
     * is what lets the loop be handed to OpenMP.
     */
    if (!is_idr && encoder->has_ref) {
        if (ten_bit) build_hpel_10(encoder);
        else         build_hpel_8(encoder);
    }

    const int ns = encoder->num_slices;
    const uint32_t ctu_rows = encoder->height_ctu;
    uint32_t bit_address = 0;
    {
        uint32_t n = encoder->width_ctu * encoder->height_ctu;
        while ((1u << bit_address) < n) bit_address++;
    }

    /* Nothing is shared while a slice is being encoded.
     *
     * Each slice has its own CABAC engine, its own output buffer, its own SAD
     * accumulator and its own region of the reconstruction and of the mode and
     * skip maps. Every neighbour lookup stops at y_min, so no slice ever reads
     * a pixel or a mode another slice is writing. The shared reads - the source
     * planes and the previous reconstruction - are read-only for the whole
     * frame.
     */
    if (encoder->wpp) {
        for (uint32_t r = 0; r < ctu_rows; r++)
            atomic_store_explicit(&encoder->row_progress[r], 0, memory_order_relaxed);
        wpp_job_t j = { .e = encoder, .rows = (int)ctu_rows, .ns = ns, .is_idr = is_idr, .ten_bit = ten_bit };
        atomic_init(&j.next, 0);
        worker_pool_run(encoder->pool, wpp_worker, &j,
                        (int)ctu_rows < encoder->threads ? (int)ctu_rows : encoder->threads);
        for (uint32_t r = 0; r < ctu_rows; r++) encoder->last_frame_sad += encoder->row_sad[r];
    } else {
        slice_job_t j = { encoder, ns, ctu_rows, bit_address, slice_qp_delta, is_idr, ten_bit };
        worker_pool_for(encoder->pool, ns, 1, encode_slices, &j, encoder->threads);
        for (int s = 0; s < ns; s++) encoder->last_frame_sad += encoder->slice_sad[s];
    }

    size_t total = 0;
    total += write_aud_hevc(encoder->scratch_out + total, encoder->scratch_out_cap - total, is_idr);
    if (write_param_sets) {
        total += write_vps(encoder->scratch_out + total, encoder->scratch_out_cap - total,
                           encoder->bit_depth);
        total += write_sps(encoder->scratch_out + total, encoder->scratch_out_cap - total,
                            encoder->coded_width, encoder->coded_height,
                            encoder->width, encoder->height,
                            hevc_pick_level_idc(encoder->coded_width, encoder->coded_height),
                            encoder->bit_depth, encoder->tu8, &encoder->vui);
        total += write_pps(encoder->scratch_out + total, encoder->scratch_out_cap - total, encoder->qp,
                           encoder->wpp);
    }

    for (int s = 0; encoder->wpp && s < ns; s++) {
        const uint32_t r0 = (uint32_t)(((uint64_t)ctu_rows * (uint32_t)s) / (uint32_t)ns);
        const uint32_t r1 = (uint32_t)(((uint64_t)ctu_rows * (uint32_t)(s + 1)) / (uint32_t)ns);

        /* The rows' sizes once escaped: the entry points count escaped
         * bytes. The header ends in a non-zero byte - the alignment bit -
         * so the data's zero count starts from nothing. */
        size_t sizes[HEVC_WPP_MAX_ROWS], data = 0, max_size = 0;
        int zeros = 0;
        for (uint32_t r = r0; r < r1; r++) {
            sizes[r - r0] = ebsp_escape(encoder->row_buf[r], encoder->row_len[r], NULL, &zeros);
            data += sizes[r - r0];
            if (r + 1 < r1 && sizes[r - r0] > max_size) max_size = sizes[r - r0];
        }

        uint8_t hdr[HEVC_WPP_MAX_ROWS * 5 + 64];
        bitstream_t hb;
        bs_init(&hb, hdr, sizeof(hdr));
        bs_write1(&hb, s == 0 ? 1 : 0);          /* first_slice_segment_in_pic_flag */
        if (is_idr) bs_write1(&hb, 1);           /* no_output_of_prior_pics_flag */
        bs_write_ue(&hb, 0);                     /* slice_pic_parameter_set_id */
        if (s != 0) bs_write_u(&hb, (int)bit_address, r0 * encoder->width_ctu);
        bs_write_ue(&hb, is_idr ? 2 : 1);        /* slice_type */
        if (!is_idr) {
            bs_write_u(&hb, 8, encoder->poc & 0xFF);
            bs_write1(&hb, 1);
            bs_write1(&hb, 0);
            bs_write_ue(&hb, 0);
        }
        bs_write_se(&hb, slice_qp_delta);
        /* 7.3.6.1: the entry points, one per row after the first. */
        const uint32_t entries = r1 - r0 - 1;
        bs_write_ue(&hb, entries);               /* num_entry_point_offsets */
        if (entries > 0) {
            int len = 1;
            while (len < 32 && (max_size - 1) >> len) len++;
            bs_write_ue(&hb, (uint32_t)(len - 1)); /* offset_len_minus1 */
            for (uint32_t i = 0; i < entries; i++)
                bs_write_u(&hb, len, (uint32_t)(sizes[i] - 1));
        }
        bs_rbsp_trailing_bits(&hb);              /* byte_alignment() */

        size_t needed = total + 64 + sizeof(hdr) * 2 + data;
        if (needed > encoder->scratch_out_cap) {
            uint8_t *nb = realloc(encoder->scratch_out, needed + 131072);
            if (!nb) return -1;
            encoder->scratch_out = nb;
            encoder->scratch_out_cap = needed + 131072;
        }
        bitstream_t out_bs;
        bs_init(&out_bs, encoder->scratch_out + total, encoder->scratch_out_cap - total);
        bs_write_nal_header_hevc(&out_bs, is_idr ? NAL_UNIT_CODED_SLICE_IDR_W_RADL : NAL_UNIT_CODED_SLICE_TRAIL_R);
        total += bs_bytes_written(&out_bs);
        total += bs_rbsp_to_ebsp(encoder->scratch_out + total, encoder->scratch_out_cap - total,
                                 hdr, bs_bytes_written(&hb));
        zeros = 0;
        for (uint32_t r = r0; r < r1; r++)
            total += ebsp_escape(encoder->row_buf[r], encoder->row_len[r],
                                 encoder->scratch_out + total, &zeros);
    }

    for (int s = 0; !encoder->wpp && s < ns; s++) {
        size_t needed = total + 32 + encoder->slice_len[s] * 2;
        if (needed > encoder->scratch_out_cap) {
            size_t new_cap = encoder->scratch_out_cap * 2;
            if (new_cap < needed + 131072) new_cap = needed + 131072;
            uint8_t *new_buf = realloc(encoder->scratch_out, new_cap);
            if (new_buf) {
                encoder->scratch_out = new_buf;
                encoder->scratch_out_cap = new_cap;
            }
        }
        bitstream_t out_bs;
        bs_init(&out_bs, encoder->scratch_out + total, encoder->scratch_out_cap - total);
        bs_write_nal_header_hevc(&out_bs, is_idr ? NAL_UNIT_CODED_SLICE_IDR_W_RADL : NAL_UNIT_CODED_SLICE_TRAIL_R);
        size_t off = bs_bytes_written(&out_bs);
        size_t ebsp = bs_rbsp_to_ebsp(encoder->scratch_out + total + off,
                                      encoder->scratch_out_cap - total - off,
                                      encoder->slice_buf[s], encoder->slice_len[s]);
        total += off + ebsp;
    }

    size_t real_coded = total;
    total = maybe_append_filler_hevc(encoder, total);

    if (total > output_size) return -1;
    memcpy(output_buf, encoder->scratch_out, total);

    if (real_coded > 0 && encoder->rc.mode != RC_CQP) {
        rc_update_stats(&encoder->rc, (int)(real_coded * 8));
        if (encoder->rc.model) rc_model_frame_coded(&encoder->rc, is_idr, still, encoder->qp, (int)(real_coded * 8));
    }

    /* Update reference buffers for subsequent P-frames */
    size_t luma_size = (size_t)encoder->coded_width * encoder->coded_height;
    size_t chroma_size = (size_t)(encoder->coded_width / 2) * (encoder->coded_height / 2);
    /* The reference picture changes hands, it does not get copied.
     *
     * This was three megabytes of memcpy per 1080p frame. prev_recon_* is only
     * ever READ (motion search and the skip path's copy) and recon_* is only
     * ever WRITTEN - every pixel of the coded area, by one CU or another - so
     * swapping the pointers leaves both sides holding exactly what the copy
     * used to give them. Both buffers stay allocated and are freed together,
     * so nothing changes for hevc_encoder_destroy().
     */
    {
        void *t;
        t = encoder->prev_recon_y;  encoder->prev_recon_y  = encoder->recon_y;  encoder->recon_y  = t;
        t = encoder->prev_recon_cb; encoder->prev_recon_cb = encoder->recon_cb; encoder->recon_cb = t;
        t = encoder->prev_recon_cr; encoder->prev_recon_cr = encoder->recon_cr; encoder->recon_cr = t;
    }
    (void)luma_size; (void)chroma_size;
    encoder->has_ref = true;
    encoder->poc++;

    /* Debug-only: dump this encoder's own idea of the reconstructed picture
     * (i.e. what a bug-free decoder given this exact bitstream SHOULD
     * reproduce) - lets a diff against a real decoder's actual output
     * localize whether a mismatch is in the prediction/transform/quant
     * math (this dump would ALSO look wrong) or in CABAC/bitstream framing
     * (this dump looks right, but a real decoder's output doesn't). */
    if (getenv("BC250_HEVC_DEBUG_RECON")) {
        /* After the swap it is prev_recon_y that holds this frame. */
        /* ⚠️ Not the working directory: that is whatever process
         * loaded the driver happened to be started in. */
        FILE *fy = bc250_debug_dump_open("bc250_hevc_debug_recon_y.raw",
                                         "BC250_HEVC_DEBUG_RECON");
        if (fy) {
            fwrite(encoder->prev_recon_y, ten_bit ? 2 : 1,
                   (size_t)encoder->coded_width * encoder->coded_height, fy);
            fclose(fy);
        }
    }

    encoder->frame_count++;

    bc250_telemetry_data_t telem = {0};
    const uint64_t done_ns = bc250_monotonic_ns();
    if (start_ns > 0 && done_ns >= start_ns) {
        telem.total_frame_latency_ms = (double)(done_ns - start_ns) / 1e6;
        bc250_latency_tracker_record(&encoder->telem_tracker, telem.total_frame_latency_ms,
                                     total, done_ns);
    }
    bc250_latency_tracker_snapshot(&encoder->telem_tracker, &telem.p95_latency_ms,
                                   &telem.p99_latency_ms, &telem.max_latency_ms,
                                   NULL, &telem.measured_bitrate_bps);
    telem.target_fps = (double)encoder->fps;
    telem.measured_fps = encoder->rc.measured_fps > 0 ? encoder->rc.measured_fps : (double)encoder->fps;
    telem.target_bitrate = encoder->rc.target_bitrate;
    telem.current_qp = (uint32_t)encoder->qp;
    telem.buffer_fullness = encoder->rc.buffer_fullness;
    telem.jitter_smoothing_active = (uint32_t)encoder->rc.jitter_smoothing_enabled;
    telem.total_frames = encoder->frame_count;
    telem.width = encoder->width;
    telem.height = encoder->height;
    snprintf(telem.codec_name, sizeof(telem.codec_name), "%s", ten_bit ? "HEVC10" : "HEVC");
    snprintf(telem.backend_name, sizeof(telem.backend_name), "hevc-cpu");
    telem.last_encode_bytes = (uint32_t)(total <= UINT32_MAX ? total : UINT32_MAX);
    telem.frame_deadline_ms = encoder->fps > 0 ? (1000.0 / (double)encoder->fps) : 16.666667;
    if (encoder->gpu) {
        telem.last_gpu_latency_ms = encoder->gpu->last_gpu_duration_ms;
        telem.is_async_compute = encoder->gpu->is_async_compute ? 1 : 0;
        telem.compute_queue_family = encoder->gpu->compute_queue_family;
        telem.double_buffered_slot = (uint32_t)gpu_compute_submitted_slot(encoder->gpu);
    }
    bc250_telemetry_update(&telem);

    return (int)total;
}

/* The picture is as big as the surface it arrives in, not as big as the
 * context was opened for.
 *
 * ⚠️ They differ, and not by accident: ffmpeg opens a Main 10 context at
 * 1920x1088, the height rounded up to a whole CTB, and then hands it
 * 1920x1080 surfaces. Taking the context's word for it, this encoder read
 * 1088 rows out of a 1080-row surface - past the end of its memory at two
 * bytes a sample, which crashed. At one byte a sample the same mistake
 * reads whatever follows the plane instead, and codes it, with no cropping
 * window to hide it. So each frame is the smaller of the two in each
 * direction.
 *
 * The buffers and the maps are sized for the context's CTB grid, so a size
 * that needs another grid is refused. One that fits it is taken on, with an
 * IDR, whose SPS carries the new conformance window. */
static int fit_to_surface(hevc_encoder_t *encoder, uint32_t surface_w, uint32_t surface_h)
{
    if (!surface_w || !surface_h) return 0;
    uint32_t w = surface_w < encoder->ctx_width ? surface_w : encoder->ctx_width;
    uint32_t h = surface_h < encoder->ctx_height ? surface_h : encoder->ctx_height;
    if (w == encoder->width && h == encoder->height) return 0;
    if (round_up16(w) != encoder->coded_width || round_up16(h) != encoder->coded_height)
        return -1;
    encoder->width = w;
    encoder->height = h;
    encoder->force_idr = true;
    return 0;
}

int hevc_encoder_encode_frame(hevc_encoder_t *encoder,
                              bc250_gpu_context_t *gpu_ctx,
                              gpu_image_t input_surface,
                              gpu_memory_t input_memory,
                              uint8_t *output_buf, size_t output_size)
{
    if (!encoder || !output_buf) return -1;

    bool is_idr = (encoder->frame_count % encoder->gop_size == 0) || encoder->force_idr || !encoder->has_ref;
    const bool ten_bit = encoder->bit_depth > 8;
    encoder->num_gpu_mvs = 0;

    if (encoder->x265 && gpu_ctx && input_surface.y_plane != VK_NULL_HANDLE) {
        if ((input_surface.format == GPU_IMAGE_P010) != ten_bit) return -1;
        if (fit_to_surface(encoder, input_surface.width, input_surface.height) != 0) return -1;
        is_idr = (encoder->frame_count % encoder->gop_size == 0) || encoder->force_idr || !encoder->has_ref;

        const uint64_t enc_t0_ns = bc250_monotonic_ns();
        size_t bpp = ten_bit ? 2 : 1;
        size_t need = (size_t)encoder->width * encoder->height * bpp;
        if (need > encoder->x265_cap) {
            uint8_t *ny = realloc(encoder->x265_y, need);
            if (ny) encoder->x265_y = ny;
            uint8_t *nuv = realloc(encoder->x265_uv, need);
            if (nuv) encoder->x265_uv = nuv;
            if (!ny || !nuv) return -1;
            encoder->x265_cap = need;
        }
        if (gpu_compute_download_nv12(gpu_ctx, &input_surface, input_memory,
                                      encoder->x265_y, (int)(encoder->width * bpp),
                                      encoder->x265_uv, (int)(encoder->width * bpp),
                                      (int)encoder->width, (int)encoder->height) != 0) {
            return -1;
        }
        hevc_x265_config_t cfg = {
            .width = encoder->width,
            .height = encoder->height,
            .fps = encoder->fps,
            .gop = encoder->gop_size,
            .rc_mode = encoder->rc.mode,
            .bitrate = encoder->bitrate,
            .qp = encoder->qp,
            .crf = encoder->icq_quality,
            .quality_level = encoder->quality_level,
            .ten_bit = ten_bit,
            .cbr_intent = encoder->cbr_intent,
            .live = is_live_caller(),
            .intra_refresh = encoder->intra_refresh,
            .vui_present = encoder->vui.video_signal_type_present,
            .vui_full_range = encoder->vui.video_full_range,
            .color_primaries = encoder->vui.colour_description_present
                ? encoder->vui.colour_primaries : 2,
            .transfer_characteristics = encoder->vui.colour_description_present
                ? encoder->vui.transfer_characteristics : 2,
            .matrix_coefficients = encoder->vui.colour_description_present
                ? encoder->vui.matrix_coeffs : 2,
        };
        int n = hevc_x265_encode(encoder->x265, &cfg,
                                 encoder->x265_y, (int)(encoder->width * bpp),
                                 encoder->x265_uv, (int)(encoder->width * bpp),
                                 is_idr, encoder->qp,
                                 output_buf, output_size);
        if (n > 0) {
            encoder->frame_count++;
            encoder->force_idr = false;
            encoder->has_ref = true;
            const uint64_t enc_t1_ns = bc250_monotonic_ns();
            double wall_ms = (enc_t0_ns > 0 && enc_t1_ns >= enc_t0_ns)
                           ? (double)(enc_t1_ns - enc_t0_ns) / 1e6 : 0.0;
            encoder->telem_ema_ms = (encoder->telem_ema_ms <= 0.0)
                                  ? wall_ms : (0.75 * encoder->telem_ema_ms + 0.25 * wall_ms);
            bc250_latency_tracker_record(&encoder->telem_tracker, wall_ms, (size_t)n, enc_t1_ns);
            double p95_ms = 0.0, p99_ms = 0.0, max_ms = 0.0, meas_fps = 0.0;
            uint32_t meas_bps = 0;
            bc250_latency_tracker_snapshot(&encoder->telem_tracker, &p95_ms, &p99_ms, &max_ms, &meas_fps, &meas_bps);

            bc250_telemetry_data_t telem = {0};
            telem.last_cpu_latency_ms = wall_ms;
            telem.total_frame_latency_ms = wall_ms;
            telem.ema_gpu_latency_ms = encoder->telem_ema_ms;
            telem.frame_deadline_ms = encoder->fps > 0 ? (1000.0 / (double)encoder->fps) : 16.666667;
            telem.current_tier = (uint32_t)GOV_TIER_2_CPU_OFFLOAD;
            snprintf(telem.tier_name, sizeof(telem.tier_name), "x265 CPU");
            telem.total_frames = encoder->frame_count;
            telem.offload_frames = encoder->frame_count;
            telem.target_fps = (double)encoder->fps;
            telem.measured_fps = meas_fps > 0.0 ? meas_fps : (double)encoder->fps;
            telem.target_bitrate = encoder->bitrate;
            telem.current_qp = (uint32_t)(encoder->icq_quality > 0 ? encoder->icq_quality : encoder->qp);
            telem.buffer_fullness = encoder->rc.buffer_fullness;
            telem.jitter_smoothing_active = (uint32_t)encoder->rc.jitter_smoothing_enabled;
            telem.width = encoder->width;
            telem.height = encoder->height;
            snprintf(telem.codec_name, sizeof(telem.codec_name), "%s", ten_bit ? "HEVC10" : "HEVC");
            snprintf(telem.backend_name, sizeof(telem.backend_name), "x265");
            telem.measured_bitrate_bps = meas_bps;
            telem.last_encode_bytes = (uint32_t)n;
            telem.p95_latency_ms = p95_ms;
            telem.p99_latency_ms = p99_ms;
            telem.max_latency_ms = max_ms;
            telem.intra_refresh_active = encoder->intra_refresh ? 1u : 0u;
            bc250_telemetry_update(&telem);
            return n;
        }
        return -1;
    }

    const uint64_t start_ns = bc250_monotonic_ns();
    if (gpu_ctx && input_surface.y_plane != VK_NULL_HANDLE) {
        encoder->gpu = gpu_ctx;
        /* An eight-bit encoder reading a P010 surface, or the reverse,
         * would encode half a picture of garbage without a complaint. */
        if ((input_surface.format == GPU_IMAGE_P010) != ten_bit) return -1;
        if (fit_to_surface(encoder, input_surface.width, input_surface.height) != 0) return -1;

        /* Dedicated HEVC GPU Compute Pipeline */
        if (!ten_bit) {
            if (encoder->enable_gpu_pipeline) {
                gpu_compute_begin_picture(gpu_ctx, input_surface);
                gpu_compute_dispatch_hevc_pipeline(gpu_ctx, input_surface, (int)encoder->width, (int)encoder->height, encoder->qp, is_idr ? 1 : 0);
                gpu_compute_end_picture(gpu_ctx);
                int slot = gpu_compute_submitted_slot(gpu_ctx);
                if (gpu_compute_sync_slot(gpu_ctx, slot) == 0) {
                    if (!is_idr && encoder->has_ref) {
                        void *mv_data = NULL;
                        size_t mv_size = 0;
                        if (gpu_compute_get_mv_staging_data_slot(gpu_ctx, slot, &mv_data, &mv_size) == 0 && mv_data) {
                            size_t total_cus = ((size_t)encoder->coded_width / HEVC_CU_SIZE) * (encoder->coded_height / HEVC_CU_SIZE);
                            size_t max_bytes = total_cus * sizeof(gpu_mv_t);
                            size_t copy_bytes = (mv_size < max_bytes) ? mv_size : max_bytes;
                            memcpy(encoder->gpu_mvs, mv_data, copy_bytes);
                            encoder->num_gpu_mvs = (uint32_t)(copy_bytes / sizeof(gpu_mv_t));
                        }
                    }
                } else {
                    encoder->num_gpu_mvs = 0;
                }
            } else if (encoder->enable_gpu_me) {
                gpu_compute_begin_picture(gpu_ctx, input_surface);
                gpu_compute_dispatch_hevc_me(gpu_ctx, input_surface, (int)encoder->width, (int)encoder->height, is_idr ? 1 : 0);
                gpu_compute_end_picture(gpu_ctx);
                int slot = gpu_compute_submitted_slot(gpu_ctx);
                if (gpu_compute_sync_slot(gpu_ctx, slot) == 0) {
                    if (!is_idr && encoder->has_ref) {
                        void *mv_data = NULL;
                        size_t mv_size = 0;
                        if (gpu_compute_get_mv_staging_data_slot(gpu_ctx, slot, &mv_data, &mv_size) == 0 && mv_data) {
                            size_t total_cus = ((size_t)encoder->coded_width / HEVC_CU_SIZE) * (encoder->coded_height / HEVC_CU_SIZE);
                            size_t max_bytes = total_cus * sizeof(gpu_mv_t);
                            size_t copy_bytes = (mv_size < max_bytes) ? mv_size : max_bytes;
                            memcpy(encoder->gpu_mvs, mv_data, copy_bytes);
                            encoder->num_gpu_mvs = (uint32_t)(copy_bytes / sizeof(gpu_mv_t));
                        }
                    }
                } else {
                    encoder->num_gpu_mvs = 0;
                }
            }
        }

        /* The pitches are in bytes, and a P010 row is two bytes a sample. */
        const int pitch = (int)encoder->width * (ten_bit ? 2 : 1);
        gpu_compute_download_nv12(gpu_ctx, &input_surface, input_memory,
                                   encoder->dl_y, pitch,
                                   encoder->dl_uv, pitch,
                                   (int)encoder->width, (int)encoder->height);
    } else if (ten_bit) {
        /* Mid-grey, as P010 carries it: 512 in the top ten bits. */
        const size_t n = (size_t)encoder->width * encoder->height;
        uint16_t *y = (uint16_t *)encoder->dl_y, *uv = (uint16_t *)encoder->dl_uv;
        for (size_t i = 0; i < n; i++) y[i] = 512 << 6;
        for (size_t i = 0; i < n / 2; i++) uv[i] = 512 << 6;
    } else {
        memset(encoder->dl_y, 128, (size_t)encoder->width * encoder->height);
        memset(encoder->dl_uv, 128, (size_t)(encoder->width / 2) * (encoder->height / 2) * 2);
    }

    return encode_core(encoder, output_buf, output_size, start_ns);
}

int hevc_encoder_encode_raw(hevc_encoder_t *encoder,
                            const uint8_t *y_plane, int y_pitch,
                            const uint8_t *uv_plane, int uv_pitch,
                            uint8_t *output_buf, size_t output_size)
{
    if (!encoder || !output_buf || !y_plane || !uv_plane) return -1;

    const uint64_t start_ns = bc250_monotonic_ns();
    /* A row is `width` samples; at ten bits a sample is two bytes. */
    const size_t row = (size_t)encoder->width * (encoder->bit_depth > 8 ? 2 : 1);
    for (uint32_t y = 0; y < encoder->height; y++)
        memcpy(encoder->dl_y + (size_t)y * row, y_plane + (size_t)y * y_pitch, row);
    for (uint32_t y = 0; y < encoder->height / 2; y++)
        memcpy(encoder->dl_uv + (size_t)y * row, uv_plane + (size_t)y * uv_pitch, row);

    return encode_core(encoder, output_buf, output_size, start_ns);
}
