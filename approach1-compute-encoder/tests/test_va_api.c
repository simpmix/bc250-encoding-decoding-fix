/* bc250-encoding-decoding-fix v0.4.3 - https://github.com/simpmix/bc250-encoding-decoding-fix */
/*
 * test_va_api.c - Integration test for BC-250 VA-API Backend Driver
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <pthread.h>
#include <unistd.h>
#include <sys/stat.h>
#include "va_backend.h"
#include "bitstream.h"

#ifndef VA_RC_ICQ
#define VA_RC_ICQ 0x00000040
#endif

/* A re-export must still identify the producer's object. A fresh allocation
 * followed by a blit would also pass a one-time pixel comparison. */
static void check_prime2_import(VADriverContextP ctx, VASurfaceID source, unsigned format)
{
    const unsigned prime2 = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    VADRMPRIMESurfaceDescriptor d;
    VASurfaceAttrib attrs[] = {
        { .type = VASurfaceAttribMemoryType, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value.i = prime2 } },
        { .type = VASurfaceAttribExternalBufferDescriptor, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypePointer, .value.p = &d } },
    };
    for (int split = 0; split <= 1; ++split) {
        unsigned flags = split ? VA_EXPORT_SURFACE_SEPARATE_LAYERS : VA_EXPORT_SURFACE_COMPOSED_LAYERS;
        VADRMPRIMESurfaceDescriptor original;
        assert(!ctx->vtable->vaExportSurfaceHandle(ctx, source, prime2, flags, &original));
        assert(original.num_objects == 1 && original.num_layers == (unsigned)(1 + split));
        VASurfaceID id = VA_INVALID_ID;
        d = original;
        assert(!setenv("BC250_ENABLE_DMABUF_IMPORT", "0", 1));
        assert(ctx->vtable->vaCreateSurfaces2(ctx, format, d.width, d.height, &id, 1, attrs, 2)
               == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        assert(!setenv("BC250_ENABLE_DMABUF_IMPORT", "1", 1));
        VASurfaceID batch[2] = { VA_INVALID_ID, VA_INVALID_ID };
        assert(ctx->vtable->vaCreateSurfaces2(ctx, format, d.width, d.height, batch, 2, attrs, 2)
               == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        assert(batch[0] == VA_INVALID_ID && batch[1] == VA_INVALID_ID);
        assert(id == VA_INVALID_ID);

#define REJECT_PRIME2(change) do { \
            d = original; \
            change; \
            assert(ctx->vtable->vaCreateSurfaces2(ctx, format, original.width, original.height, \
                                                  &id, 1, attrs, 2) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE); \
            assert(id == VA_INVALID_ID); \
        } while (0)
        REJECT_PRIME2(d.width++);
        REJECT_PRIME2(d.fourcc = VA_FOURCC_I420);
        REJECT_PRIME2(d.num_objects = 2);
        REJECT_PRIME2(d.objects[0].fd = -1);
        REJECT_PRIME2(d.objects[0].size = UINT32_MAX);
        REJECT_PRIME2(d.objects[0].size = 1);
        REJECT_PRIME2(d.objects[0].drm_format_modifier = DRM_FORMAT_MOD_INVALID);
        REJECT_PRIME2(d.num_layers = 3);
        REJECT_PRIME2(d.layers[0].offset[0] = 1);
        REJECT_PRIME2(d.layers[split].drm_format = DRM_FORMAT_XRGB8888);
        REJECT_PRIME2(d.layers[split].num_planes = 0);
        REJECT_PRIME2(d.layers[split].object_index[!split] = 1);
        REJECT_PRIME2(d.layers[split].offset[!split] = 0);
        REJECT_PRIME2(d.layers[split].pitch[!split] = 0);
#undef REJECT_PRIME2

        d = original;
        assert(!ctx->vtable->vaCreateSurfaces2(ctx, format, d.width, d.height, &id, 1, attrs, 2));
        struct stat before, after;
        assert(!fstat(original.objects[0].fd, &before));
        assert(!close(original.objects[0].fd));
        VADRMPRIMESurfaceDescriptor alias;
        assert(!ctx->vtable->vaExportSurfaceHandle(ctx, id, prime2, flags, &alias));
        assert(!fstat(alias.objects[0].fd, &after));
        assert(before.st_dev == after.st_dev && before.st_ino == after.st_ino);
        assert(alias.fourcc == original.fourcc && alias.num_layers == original.num_layers);
        assert(alias.layers[split].offset[!split] == original.layers[split].offset[!split]);
        assert(alias.layers[split].pitch[!split] == original.layers[split].pitch[!split]);
        assert(!close(alias.objects[0].fd));
        assert(!ctx->vtable->vaDestroySurfaces(ctx, &id, 1));
    }
    printf("[PASS] PRIME 2 shared object and fallback checks for %s\n",
           format == VA_RT_FORMAT_YUV420 ? "NV12" : "P010");
}

struct thread_test_args {
    VADriverContextP ctx;
    VASurfaceID surface;
    VAContextID context_id;
    int iterations;
    int error_count;
};

static void *filter_worker_thread(void *arg) {
    struct thread_test_args *args = (struct thread_test_args *)arg;
    for (int i = 0; i < args->iterations; i++) {
        VAImage derived_img;
        VAStatus s = args->ctx->vtable->vaDeriveImage(args->ctx, args->surface, &derived_img);
        if (s != VA_STATUS_SUCCESS) {
            args->error_count++;
            break;
        }
        void *pbuf = NULL;
        s = args->ctx->vtable->vaMapBuffer(args->ctx, derived_img.buf, &pbuf);
        if (s != VA_STATUS_SUCCESS || !pbuf) {
            args->error_count++;
            args->ctx->vtable->vaDestroyImage(args->ctx, derived_img.image_id);
            break;
        }
        uint8_t *ptr = (uint8_t *)pbuf;
        ptr[0] = (uint8_t)(i & 0xFF);

        s = args->ctx->vtable->vaUnmapBuffer(args->ctx, derived_img.buf);
        if (s != VA_STATUS_SUCCESS) {
            args->error_count++;
        }
        s = args->ctx->vtable->vaDestroyImage(args->ctx, derived_img.image_id);
        if (s != VA_STATUS_SUCCESS) {
            args->error_count++;
        }
    }
    return NULL;
}

static void *encoder_worker_thread(void *arg) {
    struct thread_test_args *args = (struct thread_test_args *)arg;
    for (int i = 0; i < args->iterations; i++) {
        VABufferID buf_id = VA_INVALID_ID;
        VAStatus s = args->ctx->vtable->vaCreateBuffer(args->ctx, args->context_id,
                                                      VAEncCodedBufferType, 64 * 1024, 1, NULL, &buf_id);
        if (s != VA_STATUS_SUCCESS || buf_id == VA_INVALID_ID) {
            args->error_count++;
            break;
        }
        void *pbuf = NULL;
        s = args->ctx->vtable->vaMapBuffer(args->ctx, buf_id, &pbuf);
        if (s == VA_STATUS_SUCCESS && pbuf) {
            uint8_t *ptr = (uint8_t *)pbuf;
            ptr[0] = (uint8_t)(i & 0xFF);
            args->ctx->vtable->vaUnmapBuffer(args->ctx, buf_id);
        } else {
            args->error_count++;
        }
        s = args->ctx->vtable->vaDestroyBuffer(args->ctx, buf_id);
        if (s != VA_STATUS_SUCCESS) {
            args->error_count++;
        }
    }
    return NULL;
}

