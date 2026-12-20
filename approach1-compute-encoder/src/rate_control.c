/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * rate_control.c - Proportional-Integral CBR/VBR/Low-Latency rate controller
 */
#include "rate_control.h"
#include "bc250_env.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <math.h>
#include <time.h>

#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
extern char *program_invocation_short_name;
#endif

/*
 * rc_estimate_base_qp - derive a starting QP from the requested bitrate and
 * resolution instead of a hardcoded constant.
 *
 * See docs/rate_control_audit.md sections 1 and 4 point 1: the old code set
 * base_qp = 26 unconditionally, so every QP the feedback loop could ever
 * reach (base_qp +- a handful of steps) was completely independent of what
 * bitrate was requested. This uses the standard, well-understood
 * bits-per-pixel <-> QP relationship real encoders (x264/x265's first-pass
 * QP guess included) rely on: H.264's quantization step size doubles every
 * 6 QP steps, so bits-per-pixel is roughly log-linear in QP - doubling the
 * bitrate at fixed resolution/framerate costs about -6 QP, and vice versa.
 *
 * The curve needs one calibration point to anchor it. Rather than invent
 * one, this reuses a real board measurement already on record
 * (docs/rate_control_audit.md SS3 Part C): a genuine CBR encode of 1280x720
 * @30fps synthetic "testsrc" content targeting 1 Mbps, under the OLD
 * hardcoded base_qp=26, converged to within -8.1% of that target - i.e.
 * QP ~26 empirically was already about right for ~0.036 bits/pixel of this
 * kind of content (see audit section 3, Part C). Anchoring here means the
 * one combination that was already known-good is left unchanged, and every
 * other resolution/bitrate combination scales off of a real measurement
 * instead of a guess.
 */
#define RC_QP_REF          26.0
#define RC_BPP_REF         0.036169   /* 1,000,000 / (1280*720*30) bits/pixel */
#define RC_QP_PER_DOUBLING 6.0        /* QP cost of one bitrate doubling */

static int get_configured_qp_min(void) {
    return (int)bc250_env_long("BC250_QP_MIN", 1, 51, 12);
}

static int rc_estimate_base_qp(const rate_control_t *rc, uint32_t width, uint32_t height) {
    double pixels_per_sec = (double)width * height * rc->framerate;
    if (pixels_per_sec <= 0.0) return (int)RC_QP_REF;

    double bpp = (double)rc->target_bitrate / pixels_per_sec;
    if (bpp <= 0.0) return 51;

    double qp = RC_QP_REF - RC_QP_PER_DOUBLING * (log(bpp / RC_BPP_REF) / log(2.0));
    int qp_min = rc->qp_min;
    int qp_i = (int)lround(qp) + rc->qp_bias;
    /* Approach the floor exponentially with matching value and slope
     * at the join. Eight steps keep the unbiased 1440p30 estimates for
     * 31 and 62 Mbps distinct after rounding (14 and 13). Apply bias
     * first to preserve the calibrated curve above the join. Feedback
     * can still use the entire range down to qp_min. */
    const double range = 8.0;
    const double knee = qp_min + range;
    if (rc->mode != RC_CQP && qp + rc->qp_bias < knee) {
        double distance = (qp + rc->qp_bias - knee) / range;
        qp_i = qp_min + (int)lround(range * exp(distance));
    }
    if (qp_i < qp_min) qp_i = qp_min;
    if (qp_i > 51) qp_i = 51;
    return qp_i;
}

