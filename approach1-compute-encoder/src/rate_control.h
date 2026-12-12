/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * Copyright (c) 2026 BC-250 Project
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * rate_control.h - CBR/VBR/Low-Latency rate control header
 */
#ifndef RATE_CONTROL_H
#define RATE_CONTROL_H

#include <stdint.h>

typedef enum {
    RC_CBR,
    RC_VBR,
    RC_LOW_LATENCY, /* Low latency mode for Sunshine / Moonlight streaming */
    RC_CQP          /* Constant QP mode */
} rc_mode_t;

typedef struct {
    rc_mode_t mode;
    uint32_t target_bitrate;
    uint32_t max_bitrate;
    int qp_min;
    int qp_max;
    int qp_bias;             /* Codec-specific conservative startup bias; not reset by rc_init() (stack callers must zero-init rc before first rc_init) */

    /* Buffer model variables */
    double framerate;
    uint32_t target_bits_per_frame;
    int64_t buffer_fullness;
    int64_t buffer_size;
    int base_qp;
    int current_qp;
    uint64_t prev_frame_sad;
    int64_t error_integral;

    /* Wall-clock drain (see rc_update_stats): the leaky bucket used to drain
     * exactly target_bits_per_frame every frame, which silently enforces the
     * *negotiated* frame rate rather than the achieved one. On this hardware
     * a 1440p session negotiates 60 fps but the compute encoder sustains
     * ~40 fps, so a 60fps-sized per-frame budget delivered only ~2/3 of the
     * requested bitrate (measured: 20.91 Mbps against a 30.99 Mbps request,
     * with bits/frame matching target_bits_per_frame to 0.01% - the
     * controller was hitting its target perfectly, the target was just
     * sized for a frame rate that never arrives). Draining by real elapsed
     * time instead makes the bucket rate-correct at any achieved fps.
     * See docs/DEVLOG.md §16. */
    uint64_t last_frame_ns;   /* CLOCK_MONOTONIC of previous rc_update_stats; 0 = none yet */
    double   measured_fps;    /* EMA of achieved frame rate, diagnostics only */

    /* Max frame size constraint (bits) and Quality/Speed preset level (1..7) */
    uint32_t max_frame_bits;  /* 0 = unconstrained */
    uint32_t quality_level;   /* 1 = Highest quality, 4 = Balanced, 7 = Highest speed */

    /* Model-based QP (rc_model_frame_qp), for an encoder that turns it on
     * and reports what every picture cost. rc_init() leaves `model` and
     * the complexities alone - a new bitrate does not make the content
     * any easier - and starts the debt over. */
    int      model;
    double   cplx[2];         /* bits * 2^((qp - 12) / 5) of P [0] and I [1] pictures, 0 = not seen */
    double   debt;            /* bits produced minus bits allowed, since rc_init() */
    int      model_last_p_qp; /* of the last moving P picture, 0 = none yet */
    /* Still P pictures - the last picture again, which the encoder can
     * only refine - have a complexity and a QP of their own; see
     * rc_model_frame_qp(). */
    double   cplx_still;      /* 0 = no still picture seen */
    int      still_last_qp;   /* 0 = none since the last moving picture */
    double   still_share;     /* of recent P pictures, the share that were still */
    double   pixels;          /* per picture, for the first guess */

    /* Stream geometry and nominal bitrate */
    uint32_t width;
    uint32_t height;
    uint32_t nominal_bitrate;          /* Baseline target bitrate before congestion reductions */

    /* Low-Latency Jitter Smoothing & Sudden Drop Adaptation */
    int      jitter_smoothing_enabled; /* 1 = active (default in RC_LOW_LATENCY) */
    uint32_t jitter_burst_cap_bits;    /* dynamically calculated burst ceiling */
    uint32_t recent_frame_bits[8];     /* rolling window of recent frame sizes */
    int      recent_bits_idx;
    int      recent_bits_count;
    double   ema_frame_bits;           /* EMA of recent frame sizes */
    uint32_t bandwidth_drops_handled;  /* telemetry counter */

    /* Adaptive Frame Pacing */
    struct {
        uint64_t target_interval_us;   /* Nominal frame interval in microseconds (1e6 / fps) */
        uint64_t last_dispatch_us;     /* Timestamp of previous frame dispatch */
        int64_t  accumulated_delay_us; /* Running drift between target interval and actual execution */
        uint32_t burst_limit_us;       /* Maximum allowed pacing delay to prevent pipeline stalling */
        int      pacing_enabled;       /* 1 = active pacing enabled */
    } pacing;
} rate_control_t;

void rc_init(rate_control_t *rc, rc_mode_t mode, uint32_t bitrate, double fps,
             uint32_t width, uint32_t height);
void rc_update_bitrate(rate_control_t *rc, uint32_t bitrate, uint32_t width, uint32_t height);
int rc_get_frame_qp(rate_control_t *rc, uint64_t est_sad);
void rc_update_stats(rate_control_t *rc, int bits_used);

/* The model: the QP for the next picture, and what a picture coded at
 * `qp` cost. `still`: a P picture with the same samples as the one before
 * it, as the caller found before coding it. rc_update_stats() still takes
 * every picture's bits. */
int rc_model_frame_qp(rate_control_t *rc, int intra, int still);
void rc_model_frame_coded(rate_control_t *rc, int intra, int still, int qp, int bits);

void rc_set_max_frame_size(rate_control_t *rc, uint32_t max_frame_bits);
uint32_t rc_get_max_frame_size(const rate_control_t *rc);
void rc_set_quality_level(rate_control_t *rc, uint32_t quality_level);
uint32_t rc_get_quality_level(const rate_control_t *rc);

/* Low-latency jitter smoothing controls */
void rc_set_jitter_smoothing(rate_control_t *rc, int enable);
int  rc_get_jitter_smoothing(const rate_control_t *rc);
void rc_notify_network_congestion(rate_control_t *rc, double drop_ratio);
void rc_reset_congestion(rate_control_t *rc);

/* Adaptive frame pacing controls */
void rc_set_pacing_enabled(rate_control_t *rc, int enable);
int  rc_get_pacing_enabled(const rate_control_t *rc);
uint32_t rc_calculate_pacing_delay_us(rate_control_t *rc);

#endif