int main(void) {
    printf("=== Running BC-250 VA-API Driver Tests ===\n");

    struct VADriverContext ctx;
    struct VADriverVTable vtable;
    memset(&ctx, 0, sizeof(ctx));
    memset(&vtable, 0, sizeof(vtable));
    ctx.vtable = &vtable;

    int major = 0, minor = 0;
    VAStatus status = bc250_Initialize(&ctx, &major, &minor);
    if (status != VA_STATUS_SUCCESS) {
        printf("[SKIP] Vulkan initialization skipped (no compatible GPU or display detected in test environment)\n");
        return 0;
    }

    printf("[INFO] Driver initialized: VA-API %d.%d (%s)\n", major, minor, ctx.str_vendor);

    /* 1. Query Profiles (with count-only check and full list check) */
    int num_profiles = 0;
    status = ctx.vtable->vaQueryConfigProfiles(&ctx, NULL, &num_profiles);
    assert(status == VA_STATUS_SUCCESS);
    assert(num_profiles > 0);

    VAProfile profiles[MAX_PROFILES];
    status = ctx.vtable->vaQueryConfigProfiles(&ctx, profiles, &num_profiles);
    assert(status == VA_STATUS_SUCCESS);
    assert(num_profiles >= 5);
    int found_hevc = 0;
    for (int p = 0; p < num_profiles; p++) {
        if (profiles[p] == VAProfileHEVCMain) found_hevc = 1;
    }
    assert(found_hevc == 1 && "VAProfileHEVCMain must be advertised in profile list");
    printf("[PASS] Found %d supported VA profiles (including VAProfileHEVCMain)\n", num_profiles);

    /* 2. Query Entrypoints for H.264 Main and HEVC Main */
    int num_entrypoints = 0;
    status = ctx.vtable->vaQueryConfigEntrypoints(&ctx, VAProfileH264Main, NULL, &num_entrypoints);
    assert(status == VA_STATUS_SUCCESS);
    assert(num_entrypoints >= 1);

    VAEntrypoint entrypoints[MAX_ENTRYPOINTS];
    status = ctx.vtable->vaQueryConfigEntrypoints(&ctx, VAProfileH264Main, entrypoints, &num_entrypoints);
    assert(status == VA_STATUS_SUCCESS);
    assert(num_entrypoints >= 1);
    assert(entrypoints[0] == VAEntrypointEncSlice);

    int num_hevc_entrypoints = 0;
    status = ctx.vtable->vaQueryConfigEntrypoints(&ctx, VAProfileHEVCMain, NULL, &num_hevc_entrypoints);
    assert(status == VA_STATUS_SUCCESS);
    assert(num_hevc_entrypoints >= 1);
    status = ctx.vtable->vaQueryConfigEntrypoints(&ctx, VAProfileHEVCMain, entrypoints, &num_hevc_entrypoints);
    assert(status == VA_STATUS_SUCCESS);
    assert(entrypoints[0] == VAEntrypointEncSlice);
    printf("[PASS] H.264 and HEVC Main support VAEntrypointEncSlice entrypoint\n");

    /* 3. Create Config */
    VAConfigAttrib attribs[2];
    attribs[0].type = VAConfigAttribRTFormat;
    attribs[0].value = VA_RT_FORMAT_YUV420;
    attribs[1].type = VAConfigAttribRateControl;
    attribs[1].value = VA_RC_CBR;

    VAConfigID config_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointEncSlice, attribs, 2, &config_id);
    assert(status == VA_STATUS_SUCCESS);
    assert(config_id != VA_INVALID_ID);
    printf("[PASS] Config created with ID %d\n", config_id);

    /* 4. Query Surface Attributes (contract test for FFmpeg/OBS) */
    unsigned int num_surface_attribs = 0;
    status = ctx.vtable->vaQuerySurfaceAttributes(&ctx, config_id, NULL, &num_surface_attribs);
    assert(status == VA_STATUS_SUCCESS);
    assert(num_surface_attribs > 0);

    VASurfaceAttrib surface_attribs[8];
    status = ctx.vtable->vaQuerySurfaceAttributes(&ctx, config_id, surface_attribs, &num_surface_attribs);
    assert(status == VA_STATUS_SUCCESS);
    printf("[PASS] Surface attributes query passed (%u attributes supported)\n", num_surface_attribs);

    bc250_driver_data *driver = ctx.pDriverData;
    for (int enabled = 0; enabled <= 1; ++enabled) {
        assert(!setenv("BC250_ENABLE_DMABUF_IMPORT", enabled ? "1" : "0", 1));
        assert(!ctx.vtable->vaQuerySurfaceAttributes(&ctx, config_id, surface_attribs, &num_surface_attribs));
        unsigned types = 0;
        for (unsigned i = 0; i < num_surface_attribs; ++i)
            if (surface_attribs[i].type == VASurfaceAttribMemoryType)
                types = surface_attribs[i].value.value.i;
        assert(types & VA_SURFACE_ATTRIB_MEM_TYPE_VA);
        assert(!!(types & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) ==
               (enabled && driver->gpu.get_memory_fd_khr));
    }
    assert(!unsetenv("BC250_ENABLE_DMABUF_IMPORT"));

    /* 5. Create Surfaces */
    VASurfaceID surfaces[2];
    status = ctx.vtable->vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 2, surfaces);
    assert(status == VA_STATUS_SUCCESS);
    printf("[PASS] Allocated 2 1080p surfaces (IDs %d, %d)\n", surfaces[0], surfaces[1]);

    /* 5b. CreateSurfaces2 external-memory-import rejection (Gamescope/
     * Sunshine/Steam Link screencasting green-black-screen guard).
     * Rejects unsupported external buffer descriptors with
     * VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE while preserving
     * native VA surfaces and no-attribute allocation. */
    {
        VASurfaceID import_surfaces[1];
        assert(unsetenv("BC250_ENABLE_DMABUF_IMPORT") == 0);

        /* No attrib_list at all (FFmpeg's own vaCreateSurfaces2 call shape) must succeed */
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, NULL, 0);
        assert(status == VA_STATUS_SUCCESS);
        ctx.vtable->vaDestroySurfaces(&ctx, import_surfaces, 1);

        /* Explicit native memory attribute must succeed */
        VASurfaceAttrib native_attrib;
        memset(&native_attrib, 0, sizeof(native_attrib));
        native_attrib.type = VASurfaceAttribMemoryType;
        native_attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
        native_attrib.value.type = VAGenericValueTypeInteger;
        native_attrib.value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, &native_attrib, 1);
        assert(status == VA_STATUS_SUCCESS);
        ctx.vtable->vaDestroySurfaces(&ctx, import_surfaces, 1);

        /* Older FFmpeg native pools can supply pixel format and memory
         * values without populating the generic value type tags. */
        VASurfaceAttrib pool[] = {
            { .type = VASurfaceAttribMemoryType, .flags = VA_SURFACE_ATTRIB_SETTABLE,
              .value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_VA },
            { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
              .value.value.i = VA_FOURCC_NV12 },
        };
        assert(!ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, pool, 2));
        assert(!ctx.vtable->vaDestroySurfaces(&ctx, import_surfaces, 1));

        /* External DRM_PRIME_2 DMA-BUF (Gamescope request) must be rejected without BC250_ENABLE_DMABUF_IMPORT=1 */
        VASurfaceAttrib prime2_attrib;
        memset(&prime2_attrib, 0, sizeof(prime2_attrib));
        prime2_attrib.type = VASurfaceAttribMemoryType;
        prime2_attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
        prime2_attrib.value.type = VAGenericValueTypeInteger;
        prime2_attrib.value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
        VADRMPRIMESurfaceDescriptor prime2_desc = {
            .fourcc = VA_FOURCC_NV12, .width = 64, .height = 64,
        };
        VASurfaceAttrib prime2_attribs[] = {
            prime2_attrib,
            { .type = VASurfaceAttribExternalBufferDescriptor,
              .flags = VA_SURFACE_ATTRIB_SETTABLE,
              .value = { .type = VAGenericValueTypePointer, .value.p = &prime2_desc } },
        };
        import_surfaces[0] = VA_INVALID_ID;
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, prime2_attribs, 2);
        assert(status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        assert(import_surfaces[0] == VA_INVALID_ID);
        assert(setenv("BC250_ENABLE_DMABUF_IMPORT", "1", 1) == 0);
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, prime2_attribs, 2);
        assert(status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        assert(import_surfaces[0] == VA_INVALID_ID);
        assert(unsetenv("BC250_ENABLE_DMABUF_IMPORT") == 0);
        /* The caller can retry through its upload path after import is declined. */
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, &native_attrib, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaDestroySurfaces(&ctx, import_surfaces, 1) == VA_STATUS_SUCCESS);

        /* Older single-plane DRM_PRIME must also be rejected */
        VASurfaceAttrib prime1_attrib;
        memset(&prime1_attrib, 0, sizeof(prime1_attrib));
        prime1_attrib.type = VASurfaceAttribMemoryType;
        prime1_attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
        prime1_attrib.value.type = VAGenericValueTypeInteger;
        prime1_attrib.value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, &prime1_attrib, 1);
        assert(status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);

        /* USER_PTR must also be rejected */
        VASurfaceAttrib userptr_attrib;
        memset(&userptr_attrib, 0, sizeof(userptr_attrib));
        userptr_attrib.type = VASurfaceAttribMemoryType;
        userptr_attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
        userptr_attrib.value.type = VAGenericValueTypeInteger;
        userptr_attrib.value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR;
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64, 64,
                                               import_surfaces, 1, &userptr_attrib, 1);
        assert(status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);

        printf("[PASS] CreateSurfaces2 rejects external DMA-BUF/USER_PTR import, keeps native/no-attrib paths working\n");
    }

    /* 6. Create Context */
    VAContextID context_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateContext(&ctx, config_id, 1920, 1080, 0, surfaces, 2, &context_id);
    assert(status == VA_STATUS_SUCCESS);
    assert(context_id != VA_INVALID_ID);
    printf("[PASS] Created encode context with ID %d\n", context_id);

    /* 7. Create Coded Buffer and verify VACodedBufferSegment initialization */
    VABufferID coded_buf_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncCodedBufferType, 1024 * 1024, 1, NULL, &coded_buf_id);
    assert(status == VA_STATUS_SUCCESS);

    void *mapped_data = NULL;
    status = ctx.vtable->vaMapBuffer(&ctx, coded_buf_id, &mapped_data);
    assert(status == VA_STATUS_SUCCESS);
    assert(mapped_data != NULL);

    VACodedBufferSegment *seg = (VACodedBufferSegment *)mapped_data;
    assert(seg->buf != NULL);
    ctx.vtable->vaUnmapBuffer(&ctx, coded_buf_id);
    printf("[PASS] Coded buffer segment initialization validated\n");

    /* 8. Image transfer test (GetImage / PutImage bit-exact round-trip) */
    VAImage image1, image2;
    VAImageFormat fmt = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    status = ctx.vtable->vaCreateImage(&ctx, &fmt, 1920, 1080, &image1);
    assert(status == VA_STATUS_SUCCESS);
    status = ctx.vtable->vaCreateImage(&ctx, &fmt, 1920, 1080, &image2);
    assert(status == VA_STATUS_SUCCESS);

    /* Fill image1 with a deterministic pixel pattern */
    void *img1_ptr = NULL;
    status = ctx.vtable->vaMapBuffer(&ctx, image1.buf, &img1_ptr);
    assert(status == VA_STATUS_SUCCESS && img1_ptr != NULL);
    uint8_t *y1 = (uint8_t *)img1_ptr + image1.offsets[0];
    uint8_t *uv1 = (uint8_t *)img1_ptr + image1.offsets[1];
    for (int r = 0; r < 1080; r++) {
        for (int c = 0; c < 1920; c++) {
            y1[r * image1.pitches[0] + c] = (uint8_t)((r * 3 + c * 5) & 0xFF);
        }
    }
    for (int r = 0; r < 540; r++) {
        for (int c = 0; c < 1920; c++) {
            uv1[r * image1.pitches[1] + c] = (uint8_t)((r * 7 + c * 11) & 0xFF);
        }
    }
    ctx.vtable->vaUnmapBuffer(&ctx, image1.buf);

    /* Upload pixel data to surface */
    status = ctx.vtable->vaPutImage(&ctx, surfaces[0], image1.image_id, 0, 0, 1920, 1080, 0, 0, 1920, 1080);
    assert(status == VA_STATUS_SUCCESS);

    /* Download pixel data back from surface into image2 */
    status = ctx.vtable->vaGetImage(&ctx, surfaces[0], 0, 0, 1920, 1080, image2.image_id);
    assert(status == VA_STATUS_SUCCESS);

    /* Verify bit-exact match of uploaded vs downloaded pixels */
    void *img2_ptr = NULL;
    status = ctx.vtable->vaMapBuffer(&ctx, image2.buf, &img2_ptr);
    assert(status == VA_STATUS_SUCCESS && img2_ptr != NULL);
    const uint8_t *y2 = (const uint8_t *)img2_ptr + image2.offsets[0];
    const uint8_t *uv2 = (const uint8_t *)img2_ptr + image2.offsets[1];
    int pixel_mismatches = 0;
    for (int r = 0; r < 1080; r++) {
        for (int c = 0; c < 1920; c++) {
            if (y2[r * image2.pitches[0] + c] != (uint8_t)((r * 3 + c * 5) & 0xFF)) {
                pixel_mismatches++;
            }
        }
    }
    for (int r = 0; r < 540; r++) {
        for (int c = 0; c < 1920; c++) {
            if (uv2[r * image2.pitches[1] + c] != (uint8_t)((r * 7 + c * 11) & 0xFF)) {
                pixel_mismatches++;
            }
        }
    }
    assert(pixel_mismatches == 0 && "Pixel data mismatch in PutImage/GetImage round-trip!");
    ctx.vtable->vaUnmapBuffer(&ctx, image2.buf);
    printf("[PASS] Image transfer bit-exact round-trip verified (0 pixel mismatches across 3.1M pixels)\n");

    /* 8b. DMA-BUF export/re-import pixel round-trip. This exercises the
     * experimental zero-copy path with the strict layout this driver can
     * honestly support: its own exported linear two-plane NV12 memory. */
    setenv("BC250_ENABLE_DMABUF_IMPORT", "1", 1);
    VADRMPRIMESurfaceDescriptor prime_desc;
    memset(&prime_desc, 0, sizeof(prime_desc));
    status = ctx.vtable->vaExportSurfaceHandle(&ctx, surfaces[0],
                                               VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                               0, &prime_desc);
    if (status == VA_STATUS_SUCCESS) {
    assert(prime_desc.num_objects == 1);
    assert(prime_desc.num_layers == 1);
    assert(prime_desc.layers[0].num_planes == 2);

    check_prime2_import(&ctx, surfaces[0], VA_RT_FORMAT_YUV420);
    uintptr_t import_fd = (uintptr_t)prime_desc.objects[0].fd;
    VASurfaceAttribExternalBuffers extbuf;
    memset(&extbuf, 0, sizeof(extbuf));
    extbuf.pixel_format = VA_FOURCC_NV12;
    extbuf.width = prime_desc.width;
    extbuf.height = prime_desc.height;
    extbuf.data_size = prime_desc.objects[0].size;
    extbuf.num_planes = 2;
    extbuf.pitches[0] = prime_desc.layers[0].pitch[0];
    extbuf.pitches[1] = prime_desc.layers[0].pitch[1];
    extbuf.offsets[0] = prime_desc.layers[0].offset[0];
    extbuf.offsets[1] = prime_desc.layers[0].offset[1];
    extbuf.buffers = &import_fd;
    extbuf.num_buffers = 1;

    VASurfaceAttrib import_attribs[2];
    memset(import_attribs, 0, sizeof(import_attribs));
    import_attribs[0].type = VASurfaceAttribMemoryType;
    import_attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    import_attribs[0].value.type = VAGenericValueTypeInteger;
    import_attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    import_attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    import_attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    import_attribs[1].value.type = VAGenericValueTypePointer;
    import_attribs[1].value.value.p = &extbuf;

    VASurfaceID imported_surface = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 1920, 1080,
                                           &imported_surface, 1, import_attribs, 2);
    assert(status == VA_STATUS_SUCCESS);

    status = ctx.vtable->vaGetImage(&ctx, imported_surface, 0, 0, 1920, 1080, image2.image_id);
    assert(status == VA_STATUS_SUCCESS);
    status = ctx.vtable->vaMapBuffer(&ctx, image2.buf, &img2_ptr);
    assert(status == VA_STATUS_SUCCESS && img2_ptr != NULL);
    y2 = (const uint8_t *)img2_ptr + image2.offsets[0];
    uv2 = (const uint8_t *)img2_ptr + image2.offsets[1];
    pixel_mismatches = 0;
    for (int r = 0; r < 1080; r++) {
        for (int c = 0; c < 1920; c++) {
            if (y2[r * image2.pitches[0] + c] != (uint8_t)((r * 3 + c * 5) & 0xFF)) pixel_mismatches++;
        }
    }
    for (int r = 0; r < 540; r++) {
        for (int c = 0; c < 1920; c++) {
            if (uv2[r * image2.pitches[1] + c] != (uint8_t)((r * 7 + c * 11) & 0xFF)) pixel_mismatches++;
        }
    }
    ctx.vtable->vaUnmapBuffer(&ctx, image2.buf);
    assert(pixel_mismatches == 0 && "DMA-BUF re-import pixel mismatch");
    ctx.vtable->vaDestroySurfaces(&ctx, &imported_surface, 1);

    /* The same fd with a foreign/incompatible layout must fail cleanly. */
    uint32_t good_y_pitch = extbuf.pitches[0];
    uint32_t good_uv_offset = extbuf.offsets[1];
    uint32_t good_data_size = extbuf.data_size;
    VASurfaceID bad_surface = VA_INVALID_ID;