void rc_init(rate_control_t *rc, rc_mode_t mode, uint32_t bitrate, double fps,
             uint32_t width, uint32_t height) {
    if (!rc) return;
    rc->mode = mode;
    rc->target_bitrate = bitrate > 0 ? bitrate : 5000000;
    rc->max_bitrate = rc->target_bitrate * 3 / 2;
    /* Default stays at 12 to preserve high encode throughput on standard desktop sessions.
     * Can be overridden down to 1 via BC250_QP_MIN for high-bitrate VR streaming (>150 Mbps). */
    rc->qp_min = get_configured_qp_min();
    rc->qp_max = 51;
    rc->framerate = fps > 0 ? fps : 60.0;

    rc->target_bits_per_frame = (uint32_t)(rc->target_bitrate / rc->framerate);
    if (rc->target_bits_per_frame < 100) rc->target_bits_per_frame = 100;

    if (mode == RC_LOW_LATENCY) {
        /* 2-frame buffer for instant game streaming feedback */
        rc->buffer_size = rc->target_bits_per_frame * 2;
    } else {
        /* Standard 1-second leaky bucket buffer */
        rc->buffer_size = rc->target_bitrate;
    }
    if (rc->buffer_size < 1000) rc->buffer_size = 1000;

    rc->buffer_fullness = rc->buffer_size / 2;

    int base_qp = rc_estimate_base_qp(rc, width, height);
    if (mode == RC_CQP && rc->current_qp >= 12 && rc->current_qp <= 51) {
        base_qp = rc->current_qp;
    }
    rc->base_qp = base_qp;
    rc->current_qp = base_qp;
    rc->prev_frame_sad = 0;
    rc->error_integral = 0;
    rc->max_frame_bits = 0;
    rc->quality_level = 4; /* Default: balanced */
    /* Wall-clock drain state: a re-init is a fresh bucket, so forget the
     * previous frame's timestamp rather than charging this frame for the
     * gap across the re-init (see rc_update_stats). */
    rc->last_frame_ns = 0;
    rc->measured_fps = 0.0;
    rc->debt = 0.0;
    rc->pixels = (double)width * (double)height;
    rc->width = width;
    rc->height = height;
    rc->nominal_bitrate = rc->target_bitrate;

    /* Low-latency jitter smoothing & sudden drop adaptation */
    rc->jitter_smoothing_enabled = (mode == RC_LOW_LATENCY) ? 1 : 0;
    const char *env_js = getenv("BC250_RC_JITTER_SMOOTHING");
    if (env_js) {
        if (strcmp(env_js, "1") == 0 || strcmp(env_js, "true") == 0) rc->jitter_smoothing_enabled = 1;
        else if (strcmp(env_js, "0") == 0 || strcmp(env_js, "false") == 0) rc->jitter_smoothing_enabled = 0;
    }
    rc->jitter_burst_cap_bits = 0;
    rc->recent_bits_idx = 0;
    rc->recent_bits_count = 0;
    rc->ema_frame_bits = 0.0;
    rc->bandwidth_drops_handled = 0;
    for (int i = 0; i < 8; i++) rc->recent_frame_bits[i] = 0;

    /* Adaptive frame pacing initialization */
    rc->pacing.target_interval_us = (uint64_t)(1000000.0 / (rc->framerate > 0 ? rc->framerate : 60.0));
    rc->pacing.burst_limit_us = (uint32_t)(rc->pacing.target_interval_us / 2);
    rc->pacing.last_dispatch_us = 0;
    rc->pacing.accumulated_delay_us = 0;
    rc->pacing.pacing_enabled = (mode == RC_LOW_LATENCY) ? 1 : 0;
    const char *env_pacing = getenv("BC250_RC_PACING");
    if (env_pacing) {
        if (strcmp(env_pacing, "1") == 0 || strcmp(env_pacing, "true") == 0) rc->pacing.pacing_enabled = 1;
        else if (strcmp(env_pacing, "0") == 0 || strcmp(env_pacing, "false") == 0) rc->pacing.pacing_enabled = 0;
    }

    /* Diagnostic (BC250_DEBUG_RC=1): every rc_init with the target it was
     * actually handed and the base QP that fell out of it. Added while
     * root-causing "requested bitrate has no effect on output" - see
     * docs/DEVLOG.md §15. */
    if (getenv("BC250_DEBUG_RC")) {
        fprintf(stderr, "[bc250-rc] rc_init: mode=%d target=%u bps fps=%.1f %ux%u "
                        "-> base_qp=%d target_bits_per_frame=%u\n",
                (int)mode, rc->target_bitrate, rc->framerate, width, height,
                base_qp, rc->target_bits_per_frame);
    }
}

