/* SPDX-License-Identifier: GPL-3.0-only
 * Optional VP9 Profile 0 bridge. One libvpx decoder owns the reference
 * history of one VA context. The client must submit complete coded frames
 * in decode order, including the uncompressed header (as FFmpeg does).
 */
#include "va_backend.h"
#include <stdlib.h>
#include <string.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>

struct bc250_vp9 {
    vpx_codec_ctx_t codec;
    uint8_t *packet, *uv;
    size_t packet_capacity, uv_capacity;
    unsigned int bytes;
    VADecPictureParameterBufferVP9 picture;
    VASliceParameterBufferVP9 slice;
    bool have_picture, have_slice;
};

struct bc250_vp9 *bc250_vp9_create(void)
{
    struct bc250_vp9 *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    vpx_codec_dec_cfg_t cfg = { .threads = 4 };
    if (vpx_codec_dec_init(&v->codec, vpx_codec_vp9_dx(), &cfg, 0) != VPX_CODEC_OK) {
        free(v);
        return NULL;
    }
    return v;
}

void bc250_vp9_destroy(struct bc250_vp9 *v)
{
    if (!v) return;
    vpx_codec_destroy(&v->codec);
    free(v->uv);
    free(v->packet);
    free(v);
}

void bc250_vp9_reset(struct bc250_vp9 *v)
{
    v->have_picture = v->have_slice = false;
    v->bytes = 0;
}

static bool reserve(uint8_t **ptr, size_t *capacity, size_t bytes)
{
    if (*capacity >= bytes) return true;
    uint8_t *p = realloc(*ptr, bytes);
    if (!p) return false;
    *ptr = p;
    *capacity = bytes;
    return true;
}

/* Copy during RenderPicture. A client may immediately release its buffers. */
VAStatus bc250_vp9_render(struct bc250_vp9 *v, const bc250_buffer *b)
{
    if (!b->data || b->num_elements != 1) return VA_STATUS_ERROR_INVALID_BUFFER;
    switch (b->type) {
    case VAPictureParameterBufferType:
        if (v->have_picture || b->size < sizeof(v->picture))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(&v->picture, b->data, sizeof(v->picture));
        if (v->picture.profile != 0 || v->picture.bit_depth != 8)
            return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
        v->have_picture = true;
        break;
    case VASliceParameterBufferType:
        if (v->have_slice || b->size < sizeof(v->slice))
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        memcpy(&v->slice, b->data, sizeof(v->slice));
        if (v->slice.slice_data_flag != VA_SLICE_DATA_FLAG_ALL)
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        v->have_slice = true;
        break;
    case VASliceDataBufferType:
        if (v->bytes || !b->size) return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (!reserve(&v->packet, &v->packet_capacity, b->size))
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        memcpy(v->packet, b->data, b->size);
        v->bytes = b->size;
        break;
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    return VA_STATUS_SUCCESS;
}

VAStatus bc250_vp9_decode(struct bc250_vp9 *v, gpu_context_t *gpu, bc250_surface *dst)
{
    if (!v->have_picture || !v->have_slice || !v->bytes)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const unsigned w = v->picture.frame_width, h = v->picture.frame_height;
    const unsigned offset = v->slice.slice_data_offset, size = v->slice.slice_data_size;
    if (!size || offset > v->bytes || size > v->bytes - offset)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (dst->image.format != GPU_IMAGE_NV12)
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    if (!w || !h || ((w | h) & 1) || w > dst->image.width || h > dst->image.height)
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    if (!reserve(&v->uv, &v->uv_capacity, (size_t)w * h / 2))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;

    if (vpx_codec_decode(&v->codec, v->packet + offset, size, NULL, 0) != VPX_CODEC_OK)
        return VA_STATUS_ERROR_DECODING_ERROR;
    vpx_codec_iter_t iter = NULL;
    vpx_image_t *img = vpx_codec_get_frame(&v->codec, &iter);
    vp9_ref_frame_t ref = {0};
    if (!img && !v->picture.pic_fields.bits.show_frame) {
        /* An invisible alternate reference can later be shown by VA
         * without another decode. Populate its surface now. */
        int updated = 0;
        if (vpx_codec_control(&v->codec, VP8D_GET_LAST_REF_UPDATES, &updated) ||
            !(updated & 255)) return VA_STATUS_ERROR_DECODING_ERROR;
        while (!(updated & (1 << ref.idx))) ++ref.idx;
        if (vpx_codec_control(&v->codec, VP9_GET_REFERENCE, &ref))
            return VA_STATUS_ERROR_DECODING_ERROR;
        img = &ref.img;
    }
    if (!img || img->fmt != VPX_IMG_FMT_I420 || img->d_w != w || img->d_h != h)
        return VA_STATUS_ERROR_DECODING_ERROR;

    for (unsigned y = 0; y < h / 2; ++y) {
        const uint8_t *u = img->planes[1] + y * img->stride[1];
        const uint8_t *cr = img->planes[2] + y * img->stride[2];
        uint8_t *uv = v->uv + y * w;
        for (unsigned x = 0; x < w / 2; ++x) {
            uv[2*x] = u[x];
            uv[2*x+1] = cr[x];
        }
    }
    if (gpu_compute_upload_nv12(gpu, &dst->image, dst->memory, img->planes[0],
                                img->stride[0], v->uv, w, w, h))
        return VA_STATUS_ERROR_OPERATION_FAILED;
    dst->image.current_layout = VK_IMAGE_LAYOUT_GENERAL;
    return VA_STATUS_SUCCESS;
}
