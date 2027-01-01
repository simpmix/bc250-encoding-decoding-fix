/* SPDX-License-Identifier: GPL-3.0-only
 * Exercise the real VA color metadata path and both planes of the shader. */
#include "va_backend.h"
#include <assert.h>
#include <stdlib.h>

enum { W = 64, H = 48 };

static void check(VADriverContextP ctx, VAContextID id, VASurfaceID *s,
                  VAProcPipelineParameterBuffer *pp,
                  const int input[3], const int expected[3], bool ramp)
{
    VAImage im;
    void *ptr;
    assert(!bc250_DeriveImage(ctx, s[0], &im));
    assert(!bc250_MapBuffer(ctx, im.buf, &ptr));
    for (int p = 0; p < 2; ++p)
        for (int y = 0; y < (H >> p); ++y) {
            uint16_t *row = (uint16_t *)((uint8_t *)ptr + im.offsets[p] + y * im.pitches[p]);
            for (int x = 0; x < W; ++x) {
                int value = input[p ? 1 + (x & 1) : 0];
                if (ramp) value += (x + 5*y) % 128 * 4;
                row[x] = value << 6;
            }
        }
    assert(!bc250_UnmapBuffer(ctx, im.buf));
    assert(!bc250_DestroyImage(ctx, im.image_id));
    VABufferID buf;
    assert(!bc250_CreateBuffer(ctx, id, VAProcPipelineParameterBufferType, sizeof(*pp), 1, pp, &buf));
    assert(!bc250_BeginPicture(ctx, id, s[1]));
    assert(!bc250_RenderPicture(ctx, id, &buf, 1));
    assert(!bc250_EndPicture(ctx, id));
    assert(!bc250_DestroyBuffer(ctx, buf));
    assert(!bc250_SyncSurface(ctx, s[1]));
    assert(!bc250_DeriveImage(ctx, s[1], &im));
    assert(!bc250_MapBuffer(ctx, im.buf, &ptr));
    for (int p = 0; p < 2; ++p)
        for (int y = 0; y < (H >> p); ++y) {
            uint8_t *row = (uint8_t *)ptr + im.offsets[p] + y * im.pitches[p];
            for (int x = 0; x < W; ++x) {
                int value = expected[p ? 1 + (x & 1) : 0];
                if (ramp) {
                    value += (x + 5*y) % 128;
                    /* A half-code offset rounds up on alternate Bayer cells. */
                    if (input[p ? 1 + (x & 1) : 0] % 4 == 2)
                        value += (y ^ (x >> p)) & 1;
                }
                assert(abs(row[x] - value) <= (ramp ? 0 : 1));
            }
        }
    assert(!bc250_UnmapBuffer(ctx, im.buf));
    assert(!bc250_DestroyImage(ctx, im.image_id));
}

int main(void)
{
    struct VADriverVTable table = {0};
    struct VADriverContext ctx = { .vtable = &table };
    int major, minor;
    if (bc250_Initialize(&ctx, &major, &minor)) return 77;
    VAConfigID config;
    VAContextID id;
    VASurfaceID s[2];
    assert(!bc250_CreateConfig(&ctx, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &config));
    assert(!bc250_CreateSurfaces(&ctx, W, H, VA_RT_FORMAT_YUV420_10, 1, s));
    assert(!bc250_CreateSurfaces(&ctx, W, H, VA_RT_FORMAT_YUV420, 1, s + 1));
    assert(!bc250_CreateContext(&ctx, config, W, H, 0, s + 1, 1, &id));
    VAProcPipelineParameterBuffer pp = {
        .surface = s[0], .surface_color_standard = VAProcColorStandardBT709,
        .output_color_standard = VAProcColorStandardBT709,
    };
    assert(!setenv("BC250_VPP_DITHER", "1", 1));
    check(&ctx, id, s, &pp, (int[]){64, 128, 384}, (int[]){16, 32, 96}, true);
    check(&ctx, id, s, &pp, (int[]){66, 130, 386}, (int[]){16, 32, 96}, true);
    check(&ctx, id, s, &pp, (int[]){940, 512, 512}, (int[]){235, 128, 128}, false);
    pp.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    pp.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    check(&ctx, id, s, &pp, (int[]){1023, 512, 512}, (int[]){235, 128, 128}, false);

    /* Rounded double-precision reference values for ST 2084, linear
     * BT.2020 to BT.709, extended Reinhard and the BT.709 OETF. */
    assert(!setenv("BC250_HDR_PEAK_NITS", "1000", 1));
    assert(!setenv("BC250_VPP_DITHER", "0", 1));
    pp.surface_color_standard = VAProcColorStandardExplicit;
    pp.input_color_properties = (VAProcColorProperties){
        .colour_primaries = 9, .matrix_coefficients = 9, .transfer_characteristics = 16,
        .color_range = VA_SOURCE_RANGE_REDUCED,
    };
    check(&ctx, id, s, &pp, (int[]){509, 512, 512}, (int[]){171, 128, 128}, false);
    check(&ctx, id, s, &pp, (int[]){509, 460, 562}, (int[]){151, 91, 182}, false);
    assert(!setenv("BC250_HDR_PEAK_NITS", "200", 1));
    check(&ctx, id, s, &pp, (int[]){509, 460, 562}, (int[]){163, 90, 175}, false);
    pp.surface_color_standard = VAProcColorStandardNone;
    check(&ctx, id, s, &pp, (int[]){509, 460, 562}, (int[]){127, 115, 141}, false);
    assert(!bc250_DestroyContext(&ctx, id));
    assert(!bc250_DestroySurfaces(&ctx, s, 2));
    assert(!bc250_DestroyConfig(&ctx, config));
    assert(!bc250_Terminate(&ctx));
    return 0;
}