void rc_update_bitrate(rate_control_t *rc, uint32_t bitrate, uint32_t width, uint32_t height) {
    if (!rc || bitrate == 0 || bitrate == rc->target_bitrate) return;
    double old_rate = (double)(rc->target_bitrate > 0 ? rc->target_bitrate : bitrate);
    double ratio = (double)bitrate / old_rate;

    rc->target_bitrate = bitrate;
    if (width > 0 && height > 0) {
        rc->width = width;
        rc->height = height;
        rc->pixels = (double)width * (double)height;
    }
    double fps = (rc->framerate > 0.0) ? rc->framerate : 30.0;
    rc->target_bits_per_frame = (uint32_t)(rc->target_bitrate / fps);
    if (rc->target_bits_per_frame < 100) rc->target_bits_per_frame = 100;

    int64_t old_size = rc->buffer_size;
    if (rc->mode == RC_LOW_LATENCY) {
        rc->buffer_size = rc->target_bits_per_frame * 2;
    } else {
        rc->buffer_size = rc->target_bitrate;
    }
    if (rc->buffer_size < 1000) rc->buffer_size = 1000;

    if (old_size > 0) {
        rc->buffer_fullness = (int64_t)((double)rc->buffer_fullness * ratio);
        if (rc->buffer_fullness > rc->buffer_size) rc->buffer_fullness = rc->buffer_size;
        if (rc->buffer_fullness < 0) rc->buffer_fullness = 0;
    } else {
        rc->buffer_fullness = rc->buffer_size / 2;
    }

    /* Sudden network bandwidth drop handling:
     * When bitrate drops significantly (>=25% drop, ratio <= 0.75),
     * scale accumulated integral error and debt proportionally to prevent
     * packet bursts and buffer overflow on network streaming connections. */
    if (ratio < 0.75) {
        rc->error_integral = (int64_t)((double)rc->error_integral * ratio);
        rc->debt = rc->debt * ratio;
        if (rc->jitter_smoothing_enabled) {
            rc->jitter_burst_cap_bits = (uint32_t)((double)rc->target_bits_per_frame * 1.30);
        }
        rc->bandwidth_drops_handled++;
    } else if (ratio >= 1.0) {
        /* Bandwidth recovery: clear temporary jitter burst cap to allow channel expansion */
        if (rc->jitter_smoothing_enabled) {
            rc->jitter_burst_cap_bits = 0;
        }
    }

    int new_base = rc_estimate_base_qp(rc, rc->width, rc->height);
    int qp_diff = new_base - rc->base_qp;
    rc->base_qp = new_base;
    rc->current_qp += qp_diff;
    if (rc->current_qp < rc->qp_min) rc->current_qp = rc->qp_min;
    if (rc->current_qp > rc->qp_max) rc->current_qp = rc->qp_max;

    if (getenv("BC250_DEBUG_RC")) {
        fprintf(stderr, "[bc250-rc] rc_update_bitrate: target=%u bps -> base_qp=%d current_qp=%d fullness=%lld\n",
                rc->target_bitrate, rc->base_qp, rc->current_qp, (long long)rc->buffer_fullness);
    }
}

/*
 * Integral-term time constant and gain. This file's header comment has
 * always described a "Proportional-Integral" controller, and the struct
 * has always carried an error_integral field - but no code ever wrote or
 * read it, so in practice the loop was proportional-only, and (per
 * docs/rate_control_audit.md sections 1 and 4 point 2) p_term's normalized
 * error/target_level ratio is mathematically bounded to +-1, capping
 * qp_adjust to a fixed +-6 around base_qp no matter how large or
 * persistent the buffer error is.
 *
 * Wiring the integral term up lets *sustained* error - buffer error that
 * doesn't clear on its own within a handful of frames - keep pushing
 * current_qp further, toward the real qp_min/qp_max bounds (12/51), the
 * way a real CBR/VBR controller's long-term correction works, instead of
 * saturating at a fixed +-6 window forever. RC_INTEGRAL_WINDOW_FRAMES is
 * the number of frames of continuously-saturated error needed for the
 * integral term to reach its full RC_INTEGRAL_QP_RANGE contribution -
 * chosen as a multi-second settling window (independent of fps, since the
 * error unit here is already a per-frame buffer delta), similar in spirit
 * to the multi-second VBV windows real encoders use.
 */
#define RC_INTEGRAL_WINDOW_FRAMES 30.0
#define RC_INTEGRAL_QP_RANGE      40.0

