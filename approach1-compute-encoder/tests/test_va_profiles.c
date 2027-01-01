/* SPDX-License-Identifier: GPL-3.0-only */
#include <assert.h>
#include <stdlib.h>
#include "va_backend.h"

int main(void)
{
    struct VADriverVTable table = {0};
    struct VADriverContext ctx = { .vtable = &table };
    int major, minor;
    assert(setenv("BC250_EXPERIMENTAL_PROFILES", "1", 1) == 0);
    if (bc250_Initialize(&ctx, &major, &minor) != VA_STATUS_SUCCESS) return 77;

    VAProfile profiles[MAX_PROFILES];
    int n, count;
    assert(!bc250_QueryConfigProfiles(&ctx, NULL, &count));
    assert(!bc250_QueryConfigProfiles(&ctx, profiles, &n));
    assert(n == count && n > 0);
    for (int i = 0; i < n; ++i) {
        VAEntrypoint entries[MAX_ENTRYPOINTS];
        int m;
        assert(!bc250_QueryConfigEntrypoints(&ctx, profiles[i], NULL, &count));
        assert(!bc250_QueryConfigEntrypoints(&ctx, profiles[i], entries, &m));
        assert(m == count && m > 0);
        for (int j = 0; j < m; ++j) {
            VAConfigID config;
            assert(!bc250_CreateConfig(&ctx, profiles[i], entries[j], NULL, 0, &config));
            /* Recreate at a new size without reopening the display. */
            for (int k = 1; k <= 2; ++k) {
                VAContextID id;
                assert(!bc250_CreateContext(&ctx, config, 160*k, 96*k, VA_PROGRESSIVE,
                                            NULL, 0, &id));
                if (profiles[i] == VAProfileVP8Version0_3 ||
                    profiles[i] == VAProfileVP9Profile0 || profiles[i] == VAProfileJPEGBaseline) {
                    VASurfaceID surface;
                    VABufferID buf;
                    uint8_t byte = 0;
                    assert(!bc250_CreateSurfaces(&ctx, 160*k, 96*k, VA_RT_FORMAT_YUV420, 1, &surface));
                    assert(!bc250_BeginPicture(&ctx, id, surface));
                    assert(!bc250_CreateBuffer(&ctx, id, VAPictureParameterBufferType,
                                               1, 1, &byte, &buf));
                    assert(bc250_RenderPicture(&ctx, id, &buf, 1) == VA_STATUS_ERROR_INVALID_BUFFER);
                    assert(!bc250_DestroyBuffer(&ctx, buf));
                    assert(bc250_EndPicture(&ctx, id) == VA_STATUS_ERROR_INVALID_PARAMETER);
                    assert(!bc250_DestroySurfaces(&ctx, &surface, 1));
                }
                assert(!bc250_DestroyContext(&ctx, id));
            }
            assert(!bc250_DestroyConfig(&ctx, config));
        }
    }
    assert(!bc250_Terminate(&ctx));
    return 0;
}
