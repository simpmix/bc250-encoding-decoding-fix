/* SPDX-License-Identifier: GPL-3.0-only
 * Optional VP8 and VP9 Profile 0 bridge. One libvpx decoder owns the reference
 * history of one VA context. The client must submit complete coded frames
 * in decode order. FFmpeg includes the VP9 header and strips the VP8 tag.
 */
#include "va_backend.h"
#include <stdlib.h>
#include <string.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vp8dx.h>

struct bc250_vpx {
    vpx_codec_ctx_t codec;
    uint8_t *packet, *uv;
    size_t packet_capacity, uv_capacity;
    unsigned int bytes;
    bool vp8, keyframe, show;
    unsigned width, height, version;
    uint32_t offset, size, partition;
    bool have_picture, have_slice;
};

static void *vpx_create(VAProfile profile)
{
    struct bc250_vpx *v = calloc(1, sizeof(*v));
    if (!v) return NULL;
    vpx_codec_dec_cfg_t cfg = { .threads = 4 };
    v->vp8 = profile == VAProfileVP8Version0_3;
    vpx_codec_iface_t *iface = v->vp8 ? vpx_codec_vp8_dx() : vpx_codec_vp9_dx();
    if (vpx_codec_dec_init(&v->codec, iface, &cfg, 0) != VPX_CODEC_OK) {
        free(v);
        return NULL;
    }
    return v;
}

static void vpx_destroy(void *state)
{
    struct bc250_vpx *v = state;
    if (!v) return;
    vpx_codec_destroy(&v->codec);
    free(v->uv);
    free(v->packet);
    free(v);
}

static void vpx_reset(void *state)
{
    struct bc250_vpx *v = state;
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
static VAStatus vpx_render(void *state, const bc250_buffer *b)
{
    struct bc250_vpx *v = state;
    if (!b->data || b->num_elements != 1) return VA_STATUS_ERROR_INVALID_BUFFER;
    switch (b->type) {
    case VAPictureParameterBufferType:
        if (v->have_picture) return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (v->vp8) {
            const VAPictureParameterBufferVP8 *pic = b->data;
            if (b->size < sizeof(*pic)) return VA_STATUS_ERROR_INVALID_BUFFER;
            v->width = pic->frame_width;
            v->height = pic->frame_height;
            v->keyframe = !pic->pic_fields.bits.key_frame;
            v->version = pic->pic_fields.bits.version;
            v->show = true;
        } else {
            const VADecPictureParameterBufferVP9 *pic = b->data;
            if (b->size < sizeof(*pic)) return VA_STATUS_ERROR_INVALID_BUFFER;
            if (pic->profile != 0 || pic->bit_depth != 8)
                return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
            v->width = pic->frame_width;
            v->height = pic->frame_height;
            v->show = pic->pic_fields.bits.show_frame;
        }
        v->have_picture = true;
        break;
    case VASliceParameterBufferType:
        if (v->have_slice) return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (v->vp8) {
            const VASliceParameterBufferVP8 *sp = b->data;
            if (b->size < sizeof(*sp) || sp->slice_data_flag != VA_SLICE_DATA_FLAG_ALL)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            v->offset = sp->slice_data_offset;
            v->size = sp->slice_data_size;
            uint64_t first = (sp->macroblock_offset + 7ULL) / 8 + sp->partition_size[0];
            if (!first || first >= (1 << 19) || first > v->size)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            v->partition = first;
        } else {
            const VASliceParameterBufferVP9 *sp = b->data;
            if (b->size < sizeof(*sp) || sp->slice_data_flag != VA_SLICE_DATA_FLAG_ALL)
                return VA_STATUS_ERROR_INVALID_PARAMETER;
            v->offset = sp->slice_data_offset;
            v->size = sp->slice_data_size;
        }
        v->have_slice = true;
        break;
    case VAProbabilityBufferType:
    case VAIQMatrixBufferType:
        /* libvpx reads these from the VP8 control partition. */
        return v->vp8 ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    case VASliceDataBufferType:
        if (v->bytes || !b->size || b->size > UINT32_MAX - 10) return VA_STATUS_ERROR_INVALID_PARAMETER;
        if (!reserve(&v->packet, &v->packet_capacity, b->size + 10))
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        memcpy(v->packet + 10, b->data, b->size);
        v->bytes = b->size;
        break;
    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    return VA_STATUS_SUCCESS;
}

static VAStatus vpx_decode(void *state, gpu_context_t *gpu, bc250_surface *dst)
{
    struct bc250_vpx *v = state;
    if (!v->have_picture || !v->have_slice || !v->bytes)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    const unsigned w = v->width, h = v->height;
    const unsigned offset = v->offset, size = v->size;
    if (!size || offset > v->bytes || size > v->bytes - offset)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    if (dst->image.format != GPU_IMAGE_NV12)
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    if (!w || !h || ((w | h) & 1) || w > dst->image.width || h > dst->image.height)
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    if (!reserve(&v->uv, &v->uv_capacity, (size_t)w * h / 2))
        return VA_STATUS_ERROR_ALLOCATION_FAILED;

    uint8_t *payload = v->packet + 10 + offset;
    unsigned header = 0;
    if (v->vp8) {
        /* VA omits the VP8 frame tag and keyframe sync/dimensions. Set
         * show_frame so that even hidden reference surfaces are populated.
         * Presentation order remains the responsibility of the VA client. */
        header = v->keyframe ? 10 : 3;
        payload -= header;
        unsigned tag = (v->partition << 5) | 16 | (v->version << 1) | !v->keyframe;
        payload[0] = tag;
        payload[1] = tag >> 8;
        payload[2] = tag >> 16;
        if (v->keyframe) {
            memcpy(payload + 3, "\x9d\x01\x2a", 3);
            payload[6] = w;
            payload[7] = w >> 8;
            payload[8] = h;
            payload[9] = h >> 8;
        }
    }
    if (vpx_codec_decode(&v->codec, payload, size + header, NULL, 0) != VPX_CODEC_OK)
        return VA_STATUS_ERROR_DECODING_ERROR;
    vpx_codec_iter_t iter = NULL;
    vpx_image_t *img = vpx_codec_get_frame(&v->codec, &iter);
    vp9_ref_frame_t ref = {0};
    if (!img && !v->show) {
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

const struct bc250_decoder_ops bc250_vpx_decoder = {
    vpx_create, vpx_destroy, vpx_reset, vpx_render, vpx_decode
};