int rc_get_frame_qp(rate_control_t *rc, uint64_t est_sad) {
    if (!rc) return 26;

    /* Constant QP mode: no buffer accounting or rate adjustment */
    if (rc->mode == RC_CQP) {
        return rc->current_qp;
    }

    /* Compute buffer fullness deviation from 50% target */
    int64_t target_level = rc->buffer_size / 2;
    if (target_level <= 0) target_level = 1;
    int64_t error = rc->buffer_fullness - target_level;

    /* Proportional feedback: map buffer error to QP adjustments */
    double p_term = (double)error / (double)target_level * 6.0;

    /* Integral feedback: accumulate buffer error over time so a target that
     * is persistently unreachable within the proportional term's +-6 band
     * keeps walking current_qp further, instead of the loop giving up at a
     * fixed offset from base_qp forever. Anti-windup: stop accumulating in
     * a direction that's already saturated current_qp at qp_min/qp_max, so
     * the integral doesn't overshoot once the error eventually reverses. */
    int64_t integral_cap = (int64_t)(target_level * RC_INTEGRAL_WINDOW_FRAMES);
    if (integral_cap < 1) integral_cap = 1;
    bool saturated_high = (rc->current_qp >= rc->qp_max && error > 0);
    bool saturated_low  = (rc->current_qp <= rc->qp_min && error < 0);
    if (!saturated_high && !saturated_low) {
        rc->error_integral += error;
        if (rc->error_integral > integral_cap) rc->error_integral = integral_cap;
        if (rc->error_integral < -integral_cap) rc->error_integral = -integral_cap;
    }
    double i_term = ((double)rc->error_integral / (double)integral_cap) * RC_INTEGRAL_QP_RANGE;

    int qp_adjust = (int)round(p_term + i_term);

    /* VBR: Adjust for temporal complexity */
    if (rc->mode == RC_VBR && rc->prev_frame_sad > 0) {
        double complexity_ratio = (double)est_sad / (double)rc->prev_frame_sad;
        if (complexity_ratio > 1.3) qp_adjust += 2;
        else if (complexity_ratio < 0.7) qp_adjust -= 2;
    }

    /* Max frame size constraint: if per-frame budget is close to or exceeds max_frame_bits, bias QP higher */
    uint32_t active_cap = rc->max_frame_bits;
    if (rc->jitter_smoothing_enabled && rc->jitter_burst_cap_bits > 0) {
        if (active_cap == 0 || rc->jitter_burst_cap_bits < active_cap) {
            active_cap = rc->jitter_burst_cap_bits;
        }
    }
    if (active_cap > 0 && rc->target_bits_per_frame > 0) {
        if (rc->target_bits_per_frame > active_cap) {
            qp_adjust += 2;
        } else if (active_cap < (rc->target_bits_per_frame * 3 / 2)) {
            qp_adjust += 1;
        }
    }

    /* Low-latency jitter smoothing: if recent frame sizes exceed target bit quota,
     * add gentle QP bias to smooth packet delivery without abrupt macroblocking */
    if (rc->jitter_smoothing_enabled && rc->target_bits_per_frame > 0) {
        if (rc->ema_frame_bits > (double)rc->target_bits_per_frame * 1.80) {
            qp_adjust += 2;
        } else if (rc->ema_frame_bits > (double)rc->target_bits_per_frame * 1.35) {
            qp_adjust += 1;
        }
    }

    /* Perceptual temporal motion masking:
     * High motion suppresses human visual sensitivity to spatial quantization artifacts.
     * When motion density is high, gently bias QP higher (+1) to constrain bitstream spikes.
     * In static/low-motion scenes, bias QP lower (-1) if buffer headroom allows to keep edges sharp. */
    if (est_sad > 0 && rc->pixels > 0.0 && rc->mode != RC_CQP) {
        double sad_per_pixel = (double)est_sad / rc->pixels;
        if (sad_per_pixel > 12.0) {
            qp_adjust += 1;
        } else if (sad_per_pixel < 0.5 && error < 0 && rc->prev_frame_sad > 0) {
            qp_adjust -= 1;
        }
    }

    /* Clamp maximum single-frame QP delta to prevent visual pulsation.
     * In low latency mode or high-speed preset (quality_level >= 5), allow step of 3
     * so rate control adapts promptly to high-motion scene bursts. */
    int max_step = (rc->mode == RC_LOW_LATENCY || rc->quality_level >= 5) ? 3 : 2;
    int delta = (rc->base_qp + qp_adjust) - rc->current_qp;
    if (abs(delta) >= 8) max_step += 2;
    else if (abs(delta) >= 4) max_step += 1;
    if (delta > max_step) delta = max_step;
    if (delta < -max_step) delta = -max_step;

    rc->current_qp += delta;

    if (rc->current_qp < rc->qp_min) rc->current_qp = rc->qp_min;
    if (rc->current_qp > rc->qp_max) rc->current_qp = rc->qp_max;

    rc->prev_frame_sad = est_sad;
    return rc->current_qp;
}