#define EXPECT_DMABUF_IMPORT_REJECTED() \
    do { \
        status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 1920, 1080, \
                                               &bad_surface, 1, import_attribs, 2); \
        assert(status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE); \
    } while (0)

    extbuf.pitches[0] = good_y_pitch + 16;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.pitches[0] = 0;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.pitches[0] = good_y_pitch;

    extbuf.offsets[1] = good_uv_offset + 64;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.offsets[1] = good_uv_offset;

    extbuf.num_planes = 1;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.num_planes = 2;

    extbuf.offsets[0] = 64;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.offsets[0] = 0;

    extbuf.data_size = 16;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.data_size = good_data_size;

    extbuf.width = 1280;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.width = 1920;

    extbuf.pixel_format = VA_FOURCC_I420;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.pixel_format = VA_FOURCC_NV12;

    extbuf.flags = VA_SURFACE_EXTBUF_DESC_ENABLE_TILING;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.flags = 0;

    extbuf.offsets[1] = extbuf.pitches[0] * 540u;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.offsets[1] = good_uv_offset;

    extbuf.data_size = good_uv_offset + extbuf.pitches[1] * 270u;
    EXPECT_DMABUF_IMPORT_REJECTED();
    extbuf.data_size = good_data_size;

#undef EXPECT_DMABUF_IMPORT_REJECTED

    /* A DMA-BUF whose UV plane is separated by a different amount of padding
     * must use the explicit DRM-modifier path. Strict legacy linear import
     * cannot represent this layout even though every row pitch is valid. */
    bc250_driver_data *dmabuf_drv = (bc250_driver_data *)ctx.pDriverData;
    if (dmabuf_drv->gpu.have_drm_format_modifier) {
    VASurfaceID tall_surface = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces(&ctx, 1920, 1088, VA_RT_FORMAT_YUV420, 1, &tall_surface);
    assert(status == VA_STATUS_SUCCESS);
    VAImage tall_img;
    status = ctx.vtable->vaCreateImage(&ctx, &fmt, 1920, 1088, &tall_img);
    assert(status == VA_STATUS_SUCCESS);
    void *tall_ptr = NULL;
    status = ctx.vtable->vaMapBuffer(&ctx, tall_img.buf, &tall_ptr);
    assert(status == VA_STATUS_SUCCESS && tall_ptr != NULL);
    uint8_t *ty = (uint8_t *)tall_ptr + tall_img.offsets[0];
    uint8_t *tuv = (uint8_t *)tall_ptr + tall_img.offsets[1];
    for (int r = 0; r < 1088; r++) {
        for (int c = 0; c < 1920; c++) ty[r * tall_img.pitches[0] + c] = (uint8_t)((r * 3 + c * 5) & 0xFF);
    }
    for (int r = 0; r < 544; r++) {
        for (int c = 0; c < 1920; c++) tuv[r * tall_img.pitches[1] + c] = (uint8_t)((r * 7 + c * 11) & 0xFF);
    }
    ctx.vtable->vaUnmapBuffer(&ctx, tall_img.buf);
    status = ctx.vtable->vaPutImage(&ctx, tall_surface, tall_img.image_id, 0, 0, 1920, 1088, 0, 0, 1920, 1088);
    assert(status == VA_STATUS_SUCCESS);

    VADRMPRIMESurfaceDescriptor foreign_desc;
    memset(&foreign_desc, 0, sizeof(foreign_desc));
    status = ctx.vtable->vaExportSurfaceHandle(&ctx, tall_surface,
                                               VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                               0, &foreign_desc);
    assert(status == VA_STATUS_SUCCESS);
    import_fd = (uintptr_t)foreign_desc.objects[0].fd;
    extbuf.width = 1920;
    extbuf.height = 1080;
    extbuf.data_size = foreign_desc.objects[0].size;
    extbuf.num_planes = 2;
    extbuf.pitches[0] = foreign_desc.layers[0].pitch[0];
    extbuf.pitches[1] = foreign_desc.layers[0].pitch[1];
    extbuf.offsets[0] = foreign_desc.layers[0].offset[0];
    extbuf.offsets[1] = foreign_desc.layers[0].offset[1];
    extbuf.buffers = &import_fd;
    extbuf.num_buffers = 1;
    extbuf.pixel_format = VA_FOURCC_NV12;

    VASurfaceID foreign_surface = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 1920, 1080,
                                           &foreign_surface, 1, import_attribs, 2);
    assert(status == VA_STATUS_SUCCESS);
    assert(dmabuf_drv->surfaces[foreign_surface].image.uses_drm_format_modifier);

    status = ctx.vtable->vaGetImage(&ctx, foreign_surface, 0, 0, 1920, 1080, image2.image_id);
    assert(status == VA_STATUS_SUCCESS);
    status = ctx.vtable->vaMapBuffer(&ctx, image2.buf, &img2_ptr);
    assert(status == VA_STATUS_SUCCESS && img2_ptr != NULL);
    y2 = (const uint8_t *)img2_ptr + image2.offsets[0];
    uv2 = (const uint8_t *)img2_ptr + image2.offsets[1];
    pixel_mismatches = 0;
    for (int r = 0; r < 1080; r++) {
        for (int c = 0; c < 1920; c++) {
            if (y2[r * image2.pitches[0] + c] != (uint8_t)((r * 3 + c * 5) & 0xFF)) pixel_mismatches++;
        }
    }
    for (int r = 0; r < 540; r++) {
        for (int c = 0; c < 1920; c++) {
            if (uv2[r * image2.pitches[1] + c] != (uint8_t)((r * 7 + c * 11) & 0xFF)) pixel_mismatches++;
        }
    }
    ctx.vtable->vaUnmapBuffer(&ctx, image2.buf);
    assert(pixel_mismatches == 0 && "foreign DMA-BUF layout pixel mismatch");

    VASurfaceID vpp_dst = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 1, &vpp_dst);
    assert(status == VA_STATUS_SUCCESS);
    int src_rect[4] = { 0, 0, 1920, 1080 };
    int dst_rect[4] = { 0, 0, 1920, 1080 };
    assert(gpu_compute_video_proc(&dmabuf_drv->gpu,
                                  &dmabuf_drv->surfaces[foreign_surface].image, src_rect,
                                  &dmabuf_drv->surfaces[vpp_dst].image, dst_rect) == 0);
    status = ctx.vtable->vaGetImage(&ctx, vpp_dst, 0, 0, 1920, 1080, image2.image_id);
    assert(status == VA_STATUS_SUCCESS);
    status = ctx.vtable->vaMapBuffer(&ctx, image2.buf, &img2_ptr);
    assert(status == VA_STATUS_SUCCESS && img2_ptr != NULL);
    y2 = (const uint8_t *)img2_ptr + image2.offsets[0];
    uv2 = (const uint8_t *)img2_ptr + image2.offsets[1];
    pixel_mismatches = 0;
    for (int r = 0; r < 1080; r++) {
        for (int c = 0; c < 1920; c++) {
            if (y2[r * image2.pitches[0] + c] != (uint8_t)((r * 3 + c * 5) & 0xFF)) pixel_mismatches++;
        }
    }
    for (int r = 0; r < 540; r++) {
        for (int c = 0; c < 1920; c++) {
            if (uv2[r * image2.pitches[1] + c] != (uint8_t)((r * 7 + c * 11) & 0xFF)) pixel_mismatches++;
        }
    }
    ctx.vtable->vaUnmapBuffer(&ctx, image2.buf);
    assert(pixel_mismatches == 0 && "GPU copy from foreign DMA-BUF pixel mismatch");

    ctx.vtable->vaDestroySurfaces(&ctx, &vpp_dst, 1);
    ctx.vtable->vaDestroySurfaces(&ctx, &foreign_surface, 1);
    ctx.vtable->vaDestroyImage(&ctx, tall_img.image_id);
    ctx.vtable->vaDestroySurfaces(&ctx, &tall_surface, 1);
    close(foreign_desc.objects[0].fd);
    printf("[PASS] DMA-BUF explicit foreign UV-offset layout and GPU read verified\n");

    /* Same foreign-layout import through the sixteen-bit P010 plane formats. */
    VASurfaceID tall10 = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces(&ctx, 64, 72, VA_RT_FORMAT_YUV420_10, 1, &tall10);
    assert(status == VA_STATUS_SUCCESS);
    VAImageFormat fmt10 = { .fourcc = VA_FOURCC_P010, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 24 };
    VAImage tall10_img;
    status = ctx.vtable->vaCreateImage(&ctx, &fmt10, 64, 72, &tall10_img);
    assert(status == VA_STATUS_SUCCESS);
    void *p10_ptr = NULL;
    status = ctx.vtable->vaMapBuffer(&ctx, tall10_img.buf, &p10_ptr);
    assert(status == VA_STATUS_SUCCESS && p10_ptr != NULL);
    for (int r = 0; r < 72; r++) {
        uint16_t *row = (uint16_t *)((uint8_t *)p10_ptr + tall10_img.offsets[0] + r * tall10_img.pitches[0]);
        for (int c = 0; c < 64; c++) row[c] = (uint16_t)(0x8000 | ((r * 3 + c * 5) & 0xFF));
    }
    for (int r = 0; r < 36; r++) {
        uint16_t *row = (uint16_t *)((uint8_t *)p10_ptr + tall10_img.offsets[1] + r * tall10_img.pitches[1]);
        for (int c = 0; c < 64; c++) row[c] = (uint16_t)(0x8000 | ((r * 7 + c * 11) & 0xFF));
    }
    ctx.vtable->vaUnmapBuffer(&ctx, tall10_img.buf);
    status = ctx.vtable->vaPutImage(&ctx, tall10, tall10_img.image_id, 0, 0, 64, 72, 0, 0, 64, 72);
    assert(status == VA_STATUS_SUCCESS);

    VADRMPRIMESurfaceDescriptor p10_desc;
    memset(&p10_desc, 0, sizeof(p10_desc));
    status = ctx.vtable->vaExportSurfaceHandle(&ctx, tall10,
                                               VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                               0, &p10_desc);
    assert(status == VA_STATUS_SUCCESS);
    check_prime2_import(&ctx, tall10, VA_RT_FORMAT_YUV420_10);
    import_fd = (uintptr_t)p10_desc.objects[0].fd;
    extbuf.width = 64;
    extbuf.height = 64;
    extbuf.data_size = p10_desc.objects[0].size;
    extbuf.num_planes = 2;
    extbuf.pitches[0] = p10_desc.layers[0].pitch[0];
    extbuf.pitches[1] = p10_desc.layers[0].pitch[1];
    extbuf.offsets[0] = p10_desc.layers[0].offset[0];
    extbuf.offsets[1] = p10_desc.layers[0].offset[1];
    extbuf.buffers = &import_fd;
    extbuf.num_buffers = 1;
    extbuf.pixel_format = VA_FOURCC_P010;

    VASurfaceID foreign10 = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420_10, 64, 64,
                                           &foreign10, 1, import_attribs, 2);
    assert(status == VA_STATUS_SUCCESS);
    assert(dmabuf_drv->surfaces[foreign10].image.uses_drm_format_modifier);

    VASurfaceID p10_dst = VA_INVALID_ID;
    status = ctx.vtable->vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420_10, 1, &p10_dst);
    assert(status == VA_STATUS_SUCCESS);
    int p10_src_rect[4] = { 0, 0, 64, 64 };
    int p10_dst_rect[4] = { 0, 0, 64, 64 };
    assert(gpu_compute_video_proc(&dmabuf_drv->gpu,
                                  &dmabuf_drv->surfaces[foreign10].image, p10_src_rect,
                                  &dmabuf_drv->surfaces[p10_dst].image, p10_dst_rect) == 0);

    VAImage out10_img;
    status = ctx.vtable->vaCreateImage(&ctx, &fmt10, 64, 64, &out10_img);
    assert(status == VA_STATUS_SUCCESS);
    status = ctx.vtable->vaGetImage(&ctx, p10_dst, 0, 0, 64, 64, out10_img.image_id);
    assert(status == VA_STATUS_SUCCESS);
    void *out10_ptr = NULL;
    status = ctx.vtable->vaMapBuffer(&ctx, out10_img.buf, &out10_ptr);
    assert(status == VA_STATUS_SUCCESS && out10_ptr != NULL);
    pixel_mismatches = 0;
    for (int r = 0; r < 64; r++) {
        uint16_t *row = (uint16_t *)((uint8_t *)out10_ptr + out10_img.offsets[0] + r * out10_img.pitches[0]);
        for (int c = 0; c < 64; c++) {
            if (row[c] != (uint16_t)(0x8000 | ((r * 3 + c * 5) & 0xFF))) pixel_mismatches++;
        }
    }
    for (int r = 0; r < 32; r++) {
        uint16_t *row = (uint16_t *)((uint8_t *)out10_ptr + out10_img.offsets[1] + r * out10_img.pitches[1]);
        for (int c = 0; c < 64; c++) {
            if (row[c] != (uint16_t)(0x8000 | ((r * 7 + c * 11) & 0xFF))) pixel_mismatches++;
        }
    }
    ctx.vtable->vaUnmapBuffer(&ctx, out10_img.buf);
    assert(pixel_mismatches == 0 && "P010 foreign DMA-BUF GPU copy pixel mismatch");

    ctx.vtable->vaDestroyImage(&ctx, out10_img.image_id);
    ctx.vtable->vaDestroySurfaces(&ctx, &p10_dst, 1);
    ctx.vtable->vaDestroySurfaces(&ctx, &foreign10, 1);
    ctx.vtable->vaDestroyImage(&ctx, tall10_img.image_id);
    ctx.vtable->vaDestroySurfaces(&ctx, &tall10, 1);
    close(p10_desc.objects[0].fd);
    printf("[PASS] DMA-BUF explicit foreign UV-offset P010 layout and GPU read verified\n");
    } else {
        printf("[SKIP] DMA-BUF explicit foreign layout tests (VK_EXT_image_drm_format_modifier unavailable)\n");
    }

    close(prime_desc.objects[0].fd);
    unsetenv("BC250_ENABLE_DMABUF_IMPORT");
    printf("[PASS] DMA-BUF export/re-import zero-copy pixel round-trip verified\n");
    printf("[PASS] DMA-BUF incompatible pitch/offset rejection verified\n");
    } else {
        unsetenv("BC250_ENABLE_DMABUF_IMPORT");
        printf("[SKIP] DMA-BUF export/re-import tests (external memory export unavailable)\n");
    }

    /* 9. Derive Image test */
    VAImage derived_img;
    status = ctx.vtable->vaDeriveImage(&ctx, surfaces[0], &derived_img);
    assert(status == VA_STATUS_SUCCESS);
    ctx.vtable->vaDestroyImage(&ctx, derived_img.image_id);
    printf("[PASS] Derive image and surface mapping validated\n");

    /* 10. Multi-threaded Concurrency Test (Filter & Encoder threads racing) */
    struct thread_test_args filter_args = {
        .ctx = &ctx,
        .surface = surfaces[0],
        .context_id = context_id,
        .iterations = 100,
        .error_count = 0
    };
    struct thread_test_args encoder_args = {
        .ctx = &ctx,
        .surface = surfaces[1],
        .context_id = context_id,
        .iterations = 100,
        .error_count = 0
    };

    pthread_t th1, th2;
    int r1 = pthread_create(&th1, NULL, filter_worker_thread, &filter_args);
    int r2 = pthread_create(&th2, NULL, encoder_worker_thread, &encoder_args);
    assert(r1 == 0 && r2 == 0);

    pthread_join(th1, NULL);
    pthread_join(th2, NULL);

    assert(filter_args.error_count == 0);
    assert(encoder_args.error_count == 0);
    printf("[PASS] Concurrent multi-threaded execution verified (100 iterations of filter/encoder race without collision)\n");

    /* 11. Test VAConfigAttribRateControl negotiation (VA_RC_CQP, VA_RC_VBR, and VA_RC_ICQ) */
    VAConfigAttrib rc_attrib_query = { .type = VAConfigAttribRateControl, .value = 0 };
    status = ctx.vtable->vaGetConfigAttributes(&ctx, VAProfileH264Main, VAEntrypointEncSlice, &rc_attrib_query, 1);
    assert(status == VA_STATUS_SUCCESS);
    assert((rc_attrib_query.value & (VA_RC_CBR | VA_RC_VBR | VA_RC_CQP | VA_RC_ICQ)) == (VA_RC_CBR | VA_RC_VBR | VA_RC_CQP | VA_RC_ICQ));

    VAConfigAttrib icq_attribs[2] = {
        { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420 },
        { .type = VAConfigAttribRateControl, .value = VA_RC_ICQ }
    };
    VAConfigID icq_config_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointEncSlice, icq_attribs, 2, &icq_config_id);
    assert(status == VA_STATUS_SUCCESS);
    VAContextID icq_context_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateContext(&ctx, icq_config_id, 1920, 1080, 0, surfaces, 2, &icq_context_id);
    assert(status == VA_STATUS_SUCCESS);
    bc250_driver_data *icq_drv_data = (bc250_driver_data *)ctx.pDriverData;
    assert(icq_drv_data->contexts[icq_context_id].h264_enc != NULL);
    assert(h264_encoder_get_rc_mode(icq_drv_data->contexts[icq_context_id].h264_enc) == RC_VBR);
    ctx.vtable->vaDestroyContext(&ctx, icq_context_id);
    ctx.vtable->vaDestroyConfig(&ctx, icq_config_id);
    printf("[PASS] Negotiated VA_RC_ICQ config and context creation verified (auto-VBR mapped)\n");

    VAConfigAttrib cqp_attribs[2] = {
        { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420 },
        { .type = VAConfigAttribRateControl, .value = VA_RC_CQP }
    };
    VAConfigID cqp_config_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointEncSlice, cqp_attribs, 2, &cqp_config_id);
    assert(status == VA_STATUS_SUCCESS);
    VAContextID cqp_context_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateContext(&ctx, cqp_config_id, 1920, 1080, 0, surfaces, 2, &cqp_context_id);
    assert(status == VA_STATUS_SUCCESS);
    ctx.vtable->vaDestroyContext(&ctx, cqp_context_id);
    ctx.vtable->vaDestroyConfig(&ctx, cqp_config_id);
    printf("[PASS] Negotiated VA_RC_CQP config and context creation verified\n");

    /* 12. Test HEVC VA-API pipeline (Config, Context, Sequence/Picture/Slice/Misc Params) */
    VAConfigAttrib hevc_cfg_attribs[2] = {
        { .type = VAConfigAttribRTFormat, .value = VA_RT_FORMAT_YUV420 },
        { .type = VAConfigAttribRateControl, .value = VA_RC_VBR }
    };
    VAConfigID hevc_config_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateConfig(&ctx, VAProfileHEVCMain, VAEntrypointEncSlice, hevc_cfg_attribs, 2, &hevc_config_id);
    assert(status == VA_STATUS_SUCCESS && hevc_config_id != VA_INVALID_ID);

    VAContextID hevc_context_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateContext(&ctx, hevc_config_id, 1920, 1080, 0, surfaces, 2, &hevc_context_id);
    assert(status == VA_STATUS_SUCCESS && hevc_context_id != VA_INVALID_ID);

    /* Verify HEVC context has hevc_enc created and initialized to RC_VBR */
    bc250_driver_data *drv_data = (bc250_driver_data *)ctx.pDriverData;
    bc250_context *hevc_c = &drv_data->contexts[hevc_context_id];
    assert(hevc_c->hevc_enc != NULL);
    assert(hevc_encoder_get_rc_mode(hevc_c->hevc_enc) == RC_VBR);

    /* Create and test VAEncCodedBufferType for HEVC */
    VABufferID hevc_coded_buf_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncCodedBufferType, 1024 * 1024, 1, NULL, &hevc_coded_buf_id);
    assert(status == VA_STATUS_SUCCESS && hevc_coded_buf_id != VA_INVALID_ID);

    /* Test vaBeginPicture */
    status = ctx.vtable->vaBeginPicture(&ctx, hevc_context_id, surfaces[0]);
    assert(status == VA_STATUS_SUCCESS);

    /* Render HEVC Sequence, Picture, Slice, and Misc RateControl parameters */
    VAEncSequenceParameterBufferHEVC seq_hevc;
    memset(&seq_hevc, 0, sizeof(seq_hevc));
    seq_hevc.intra_period = 60;
    seq_hevc.bits_per_second = 8000000;
    seq_hevc.pic_width_in_luma_samples = 1920;
    seq_hevc.pic_height_in_luma_samples = 1080;
    seq_hevc.vui_time_scale = 60;
    seq_hevc.vui_num_units_in_tick = 1;

    VABufferID seq_buf_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncSequenceParameterBufferType,
                                        sizeof(seq_hevc), 1, &seq_hevc, &seq_buf_id);
    assert(status == VA_STATUS_SUCCESS);

    VAEncPictureParameterBufferHEVC pic_hevc;
    memset(&pic_hevc, 0, sizeof(pic_hevc));
    pic_hevc.coded_buf = hevc_coded_buf_id;
    pic_hevc.pic_init_qp = 24;
    pic_hevc.pic_fields.bits.idr_pic_flag = 1;

    VABufferID pic_buf_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncPictureParameterBufferType,
                                        sizeof(pic_hevc), 1, &pic_hevc, &pic_buf_id);
    assert(status == VA_STATUS_SUCCESS);

    VAEncSliceParameterBufferHEVC slice_hevc;
    memset(&slice_hevc, 0, sizeof(slice_hevc));
    slice_hevc.slice_type = 2; /* I-slice */
    slice_hevc.num_ctu_in_slice = (1920 / 16) * (1080 / 16);

    VABufferID slice_buf_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncSliceParameterBufferType,
                                        sizeof(slice_hevc), 1, &slice_hevc, &slice_buf_id);
    assert(status == VA_STATUS_SUCCESS);

    /* Misc RateControl parameter buffer */
    uint8_t misc_rc_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)];
    memset(misc_rc_mem, 0, sizeof(misc_rc_mem));
    VAEncMiscParameterBuffer *pmisc = (VAEncMiscParameterBuffer *)misc_rc_mem;
    pmisc->type = VAEncMiscParameterTypeRateControl;
    VAEncMiscParameterRateControl *prc = (VAEncMiscParameterRateControl *)pmisc->data;
    prc->bits_per_second = 10000000;
    prc->target_percentage = 100;
    prc->initial_qp = 22;

    VABufferID misc_buf_id = VA_INVALID_ID;
    status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                        sizeof(misc_rc_mem), 1, misc_rc_mem, &misc_buf_id);
    assert(status == VA_STATUS_SUCCESS);

    VABufferID render_bufs[4] = { seq_buf_id, pic_buf_id, slice_buf_id, misc_buf_id };
    status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, render_bufs, 4);
    assert(status == VA_STATUS_SUCCESS);

    /* Verify that sequence, picture, and rate control parameters propagated into hevc_enc */
    assert(hevc_encoder_get_gop_size(hevc_c->hevc_enc) == 60);
    assert(hevc_encoder_get_fps(hevc_c->hevc_enc) == 60);
    assert(hevc_encoder_get_qp(hevc_c->hevc_enc) == 22);
    assert(hevc_encoder_get_bitrate(hevc_c->hevc_enc) == 10000000);
    assert(hevc_c->coded_buf_id == hevc_coded_buf_id);
    printf("[PASS] HEVC VA-API parameter buffer passing and rate control verified\n");

    /* 13. Test Dynamic Bitrate & Framerate Switching (H.264 & HEVC runtime adaptation) */
    bc250_context *h264_c = &drv_data->contexts[context_id];
    assert(h264_c->h264_enc != NULL);

    /* (a) H.264 dynamic bitrate switching via VAEncMiscParameterTypeRateControl */
    {
        uint8_t h264_misc_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)];
        memset(h264_misc_mem, 0, sizeof(h264_misc_mem));
        VAEncMiscParameterBuffer *m = (VAEncMiscParameterBuffer *)h264_misc_mem;
        m->type = VAEncMiscParameterTypeRateControl;
        VAEncMiscParameterRateControl *rc = (VAEncMiscParameterRateControl *)m->data;
        rc->bits_per_second = 12000000;
        rc->target_percentage = 100;
        rc->initial_qp = 28;

        VABufferID h264_rc_buf = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncMiscParameterBufferType,
                                            sizeof(h264_misc_mem), 1, h264_misc_mem, &h264_rc_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, context_id, &h264_rc_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(h264_encoder_get_bitrate(h264_c->h264_enc) == 12000000);
        assert(h264_encoder_get_qp(h264_c->h264_enc) == 28);
        ctx.vtable->vaDestroyBuffer(&ctx, h264_rc_buf);

        /* Switch bitrate down to 4 Mbps with 75% target percentage -> 3,000,000 bps */
        rc->bits_per_second = 4000000;
        rc->target_percentage = 75;
        rc->initial_qp = 32;
        status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncMiscParameterBufferType,
                                            sizeof(h264_misc_mem), 1, h264_misc_mem, &h264_rc_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, context_id, &h264_rc_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(h264_encoder_get_bitrate(h264_c->h264_enc) == 3000000);
        assert(h264_encoder_get_qp(h264_c->h264_enc) == 32);
        ctx.vtable->vaDestroyBuffer(&ctx, h264_rc_buf);
    }

    /* (b) H.264 dynamic framerate switching via VAEncMiscParameterTypeFrameRate */
    {
        uint8_t h264_fps_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate)];
        memset(h264_fps_mem, 0, sizeof(h264_fps_mem));
        VAEncMiscParameterBuffer *m = (VAEncMiscParameterBuffer *)h264_fps_mem;
        m->type = VAEncMiscParameterTypeFrameRate;
        VAEncMiscParameterFrameRate *fr = (VAEncMiscParameterFrameRate *)m->data;
        fr->framerate = (1 << 16) | 120; /* 120 / 1 = 120 fps */

        VABufferID h264_fps_buf = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncMiscParameterBufferType,
                                            sizeof(h264_fps_mem), 1, h264_fps_mem, &h264_fps_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, context_id, &h264_fps_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(h264_encoder_get_fps(h264_c->h264_enc) == 120);
        ctx.vtable->vaDestroyBuffer(&ctx, h264_fps_buf);

        /* Switch back to 60 fps */
        fr->framerate = (1 << 16) | 60;
        status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncMiscParameterBufferType,
                                            sizeof(h264_fps_mem), 1, h264_fps_mem, &h264_fps_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, context_id, &h264_fps_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(h264_encoder_get_fps(h264_c->h264_enc) == 60);
        ctx.vtable->vaDestroyBuffer(&ctx, h264_fps_buf);
    }

    /* (c) HEVC dynamic bitrate switching via VAEncMiscParameterTypeRateControl */
    {
        uint8_t hevc_misc_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterRateControl)];
        memset(hevc_misc_mem, 0, sizeof(hevc_misc_mem));
        VAEncMiscParameterBuffer *m = (VAEncMiscParameterBuffer *)hevc_misc_mem;
        m->type = VAEncMiscParameterTypeRateControl;
        VAEncMiscParameterRateControl *rc = (VAEncMiscParameterRateControl *)m->data;
        rc->bits_per_second = 15000000;
        rc->target_percentage = 100;
        rc->initial_qp = 20;

        VABufferID hevc_rc_buf = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                            sizeof(hevc_misc_mem), 1, hevc_misc_mem, &hevc_rc_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, &hevc_rc_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(hevc_encoder_get_bitrate(hevc_c->hevc_enc) == 15000000);
        assert(hevc_encoder_get_qp(hevc_c->hevc_enc) == 20);
        ctx.vtable->vaDestroyBuffer(&ctx, hevc_rc_buf);

        /* Switch bitrate to 5 Mbps */
        rc->bits_per_second = 5000000;
        rc->target_percentage = 100;
        rc->initial_qp = 26;
        status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                            sizeof(hevc_misc_mem), 1, hevc_misc_mem, &hevc_rc_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, &hevc_rc_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(hevc_encoder_get_bitrate(hevc_c->hevc_enc) == 5000000);
        assert(hevc_encoder_get_qp(hevc_c->hevc_enc) == 26);
        ctx.vtable->vaDestroyBuffer(&ctx, hevc_rc_buf);
    }

    /* (d) HEVC dynamic framerate switching via VAEncMiscParameterTypeFrameRate */
    {
        uint8_t hevc_fps_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterFrameRate)];
        memset(hevc_fps_mem, 0, sizeof(hevc_fps_mem));
        VAEncMiscParameterBuffer *m = (VAEncMiscParameterBuffer *)hevc_fps_mem;
        m->type = VAEncMiscParameterTypeFrameRate;
        VAEncMiscParameterFrameRate *fr = (VAEncMiscParameterFrameRate *)m->data;
        fr->framerate = (1 << 16) | 120;

        VABufferID hevc_fps_buf = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                            sizeof(hevc_fps_mem), 1, hevc_fps_mem, &hevc_fps_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, &hevc_fps_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(hevc_encoder_get_fps(hevc_c->hevc_enc) == 120);
        ctx.vtable->vaDestroyBuffer(&ctx, hevc_fps_buf);

        /* Switch back to 60 fps */
        fr->framerate = (1 << 16) | 60;
        status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                            sizeof(hevc_fps_mem), 1, hevc_fps_mem, &hevc_fps_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, &hevc_fps_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(hevc_encoder_get_fps(hevc_c->hevc_enc) == 60);
        ctx.vtable->vaDestroyBuffer(&ctx, hevc_fps_buf);
    }
    printf("[PASS] Dynamic bitrate and framerate switching verified for H.264 and HEVC\n");

    /* 14. Test Quality Range / Level Presets and Max Frame Size Constraints */
    {
        VAConfigAttrib q_attrib = { .type = VAConfigAttribEncQualityRange, .value = 0 };
        status = ctx.vtable->vaGetConfigAttributes(&ctx, VAProfileH264Main, VAEntrypointEncSlice, &q_attrib, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(q_attrib.value == 7 && "Driver must report 7 quality levels (1=Quality, 4=Balanced, 7=Speed)");

        /* (a) H.264 Quality Level (speed preset = 7) */
        uint8_t q_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterBufferQualityLevel)];
        memset(q_mem, 0, sizeof(q_mem));
        VAEncMiscParameterBuffer *m = (VAEncMiscParameterBuffer *)q_mem;
        m->type = VAEncMiscParameterTypeQualityLevel;
        VAEncMiscParameterBufferQualityLevel *ql = (VAEncMiscParameterBufferQualityLevel *)m->data;
        ql->quality_level = 7;
        VABufferID q_buf = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncMiscParameterBufferType,
                                            sizeof(q_mem), 1, q_mem, &q_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, context_id, &q_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(h264_encoder_get_quality_level(h264_c->h264_enc) == 7);
        ctx.vtable->vaDestroyBuffer(&ctx, q_buf);

        /* (b) H.264 Max Frame Size */
        uint8_t mfs_mem[sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterBufferMaxFrameSize)];
        memset(mfs_mem, 0, sizeof(mfs_mem));
        m = (VAEncMiscParameterBuffer *)mfs_mem;
        m->type = VAEncMiscParameterTypeMaxFrameSize;
        VAEncMiscParameterBufferMaxFrameSize *mfs = (VAEncMiscParameterBufferMaxFrameSize *)m->data;
        mfs->max_frame_size = 2500000;
        VABufferID mfs_buf = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, context_id, VAEncMiscParameterBufferType,
                                            sizeof(mfs_mem), 1, mfs_mem, &mfs_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, context_id, &mfs_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(h264_encoder_get_max_frame_size(h264_c->h264_enc) == 2500000);
        ctx.vtable->vaDestroyBuffer(&ctx, mfs_buf);

        /* (c) HEVC Quality Level (speed preset = 7) */
        memset(q_mem, 0, sizeof(q_mem));
        m = (VAEncMiscParameterBuffer *)q_mem;
        m->type = VAEncMiscParameterTypeQualityLevel;
        ql = (VAEncMiscParameterBufferQualityLevel *)m->data;
        ql->quality_level = 7;
        status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                            sizeof(q_mem), 1, q_mem, &q_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, &q_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(hevc_encoder_get_quality_level(hevc_c->hevc_enc) == 7);
        ctx.vtable->vaDestroyBuffer(&ctx, q_buf);

        /* (d) HEVC Max Frame Size */
        memset(mfs_mem, 0, sizeof(mfs_mem));
        m = (VAEncMiscParameterBuffer *)mfs_mem;
        m->type = VAEncMiscParameterTypeMaxFrameSize;
        mfs = (VAEncMiscParameterBufferMaxFrameSize *)m->data;
        mfs->max_frame_size = 1800000;
        status = ctx.vtable->vaCreateBuffer(&ctx, hevc_context_id, VAEncMiscParameterBufferType,
                                            sizeof(mfs_mem), 1, mfs_mem, &mfs_buf);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaRenderPicture(&ctx, hevc_context_id, &mfs_buf, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert(hevc_encoder_get_max_frame_size(hevc_c->hevc_enc) == 1800000);
        ctx.vtable->vaDestroyBuffer(&ctx, mfs_buf);
    }
    printf("[PASS] Quality level presets and max frame size constraints verified for H.264 and HEVC\n");

    /* 15. Packed-SPS VUI propagation, cropped 1080p edge padding clamp & SyncSurface slot tracking */
    {
        VAConfigAttrib packed_attr = { .type = VAConfigAttribEncPackedHeaders, .value = 0 };
        status = ctx.vtable->vaGetConfigAttributes(&ctx, VAProfileH264Main, VAEntrypointEncSlice, &packed_attr, 1);
        assert(status == VA_STATUS_SUCCESS);
        assert((packed_attr.value & VA_ENC_PACKED_HEADER_SEQUENCE) != 0);

        VASurfaceID crop_surfs[2] = { VA_INVALID_ID, VA_INVALID_ID };
        status = ctx.vtable->vaCreateSurfaces(&ctx, 320, 192, VA_RT_FORMAT_YUV420, 1, &crop_surfs[0]);
        assert(status == VA_STATUS_SUCCESS);
        status = ctx.vtable->vaCreateSurfaces(&ctx, 320, 180, VA_RT_FORMAT_YUV420, 1, &crop_surfs[1]);
        assert(status == VA_STATUS_SUCCESS);

        /* Untouched surface has no pending GPU work and must sync cleanly */
        assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);

        const char *prev_backend = getenv("BC250_H264_BACKEND");
        char saved_backend[64] = {0};
        if (prev_backend) snprintf(saved_backend, sizeof(saved_backend), "%s", prev_backend);
        setenv("BC250_H264_BACKEND", "compute", 1);

        VAContextID crop_ctx = VA_INVALID_ID;
        status = ctx.vtable->vaCreateContext(&ctx, config_id, 320, 180, VA_PROGRESSIVE, crop_surfs, 2, &crop_ctx);
        assert(status == VA_STATUS_SUCCESS);

        VABufferID crop_coded = VA_INVALID_ID;
        status = ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncCodedBufferType, 320 * 192 * 3 / 2, 1, NULL, &crop_coded);
        assert(status == VA_STATUS_SUCCESS);

        /* Build a packed SPS carrying full-range BT.709 VUI colour metadata */
        h264_sps_t packed_sps;
        h264_sps_default(&packed_sps, 320, 180, 60, PROFILE_MAIN);
        packed_sps.vui_present = true;
        packed_sps.video_signal_type_present = true;
        packed_sps.video_format = 5;
        packed_sps.video_full_range = true;
        packed_sps.colour_description_present = true;
        packed_sps.colour_primaries = 1;
        packed_sps.transfer_characteristics = 1;
        packed_sps.matrix_coefficients = 1;
        uint8_t packed_buf[256];
        size_t packed_len = bs_write_sps(packed_buf, sizeof(packed_buf), &packed_sps);
        assert(packed_len > 5);

        /* Simulate a stale VAEncPackedHeaderPicture on an aborted picture; bc250_BeginPicture must reset it */
        assert(ctx.vtable->vaBeginPicture(&ctx, crop_ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);
        VAEncPackedHeaderParameterBuffer stale_param;
        memset(&stale_param, 0, sizeof(stale_param));
        stale_param.type = VAEncPackedHeaderPicture;
        VABufferID stale_param_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncPackedHeaderParameterBufferType,
                                          sizeof(stale_param), 1, &stale_param, &stale_param_buf) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaRenderPicture(&ctx, crop_ctx, &stale_param_buf, 1) == VA_STATUS_SUCCESS);
        ctx.vtable->vaDestroyBuffer(&ctx, stale_param_buf);

        assert(ctx.vtable->vaBeginPicture(&ctx, crop_ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);

        VAEncPackedHeaderParameterBuffer seq_hdr_param;
        memset(&seq_hdr_param, 0, sizeof(seq_hdr_param));
        seq_hdr_param.type = VAEncPackedHeaderSequence;
        seq_hdr_param.bit_length = (unsigned int)(packed_len * 8);
        VABufferID hdr_param_buf = VA_INVALID_ID, hdr_data_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncPackedHeaderParameterBufferType,
                                          sizeof(seq_hdr_param), 1, &seq_hdr_param, &hdr_param_buf) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncPackedHeaderDataBufferType,
                                          1, (unsigned int)packed_len, packed_buf, &hdr_data_buf) == VA_STATUS_SUCCESS);

        VAEncSequenceParameterBufferH264 cseq;
        memset(&cseq, 0, sizeof(cseq));
        cseq.picture_width_in_mbs = 20;
        cseq.picture_height_in_mbs = 12;
        cseq.frame_cropping_flag = 1;
        cseq.frame_crop_bottom_offset = 6; /* 192 - 2*6 = 180 visible height */
        VABufferID cseq_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncSequenceParameterBufferType,
                                          sizeof(cseq), 1, &cseq, &cseq_buf) == VA_STATUS_SUCCESS);

        VAEncPictureParameterBufferH264 cpic;
        memset(&cpic, 0, sizeof(cpic));
        cpic.coded_buf = crop_coded;
        cpic.pic_init_qp = 26;
        cpic.pic_fields.bits.idr_pic_flag = 1;
        VABufferID cpic_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncPictureParameterBufferType,
                                          sizeof(cpic), 1, &cpic, &cpic_buf) == VA_STATUS_SUCCESS);

        VABufferID frame0_bufs[4] = { hdr_param_buf, hdr_data_buf, cseq_buf, cpic_buf };
        assert(ctx.vtable->vaRenderPicture(&ctx, crop_ctx, frame0_bufs, 4) == VA_STATUS_SUCCESS);

        /* Non-numeric settle timeout env var must fall back to default settle wait */
        setenv("BC250_SYNC_SURFACE_TIMEOUT_MS", "invalid", 1);
        assert(ctx.vtable->vaEndPicture(&ctx, crop_ctx) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);
        unsetenv("BC250_SYNC_SURFACE_TIMEOUT_MS");

        void *mapped_crop = NULL;
        assert(ctx.vtable->vaMapBuffer(&ctx, crop_coded, &mapped_crop) == VA_STATUS_SUCCESS && mapped_crop);
        const VACodedBufferSegment *cseg = (const VACodedBufferSegment *)mapped_crop;
        assert(cseg->size > 0 && cseg->buf != NULL);
        h264_sps_t emitted_sps = {0};
        assert(h264_parse_sps_video_signal((const uint8_t *)cseg->buf, cseg->size, &emitted_sps) == 1);
        assert(emitted_sps.video_signal_type_present == true);
        assert(emitted_sps.video_full_range == true);
        assert(emitted_sps.colour_description_present == true);
        assert(emitted_sps.colour_primaries == 1);
        assert(emitted_sps.transfer_characteristics == 1);
        assert(emitted_sps.matrix_coefficients == 1);
        ctx.vtable->vaUnmapBuffer(&ctx, crop_coded);

        /* Frame 1 onto unpadded 320x180 surface inside cropped 320x192 coded context (tests image-bounds clamp) */
        cpic.pic_fields.bits.idr_pic_flag = 0;
        VABufferID cpic_p_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, crop_ctx, VAEncPictureParameterBufferType,
                                          sizeof(cpic), 1, &cpic, &cpic_p_buf) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaBeginPicture(&ctx, crop_ctx, crop_surfs[1]) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaRenderPicture(&ctx, crop_ctx, &cpic_p_buf, 1) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaEndPicture(&ctx, crop_ctx) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[1]) == VA_STATUS_SUCCESS);

        ctx.vtable->vaDestroyBuffer(&ctx, hdr_param_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, hdr_data_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, cseq_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, cpic_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, cpic_p_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, crop_coded);
        ctx.vtable->vaDestroyContext(&ctx, crop_ctx);

        /* A deliberately tiny caller-coded-buffer request must not turn a
         * high-entropy frame into an empty successful output. The driver
         * sizes the backing store for the worst case even when the caller
         * asked for only 512 bytes. */
        VAImage noise_img;
        memset(&noise_img, 0, sizeof(noise_img));
        assert(ctx.vtable->vaCreateImage(&ctx, &fmt, 320, 180, &noise_img) == VA_STATUS_SUCCESS);
        void *noise_ptr = NULL;
        assert(ctx.vtable->vaMapBuffer(&ctx, noise_img.buf, &noise_ptr) == VA_STATUS_SUCCESS && noise_ptr);
        uint8_t *ny = (uint8_t *)noise_ptr + noise_img.offsets[0];
        uint8_t *nuv = (uint8_t *)noise_ptr + noise_img.offsets[1];
        for (int r = 0; r < 180; r++)
            for (int c = 0; c < 320; c++)
                ny[r * noise_img.pitches[0] + c] = (uint8_t)((c * 37 + r * 91 + ((c * r) >> 3)) & 0xff);
        for (int r = 0; r < 90; r++)
            for (int c = 0; c < 320; c++)
                nuv[r * noise_img.pitches[1] + c] = (uint8_t)((c * 19 + r * 53 + ((c * r) >> 2)) & 0xff);
        ctx.vtable->vaUnmapBuffer(&ctx, noise_img.buf);
        assert(ctx.vtable->vaPutImage(&ctx, crop_surfs[1], noise_img.image_id,
                                      0, 0, 320, 180, 0, 0, 320, 180) == VA_STATUS_SUCCESS);
        ctx.vtable->vaDestroyImage(&ctx, noise_img.image_id);

        VAContextID small_ctx = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateContext(&ctx, config_id, 320, 180, VA_PROGRESSIVE,
                                           &crop_surfs[1], 1, &small_ctx) == VA_STATUS_SUCCESS);
        VABufferID small_coded = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, small_ctx, VAEncCodedBufferType, 512, 1, NULL, &small_coded) == VA_STATUS_SUCCESS);
        assert(drv_data->buffers[small_coded].size >= 320u * 180u * 4u + 65536u);

        VAEncPictureParameterBufferH264 small_pic;
        memset(&small_pic, 0, sizeof(small_pic));
        small_pic.coded_buf = small_coded;
        small_pic.pic_init_qp = 12;
        small_pic.pic_fields.bits.idr_pic_flag = 1;
        VABufferID small_pic_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, small_ctx, VAEncPictureParameterBufferType,
                                          sizeof(small_pic), 1, &small_pic, &small_pic_buf) == VA_STATUS_SUCCESS);
        setenv("BC250_FORCE_QP", "12", 1);
        assert(ctx.vtable->vaBeginPicture(&ctx, small_ctx, crop_surfs[1]) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaRenderPicture(&ctx, small_ctx, &small_pic_buf, 1) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaEndPicture(&ctx, small_ctx) == VA_STATUS_SUCCESS);
        unsetenv("BC250_FORCE_QP");
        assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[1]) == VA_STATUS_SUCCESS);

        void *mapped_small = NULL;
        assert(ctx.vtable->vaMapBuffer(&ctx, small_coded, &mapped_small) == VA_STATUS_SUCCESS && mapped_small);
        const VACodedBufferSegment *small_seg = (const VACodedBufferSegment *)mapped_small;
        assert(small_seg->size > 512 && small_seg->buf != NULL);
        ctx.vtable->vaUnmapBuffer(&ctx, small_coded);

        /* Force the final copy to fail on a reused buffer, then restore
         * capacity. A deferred failure belongs to MapBuffer, even when
         * SyncSurface already finished the pending encode. */
        for (unsigned capacity = 0; capacity <= 1; capacity++) {
            assert(ctx.vtable->vaBufferSetNumElements(&ctx, small_coded, capacity) == VA_STATUS_SUCCESS);
            assert(ctx.vtable->vaBeginPicture(&ctx, small_ctx, crop_surfs[1]) == VA_STATUS_SUCCESS);
            assert(ctx.vtable->vaRenderPicture(&ctx, small_ctx, &small_pic_buf, 1) == VA_STATUS_SUCCESS);
            status = ctx.vtable->vaEndPicture(&ctx, small_ctx);
            assert(status == (!capacity && !drv_data->contexts[small_ctx].has_pending_frame
                              ? VA_STATUS_ERROR_ENCODING_ERROR : VA_STATUS_SUCCESS));
            assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[1]) == VA_STATUS_SUCCESS);
            status = ctx.vtable->vaMapBuffer(&ctx, small_coded, &mapped_small);
            if (!capacity) {
                assert(status == VA_STATUS_ERROR_ENCODING_ERROR && !mapped_small);
                const VACodedBufferSegment *failed = drv_data->buffers[small_coded].data;
                assert(!failed->size && failed->status == VA_CODED_BUF_STATUS_BAD_BITSTREAM);
            } else {
                assert(status == VA_STATUS_SUCCESS && mapped_small);
                assert(((VACodedBufferSegment *)mapped_small)->size > 0);
                ctx.vtable->vaUnmapBuffer(&ctx, small_coded);
            }
        }
        ctx.vtable->vaDestroyBuffer(&ctx, small_pic_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, small_coded);

        /* Multi-element small coded-buffer request must normalize to worst-case
         * single-element capacity without multiplying minimum * num_elements. */
        VABufferID multi_coded = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, small_ctx, VAEncCodedBufferType, 1, 1024, NULL, &multi_coded) == VA_STATUS_SUCCESS);
        assert(drv_data->buffers[multi_coded].size >= 320u * 180u * 4u + 65536u);
        assert(drv_data->buffers[multi_coded].num_elements == 1);
        assert(drv_data->buffers[multi_coded].alloc_bytes == drv_data->buffers[multi_coded].size);
        ctx.vtable->vaDestroyBuffer(&ctx, multi_coded);

        /* vaBufferSetNumElements must enforce initial allocation capacity bounds. */
        VABufferID elem_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, small_ctx, VASliceParameterBufferType,
                                          sizeof(VASliceParameterBufferH264), 4, NULL, &elem_buf) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaBufferSetNumElements(&ctx, elem_buf, 2) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaBufferSetNumElements(&ctx, elem_buf, 5) == VA_STATUS_ERROR_INVALID_PARAMETER);
        ctx.vtable->vaDestroyBuffer(&ctx, elem_buf);

        ctx.vtable->vaDestroyContext(&ctx, small_ctx);

        /* Verify Tier 3 failover skips GPU submission and leaves surface gpu_slot == -1 */
        setenv("BC250_FORCE_TIER", "3", 1);
        VAContextID t3_ctx = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateContext(&ctx, config_id, 320, 180, VA_PROGRESSIVE, crop_surfs, 2, &t3_ctx) == VA_STATUS_SUCCESS);
        unsetenv("BC250_FORCE_TIER");

        bc250_context *t3_c = &drv_data->contexts[t3_ctx];
        VABufferID t3_coded = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, t3_ctx, VAEncCodedBufferType, 320 * 192 * 3 / 2, 1, NULL, &t3_coded) == VA_STATUS_SUCCESS);

        VAEncPictureParameterBufferH264 t3_pic;
        memset(&t3_pic, 0, sizeof(t3_pic));
        t3_pic.coded_buf = t3_coded;
        t3_pic.pic_init_qp = 26;
        t3_pic.pic_fields.bits.idr_pic_flag = 1;
        VABufferID t3_pic_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, t3_ctx, VAEncPictureParameterBufferType,
                                          sizeof(t3_pic), 1, &t3_pic, &t3_pic_buf) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaBeginPicture(&ctx, t3_ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaRenderPicture(&ctx, t3_ctx, &t3_pic_buf, 1) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaEndPicture(&ctx, t3_ctx) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);

        /* Second frame is P-frame under forced Tier 3 -> must skip GPU submit cleanly */
        t3_pic.pic_fields.bits.idr_pic_flag = 0;
        VABufferID t3_p_buf = VA_INVALID_ID;
        assert(ctx.vtable->vaCreateBuffer(&ctx, t3_ctx, VAEncPictureParameterBufferType,
                                          sizeof(t3_pic), 1, &t3_pic, &t3_p_buf) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaBeginPicture(&ctx, t3_ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaRenderPicture(&ctx, t3_ctx, &t3_p_buf, 1) == VA_STATUS_SUCCESS);
        assert(ctx.vtable->vaEndPicture(&ctx, t3_ctx) == VA_STATUS_SUCCESS);
        assert(h264_encoder_last_gpu_slot(t3_c->h264_enc) == -1);
        assert(drv_data->surfaces[crop_surfs[0]].gpu_work_pending == 0);
        assert(drv_data->surfaces[crop_surfs[0]].gpu_slot == -1);
        assert(ctx.vtable->vaSyncSurface(&ctx, crop_surfs[0]) == VA_STATUS_SUCCESS);

        void *mapped_t3 = NULL;
        assert(ctx.vtable->vaMapBuffer(&ctx, t3_coded, &mapped_t3) == VA_STATUS_SUCCESS && mapped_t3);
        assert(((const VACodedBufferSegment *)mapped_t3)->size > 0);
        ctx.vtable->vaUnmapBuffer(&ctx, t3_coded);

        ctx.vtable->vaDestroyBuffer(&ctx, t3_pic_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, t3_p_buf);
        ctx.vtable->vaDestroyBuffer(&ctx, t3_coded);
        ctx.vtable->vaDestroyContext(&ctx, t3_ctx);
        ctx.vtable->vaDestroySurfaces(&ctx, crop_surfs, 2);

        if (prev_backend) setenv("BC250_H264_BACKEND", saved_backend, 1);
        else unsetenv("BC250_H264_BACKEND");

        printf("[PASS] Packed SPS VUI propagation, cropped edge padding clamp, and Tier 3 SyncSurface slot tracking verified\n");
    }

    /* Destroy HEVC parameter buffers and context */
    ctx.vtable->vaDestroyBuffer(&ctx, seq_buf_id);
    ctx.vtable->vaDestroyBuffer(&ctx, pic_buf_id);
    ctx.vtable->vaDestroyBuffer(&ctx, slice_buf_id);
    ctx.vtable->vaDestroyBuffer(&ctx, misc_buf_id);
    ctx.vtable->vaDestroyBuffer(&ctx, hevc_coded_buf_id);
    ctx.vtable->vaDestroyContext(&ctx, hevc_context_id);
    ctx.vtable->vaDestroyConfig(&ctx, hevc_config_id);

    /* Clean up images */
    ctx.vtable->vaDestroyImage(&ctx, image1.image_id);
    ctx.vtable->vaDestroyImage(&ctx, image2.image_id);
    ctx.vtable->vaDestroyBuffer(&ctx, coded_buf_id);
    ctx.vtable->vaDestroyContext(&ctx, context_id);
    ctx.vtable->vaDestroySurfaces(&ctx, surfaces, 2);
    ctx.vtable->vaDestroyConfig(&ctx, config_id);
    ctx.vtable->vaTerminate(&ctx);

    printf("=== All VA-API Driver Tests Passed Successfully! ===\n");
    return 0;
}
