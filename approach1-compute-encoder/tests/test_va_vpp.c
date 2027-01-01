/* Direct VPP tests for regions that FFmpeg's scale_vaapi does not submit. */
#include <assert.h>
#include <stdint.h>
#include "va_backend.h"

enum { W = 64, H = 48 };
static const VARectangle crop = { 2, 4, 32, 24 }, output = { 8, 10, 32, 24 };

static unsigned sample(int x, int y, int plane, int ten)
{
    unsigned value = 1 + (x * 7 + y * 11 + plane * 37) % 220;
    return ten ? ((value * 4 + 1) << 6) : value;
}

enum operation { FILL_SOURCE, FILL_TARGET, CHECK_UNCHANGED, CHECK_CROP };

static void pixels(VADriverContextP ctx, VASurfaceID id, enum operation op)
{
    VAImage image;
    void *ptr;
    assert(bc250_DeriveImage(ctx, id, &image) == VA_STATUS_SUCCESS);
    assert(bc250_MapBuffer(ctx, image.buf, &ptr) == VA_STATUS_SUCCESS);
    int ten = image.format.fourcc == VA_FOURCC_P010;
    unsigned sentinel = ten ? 0xf000 : 240;
    for (int plane = 0; plane < 2; plane++) {
        /* x counts individual U and V components, so only y is halved. */
        int dy = output.y >> plane, sy = crop.y >> plane;
        for (int y = 0; y < (H >> plane); y++) {
            uint8_t *row = (uint8_t *)ptr + image.offsets[plane] + y * image.pitches[plane];
            for (int x = 0; x < W; x++) {
                unsigned value = sentinel;
                if (op == FILL_SOURCE) value = sample(x, y, plane, ten);
                if (op == CHECK_CROP && x >= output.x && x < output.x + output.width &&
                    y >= dy && y < dy + (output.height >> plane))
                    value = sample(x - output.x + crop.x, y - dy + sy, plane, ten);
                if (op == FILL_SOURCE || op == FILL_TARGET) {
                    if (ten) ((uint16_t *)row)[x] = value;
                    else row[x] = value;
                } else {
                    assert((ten ? ((uint16_t *)row)[x] : row[x]) == value);
                }
            }
        }
    }
    assert(bc250_UnmapBuffer(ctx, image.buf) == VA_STATUS_SUCCESS);
    assert(bc250_DestroyImage(ctx, image.image_id) == VA_STATUS_SUCCESS);
}

static void check_format(VADriverContextP ctx, int format)
{
    VASurfaceID surfaces[3];
    VAConfigID config;
    VAContextID context;
    VAConfigAttrib attr = { VAConfigAttribRTFormat, format };
    assert(bc250_CreateConfig(ctx, VAProfileNone, VAEntrypointVideoProc, &attr, 1, &config) == 0);
    assert(bc250_CreateSurfaces(ctx, W, H, format, 3, surfaces) == 0);
    assert(bc250_CreateContext(ctx, config, W, H, 0, surfaces + 1, 2, &context) == 0);
    pixels(ctx, surfaces[0], FILL_SOURCE);
    pixels(ctx, surfaces[1], FILL_TARGET);
    pixels(ctx, surfaces[2], FILL_TARGET);

    /* Odd origins and extents independently, then one additional output.
     * The final aligned request must still work on this same context. */
    for (int i = 0; i < 10; i++) {
        VARectangle src = crop, dst = output;
        VARectangle *r = i < 4 ? &src : &dst;
        if (i < 8) {
            switch (i % 4) {
            case 0: r->x++; break;
            case 1: r->y++; break;
            case 2: r->width++; break;
            case 3: r->height++; break;
            }
        }
        VAProcPipelineParameterBuffer pp = {
            .surface = surfaces[0], .surface_region = &src, .output_region = &dst,
            .num_additional_outputs = i == 8, .additional_outputs = i == 8 ? &surfaces[2] : NULL
        };
        VABufferID buffer;
        assert(bc250_CreateBuffer(ctx, context, VAProcPipelineParameterBufferType,
                                  sizeof(pp), 1, &pp, &buffer) == 0);
        assert(bc250_BeginPicture(ctx, context, surfaces[1]) == 0);
        VAStatus status = bc250_RenderPicture(ctx, context, &buffer, 1);
        if (i == 8) {
            assert(status == VA_STATUS_ERROR_INVALID_PARAMETER);
            assert(bc250_EndPicture(ctx, context) != VA_STATUS_SUCCESS);
        } else {
            assert(status == VA_STATUS_SUCCESS);
            assert(bc250_EndPicture(ctx, context) ==
                   (i < 8 ? VA_STATUS_ERROR_INVALID_PARAMETER : VA_STATUS_SUCCESS));
        }
        assert(bc250_DestroyBuffer(ctx, buffer) == 0);
        assert(bc250_SyncSurface(ctx, surfaces[1]) == 0);
        pixels(ctx, surfaces[1], i == 9 ? CHECK_CROP : CHECK_UNCHANGED);
        pixels(ctx, surfaces[2], CHECK_UNCHANGED);
    }
    assert(bc250_DestroyContext(ctx, context) == 0);
    assert(bc250_DestroySurfaces(ctx, surfaces, 3) == 0);
    assert(bc250_DestroyConfig(ctx, config) == 0);
}

int main(void)
{
    struct VADriverVTable table = {0};
    struct VADriverContext ctx = { .vtable = &table };
    int major, minor;
    if (bc250_Initialize(&ctx, &major, &minor) != VA_STATUS_SUCCESS) return 77;
    check_format(&ctx, VA_RT_FORMAT_YUV420);
    check_format(&ctx, VA_RT_FORMAT_YUV420_10);
    assert(bc250_Terminate(&ctx) == 0);
    return 0;
}