void rc_update_stats(rate_control_t *rc, int bits_used) {
    if (!rc) return;
    if (rc->mode == RC_CQP) return;

    rc->buffer_fullness += bits_used;

    /* Drain by REAL elapsed time, not a fixed per-frame quota.
     *
     * The bucket used to drain exactly target_bits_per_frame each call,
     * which makes the controller enforce target_bitrate ONLY if frames
     * actually arrive at the framerate rc_init() was given. They don't:
     * a 1440p Sunshine session negotiates 60 fps, this compute encoder
     * sustains ~40 fps, and the result was a measured 20.91 Mbps against
     * a 30.99 Mbps request - with per-frame output matching
     * target_bits_per_frame to 0.01%, i.e. rate control was tracking its
     * target faithfully and the target itself was a third too small.
     *
     * Draining target_bitrate * elapsed_seconds instead is correct at any
     * achieved frame rate: slower frames each get a proportionally larger
     * share, so the long-run output rate converges on target_bitrate
     * rather than on target_bitrate * (achieved_fps / negotiated_fps).
     *
     * The elapsed clamp keeps the first frame (no previous timestamp) and
     * any pathological gap (a stall, a paused stream, a suspended session)
     * from injecting a huge one-shot drain that would slam QP to qp_min;
     * outside those cases it is a no-op. Falls back to the old fixed quota
     * when no timestamp is available yet. See docs/DEVLOG.md §16. */
    /* Wall-clock drain was introduced specifically for live network streaming
     * (Sunshine / WiVRn) where video packets are delivered across the network
     * in real-time, and if the compute encoder achieves ~40 fps instead of 60 fps,
     * network transmission rate matches target_bitrate.
     *
     * However, for ANY file recording or offline encoding (OBS Studio recording to disk,
     * FFmpeg transcoding, GStreamer recording, SimpleScreenRecorder, etc.):
     * The output media container (MP4, MKV) plays back at the stream's nominal framerate.
     * If the encoder runs at e.g. 37.5 fps on a 60 fps stream, wall-clock elapsed time
     * is 26.6ms instead of 16.6ms (1.60x longer). Draining by wall-clock time causes the
     * leaky bucket to drain 60% faster, making the encoder output 60% larger frames.
     * When played back at 60 fps, the video file's bitrate balloons by 60% (e.g. 9.0 Mbps
     * request balloons to 14.4 Mbps in the recorded file!).
     *
     * Therefore:
     * - By default, ALL file recording and video encoding (FFmpeg, OBS, etc.) uses NOMINAL
     *   per-frame drain (target_bits_per_frame = target_bitrate / framerate), guaranteeing
     *   exact bitrate conformance and preventing bitrate ballooning.
     * - Wall-clock drain is ONLY used for live streaming servers (Sunshine, WiVRn) or when
     *   explicitly requested via BC250_RC_WALLCLOCK_DRAIN=1.
     * - BC250_RC_NOMINAL_DRAIN=1 can be set to force nominal drain anywhere.
     */
    static int wallclock_drain_mode = -1;
    if (wallclock_drain_mode < 0) {
        const char *e_nom = getenv("BC250_RC_NOMINAL_DRAIN");
        if (e_nom && strcmp(e_nom, "1") == 0) {
            wallclock_drain_mode = 0;
        } else {
            const char *e_wc = getenv("BC250_RC_WALLCLOCK_DRAIN");
            if (e_wc && strcmp(e_wc, "1") == 0) {
                wallclock_drain_mode = 1;
            } else {
#if defined(__linux__)
                if (program_invocation_short_name &&
                    (strcmp(program_invocation_short_name, "sunshine") == 0 ||
                     strcmp(program_invocation_short_name, "wivrn-server") == 0 ||
                     strcmp(program_invocation_short_name, "wivrn") == 0 ||
                     strcmp(program_invocation_short_name, "steam") == 0 ||
                     strcmp(program_invocation_short_name, "streaming_client") == 0)) {
                    wallclock_drain_mode = 1;
                } else {
                    wallclock_drain_mode = 0;
                }
#else
                wallclock_drain_mode = 0;
#endif
            }
        }
    }

    int64_t drain = rc->target_bits_per_frame;   /* exact per-frame quota for video recording */
    if (wallclock_drain_mode == 1) {
        struct timespec now;
        uint64_t now_ns = 0;
        if (clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
            now_ns = (uint64_t)now.tv_sec * 1000000000ull + (uint64_t)now.tv_nsec;
        }

        if (now_ns != 0 && rc->last_frame_ns != 0 && now_ns > rc->last_frame_ns) {
            double elapsed = (double)(now_ns - rc->last_frame_ns) / 1e9;
            /* Clamp to a sane inter-frame window: 1ms (1000fps) .. 250ms (4fps). */
            if (elapsed < 0.001) elapsed = 0.001;
            if (elapsed > 0.250) elapsed = 0.250;
            drain = (int64_t)((double)rc->target_bitrate * elapsed);

            /* Diagnostics only: EMA of achieved frame rate. */
            double inst_fps = 1.0 / elapsed;
            rc->measured_fps = (rc->measured_fps > 0.0)
                                 ? (rc->measured_fps * 0.95 + inst_fps * 0.05)
                                 : inst_fps;
        }
        if (now_ns != 0) rc->last_frame_ns = now_ns;
    }

    rc->buffer_fullness -= drain;

    /* The model's account is not clamped at the top: what was overspent is
     * owed. At the bottom, CBR and low latency cannot bank unspent bits (a
     * CBR stream pads them out), VBR may bank half a second's worth. */
    if (rc->model) {
        rc->debt += (double)bits_used - (double)drain;
        const double floor = rc->mode == RC_VBR ? -(double)rc->target_bitrate / 2.0 : 0.0;
        if (rc->debt < floor) rc->debt = floor;
    }

    if (rc->buffer_fullness < 0) {
        rc->buffer_fullness = 0;
    } else if (rc->buffer_fullness > rc->buffer_size) {
        rc->buffer_fullness = rc->buffer_size;
    }

    if (rc->jitter_smoothing_enabled) {
        rc->recent_frame_bits[rc->recent_bits_idx] = (uint32_t)(bits_used > 0 ? bits_used : 0);
        rc->recent_bits_idx = (rc->recent_bits_idx + 1) % 8;
        if (rc->recent_bits_count < 8) rc->recent_bits_count++;
        rc->ema_frame_bits = (rc->ema_frame_bits <= 0.0) ? (double)bits_used :
                             (0.80 * rc->ema_frame_bits + 0.20 * (double)bits_used);
        /* Decay temporary jitter burst cap gradually back toward unconstrained */
        if (rc->jitter_burst_cap_bits > 0 && rc->target_bits_per_frame > 0) {
            if (rc->jitter_burst_cap_bits < rc->target_bits_per_frame * 2) {
                rc->jitter_burst_cap_bits = (uint32_t)((double)rc->jitter_burst_cap_bits * 1.05);
            } else {
                rc->jitter_burst_cap_bits = 0;
            }
        }
    }
}

