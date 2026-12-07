/* drift-harness/harness.c - drive the compute H.264 encoder directly (no
 * VA-API, no ffmpeg on the encode side): raw NV12 file in, H.264 out.
 *
 *   harness <in.nv12> <w> <h> <frames> <out.h264> [bitrate] [slices] [gop] [visible_h]
 *
 * With visible_h < h the input is read as w x visible_h frames, the rows
 * visible_h..h-1 are filled per $PAD (zero | green | noise | rep) and the SPS
 * cropping window is set - i.e. what a 1080p capture in a 1088 surface looks
 * like. $PROF selects the profile passed to h264_encoder_create (7 = High,
 * CABAC). Set BC250_DUMP_RECON_FRAMES=1 BC250_DUMP_DIR=... to dump the
 * encoder's reconstruction for drift checking (see run.sh / compare.py). */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "encoder_h264.h"
#include "gpu_compute.h"

/* Create output file with explicit mode 0644 (CodeQL world-writable-file-creation). */
static FILE *fopen_wb(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "wb");
    if (!f) close(fd);
    return f;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: %s in.nv12 w h frames out.h264 [bitrate] [slices] [gop] [visible_h]\n", argv[0]);
        return 2;
    }
    int w = atoi(argv[2]), h = atoi(argv[3]), n = atoi(argv[4]);
    unsigned br = argc > 6 ? (unsigned)atoi(argv[6]) : 20000000u;
    int sl = argc > 7 ? atoi(argv[7]) : 4;
    unsigned gop = argc > 8 ? (unsigned)atoi(argv[8]) : 32767u;
    int vis = argc > 9 ? atoi(argv[9]) : h;
    const char *pad = getenv("PAD");
    FILE *in = fopen(argv[1], "rb"), *out = fopen_wb(argv[5]);
    if (!in || !out) { perror("open"); return 1; }

    static gpu_context_t g;
    memset(&g, 0, sizeof g);
    if (gpu_compute_init(&g) != 0) { fprintf(stderr, "gpu_compute_init failed\n"); return 1; }
    gpu_image_t img; gpu_memory_t mem;
    if (gpu_compute_create_image(&g, w, h, GPU_IMAGE_NV12, &img, &mem) != 0) { fprintf(stderr, "create_image failed\n"); return 1; }
    h264_encoder_t *e = h264_encoder_create(&g, w, h, 60, br, getenv("PROF") ? atoi(getenv("PROF")) : 0);
    if (!e) { fprintf(stderr, "h264_encoder_create failed\n"); return 1; }
    h264_encoder_set_num_slices(e, sl);
    h264_encoder_set_rc_mode(e, RC_LOW_LATENCY);
    h264_encoder_set_bitrate(e, br);
    h264_encoder_set_gop_size(e, gop);
    if (vis < h) h264_encoder_set_cropping(e, 1, 0, 0, 0, (uint32_t)(h - vis) / 2);

    size_t fs = (size_t)w * h * 3 / 2, osz = 8u << 20;
    uint8_t *f = malloc(fs), *o = malloc(osz);
    for (int i = 0; i < n; i++) {
        uint8_t *y = f, *uv = f + (size_t)w * h;
        if (fread(y, 1, (size_t)w * vis, in) != (size_t)w * vis) break;
        if (fread(uv, 1, (size_t)w * vis / 2, in) != (size_t)w * vis / 2) break;
        for (int r = vis; r < h; r++) {           /* luma padding rows */
            uint8_t *row = y + (size_t)r * w;
            if (pad && !strcmp(pad, "rep")) memcpy(row, y + (size_t)(vis - 1) * w, w);
            else if (pad && !strcmp(pad, "noise")) for (int x = 0; x < w; x++) row[x] = (uint8_t)rand();
            else memset(row, pad && !strcmp(pad, "green") ? 0 : 16, w);
        }
        for (int r = vis / 2; r < h / 2; r++) {   /* chroma padding rows */
            uint8_t *row = uv + (size_t)r * w;
            if (pad && !strcmp(pad, "rep")) memcpy(row, uv + (size_t)(vis / 2 - 1) * w, w);
            else if (pad && !strcmp(pad, "noise")) for (int x = 0; x < w; x++) row[x] = (uint8_t)rand();
            else memset(row, pad && !strcmp(pad, "green") ? 0 : 128, w);
        }
        gpu_compute_upload_nv12(&g, &img, mem, f, w, uv, w, w, h);
        int r = h264_encoder_encode_frame_ext(e, &g, img, mem, o, osz);
        if (r < 0) { fprintf(stderr, "encode frame %d failed (%d)\n", i, r); return 1; }
        fwrite(o, 1, (size_t)r, out);
    }
    fclose(out);
    fprintf(stderr, "ok\n");
    return 0;
}