void rc_set_max_frame_size(rate_control_t *rc, uint32_t max_frame_bits) {
    if (rc) {
        rc->max_frame_bits = max_frame_bits;
    }
}

uint32_t rc_get_max_frame_size(const rate_control_t *rc) {
    return rc ? rc->max_frame_bits : 0;
}

void rc_set_quality_level(rate_control_t *rc, uint32_t quality_level) {
    if (rc) {
        if (quality_level < 1) quality_level = 1;
        if (quality_level > 7) quality_level = 7;
        rc->quality_level = quality_level;
    }
}

uint32_t rc_get_quality_level(const rate_control_t *rc) {
    return rc ? rc->quality_level : 4;
}

void rc_set_jitter_smoothing(rate_control_t *rc, int enable) {
    if (rc) rc->jitter_smoothing_enabled = enable ? 1 : 0;
}

int rc_get_jitter_smoothing(const rate_control_t *rc) {
    return rc ? rc->jitter_smoothing_enabled : 0;
}

void rc_notify_network_congestion(rate_control_t *rc, double drop_ratio) {
    if (!rc || drop_ratio <= 0.0) return;
    if (drop_ratio > 0.90) drop_ratio = 0.90;
    uint32_t baseline = rc->nominal_bitrate > 0 ? rc->nominal_bitrate : rc->target_bitrate;
    uint32_t new_rate = (uint32_t)((double)baseline * (1.0 - drop_ratio));
    if (new_rate < 500000) new_rate = 500000;
    rc_update_bitrate(rc, new_rate, rc->width, rc->height);
}

void rc_reset_congestion(rate_control_t *rc) {
    if (!rc || rc->nominal_bitrate == 0 || rc->target_bitrate == rc->nominal_bitrate) return;
    rc_update_bitrate(rc, rc->nominal_bitrate, rc->width, rc->height);
}

void rc_set_pacing_enabled(rate_control_t *rc, int enable) {
    if (rc) rc->pacing.pacing_enabled = enable ? 1 : 0;
}

int rc_get_pacing_enabled(const rate_control_t *rc) {
    return rc ? rc->pacing.pacing_enabled : 0;
}

uint32_t rc_calculate_pacing_delay_us(rate_control_t *rc) {
    if (!rc || !rc->pacing.pacing_enabled || rc->pacing.target_interval_us == 0) {
        return 0;
    }
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_us = (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)ts.tv_nsec / 1000ULL;

    if (rc->pacing.last_dispatch_us == 0) {
        rc->pacing.last_dispatch_us = now_us;
        return 0;
    }

    uint64_t target_interval = rc->pacing.target_interval_us;
    uint32_t delay_us = 0;

    if (now_us < rc->pacing.last_dispatch_us) {
        /* Previous scheduled dispatch is in the future */
        uint64_t remaining_us = (rc->pacing.last_dispatch_us - now_us) + target_interval;
        if (remaining_us > rc->pacing.burst_limit_us) {
            remaining_us = rc->pacing.burst_limit_us;
        }
        delay_us = (uint32_t)remaining_us;
    } else {
        uint64_t elapsed_us = now_us - rc->pacing.last_dispatch_us;
        if (elapsed_us < target_interval) {
            uint64_t remaining_us = target_interval - elapsed_us;
            if (remaining_us > rc->pacing.burst_limit_us) {
                remaining_us = rc->pacing.burst_limit_us;
            }
            delay_us = (uint32_t)remaining_us;
        } else {
            int64_t late_us = (int64_t)(elapsed_us - target_interval);
            rc->pacing.accumulated_delay_us = (rc->pacing.accumulated_delay_us > late_us) ?
                                              (rc->pacing.accumulated_delay_us - late_us) : 0;
        }
    }

    rc->pacing.accumulated_delay_us += delay_us;
    rc->pacing.last_dispatch_us = now_us + delay_us;
    return delay_us;
}

/* ------------------------------------------------ model-based QP */

/* The PI loop above steers QP from how full a clamped buffer is, which
 * says nothing about what a picture will cost at a given QP. On a hard
 * clip it opens far too low (the bits-per-pixel guess is anchored on
 * testsrc), fills the buffer in a few pictures, winds up its integral,
 * and then holds QP at 50-51 for a second while the debt drains: crowd_run
 * at 10 Mbit/s came out at 23 dB, where QP 38 gives the same bitrate at
 * about 29.
 *
 * The model instead keeps, for P and for I pictures, a complexity: the
 * bits a picture cost, scaled to QP 12 by the rule that every
 * RC_MODEL_QP_HALF steps of QP halve the bits. The next picture gets the
 * QP at which that complexity costs the bits it is allowed - one
 * picture's share of the bitrate, less a part of whatever the stream owes
 * so far. Nothing saturates and nothing winds up; a wrong guess costs one
 * picture. */
#define RC_MODEL_QP_HALF 5.0   /* the HEVC encoder with its dead zone, crowd_run QP 22-37 */
#define RC_MODEL_MAX_STEP 2    /* QP change from one P picture to the next */
#define RC_MODEL_I_BOOST 2     /* I pictures this much finer: everything after predicts from them */
#define RC_MODEL_I_OVER_P 4.0  /* I against P bits at one QP, until a P picture has been seen */
#define RC_MODEL_STILL_RANGE 6 /* how much finer than the moving pictures a still one may go */

static double rc_model_qp_exact(double cplx, double bits)
{
    return 12.0 + RC_MODEL_QP_HALF * log2(cplx / bits);
}

static int rc_model_qp_for(double cplx, double bits)
{
    return (int)lround(rc_model_qp_exact(cplx, bits));
}

static double rc_model_bits(double cplx, int qp)
{
    return cplx * pow(2.0, -(qp - 12) / RC_MODEL_QP_HALF);
}

/* Over how many pictures a debt is paid back: a second for VBR, half of
 * one for CBR, a quarter for low latency.
 *
 * ⚠️ Not the low-latency mode's two-picture buffer. An I picture costs
 * several pictures' budget, and paying that back within two pictures held
 * QP at 49-51 for the ten after it - a fifth of a second of mush after every
 * IDR, which Moonlight asks for after each lost packet. Over a quarter of a
 * second the pictures after it lose one or two QP instead. */
static double rc_model_horizon(const rate_control_t *rc)
{
    double h = rc->mode == RC_LOW_LATENCY ? rc->framerate / 4.0
             : rc->mode == RC_CBR ? rc->framerate / 2.0 : rc->framerate;
    return h < 2.0 ? 2.0 : h;
}

int rc_model_frame_qp(rate_control_t *rc, int intra, int still)
{
    if (!rc) return 26;
    if (rc->mode == RC_CQP) return rc->current_qp;

    /* A moving P picture also gets the shares of the still ones among
     * them, up to twice its own: a 30 fps game in a 60 fps stream gets the
     * whole bitrate on the pictures that move. No more than twice, so that
     * the first picture after a long still stretch costs two shares, not
     * ten. A still picture gets what is left - nothing while half the
     * pictures or fewer are still, and refining them on top put CBR 7-8%
     * over its bitrate. */
    const double share_pic = (double)rc->target_bitrate / rc->framerate;
    const double s = rc->still_share, s_moving = s < 0.5 ? s : 0.5;
    double bpf = share_pic;
    if (!intra && !still) {
        bpf = share_pic / (1.0 - s_moving);
    } else if (!intra && s > 0.0) {
        bpf = (share_pic - (1.0 - s) * share_pic / (1.0 - s_moving)) / s;
        if (bpf < share_pic / 64.0) bpf = share_pic / 64.0;
    }
    double want = bpf - rc->debt / rc_model_horizon(rc);
    if (want < bpf / 8.0) want = bpf / 8.0;
    if (want > bpf * 4.0) want = bpf * 4.0;

    int qp;
    double cplx;   /* this picture's, for the size limit */
    if (rc->cplx[0] > 0.0) {
        /* A still picture - the last one again - can only be refined, and
         * what that costs has nothing to do with what the next moving
         * picture will: it has its own complexity, and its QP moves from
         * the last still one's, starting from the moving pictures'.
         *
         * ⚠️ Kept apart, and no finer than RC_MODEL_STILL_RANGE below the
         * moving pictures. Through one model, a still stretch - a loading
         * screen, a paused menu - cost a few refinements and then nothing,
         * walked QP down to 12, and the first picture that moved again was
         * coded there: 920 kB for a 41 kB share at 20 Mbit/s, then QP 48
         * for a second to pay for it. A repeated picture between moving
         * ones, from a game rendering below the stream's frame rate, did
         * the same on a smaller scale; through VA with a screen capture
         * falling behind, CBR 20 Mbit/s came out at 41-68 Mbit/s. */
        const bool st = still && !intra && rc->model_last_p_qp > 0;
        const double k = st && rc->cplx_still > 0.0 ? rc->cplx_still : rc->cplx[0];
        const int last = st && rc->still_last_qp > 0 ? rc->still_last_qp : rc->model_last_p_qp;
        const double exact = rc_model_qp_exact(k, want);
        qp = (int)lround(exact);
        /* Hold the QP of the last P picture until the model moves a whole
         * step away from it: a value near a rounding edge otherwise flips
         * between two QPs picture after picture, and the picture flickers. */
        if (last > 0 && fabs(exact - last) < 1.0) qp = last;
        if (last > 0) {
            if (qp > last + RC_MODEL_MAX_STEP) qp = last + RC_MODEL_MAX_STEP;
            if (qp < last - RC_MODEL_MAX_STEP) qp = last - RC_MODEL_MAX_STEP;
        }
        if (st) {
            if (qp > rc->model_last_p_qp) qp = rc->model_last_p_qp;
            if (qp < rc->model_last_p_qp - RC_MODEL_STILL_RANGE) qp = rc->model_last_p_qp - RC_MODEL_STILL_RANGE;
        }
        if (intra) qp -= RC_MODEL_I_BOOST;
        cplx = intra ? (rc->cplx[1] > 0.0 ? rc->cplx[1] : rc->cplx[0] * RC_MODEL_I_OVER_P) : k;
    } else if (rc->cplx[1] > 0.0) {
        /* An I picture seen, no P yet: guess P from it. */
        qp = rc_model_qp_for(rc->cplx[1] / RC_MODEL_I_OVER_P, want);
        if (intra) qp -= RC_MODEL_I_BOOST;
        cplx = intra ? rc->cplx[1] : rc->cplx[1] / RC_MODEL_I_OVER_P;
    } else {
        /* Nothing seen: bits per pixel against what the HEVC encoder
         * spends on natural 1080p video - QP 36 at 0.1 bit per pixel.
         * Rather high than low: the hardest derf clips need about that,
         * and a picture guessed too coarse costs only itself, where one
         * guessed too fine leaves a debt for the pictures after it. */
        const double bpp = rc->pixels > 0.0 ? bpf / rc->pixels : 0.1;
        qp = (int)lround(36.0 - RC_MODEL_QP_HALF * log2(bpp / 0.1)) - (intra ? RC_MODEL_I_BOOST : 0);
        cplx = 0.0;
    }

    /* Never above the largest picture the caller allows. */
    if (rc->max_frame_bits > 0 && cplx > 0.0)
        while (qp < rc->qp_max && rc_model_bits(cplx, qp) > (double)rc->max_frame_bits) qp++;

    if (qp < rc->qp_min) qp = rc->qp_min;
    if (qp > rc->qp_max) qp = rc->qp_max;
    rc->current_qp = qp;
    return qp;
}

void rc_model_frame_coded(rate_control_t *rc, int intra, int still, int qp, int bits)
{
    if (!rc || bits <= 0) return;
    const double c = (double)bits * pow(2.0, (qp - 12) / RC_MODEL_QP_HALF);
    /* Still pictures teach their own complexity, never the moving one's -
     * see rc_model_frame_qp(). */
    const bool st = still && !intra && rc->model_last_p_qp > 0;
    double *k = intra ? &rc->cplx[1] : st ? &rc->cplx_still : &rc->cplx[0];
    if (!intra) rc->still_share = rc->still_share * (15.0 / 16.0) + (st ? 1.0 / 16.0 : 0.0);
    /* Follow the content over several pictures, averaging log(complexity)
     * with a quarter's weight on the newest.
     *
     * ⚠️ Not the last picture alone. A P picture at a high QP right after
     * one at a lower QP is nearly all skips and costs a tenth of it, so the
     * last picture alone said "cheap", the next QP went down, that picture
     * was dear, and QP see-sawed by four every picture (ducks_take_off at
     * 5 Mbit/s: 40, 44, 40, 44 ...). Only a jump of 16 times, a cut, starts
     * the average over. */
    if (*k > 0.0 && c < *k * 16.0 && c > *k / 16.0) *k = exp(0.75 * log(*k) + 0.25 * log(c));
    else                                            *k = c;
    if (st) {
        rc->still_last_qp = qp;
    } else if (!intra) {
        rc->model_last_p_qp = qp;
        rc->still_last_qp = 0;
    }
}

