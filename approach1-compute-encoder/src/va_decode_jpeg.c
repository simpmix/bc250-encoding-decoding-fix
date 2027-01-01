/* SPDX-License-Identifier: GPL-3.0-only
 * Reassemble a single baseline 4:2:0 scan from VA parameters. FFmpeg
 * supplies the entropy-coded segment without the JPEG interchange headers.
 */
#include "va_backend.h"
#include <stdlib.h>
#include <string.h>
#include <turbojpeg.h>

struct jpeg_frame {
    VAPictureParameterBufferJPEGBaseline pic;
    VAIQMatrixBufferJPEGBaseline quant;
    VAHuffmanTableBufferJPEGBaseline huff;
    VASliceParameterBufferJPEGBaseline slice;
    uint8_t *scan;
    size_t bytes;
};

struct jpeg_decoder {
    tjhandle handle;
    struct jpeg_frame frame;
};

static void *jpeg_create(VAProfile profile)
{
    (void)profile;
    struct jpeg_decoder *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    d->handle = tjInitDecompress();
    if (!d->handle) { free(d); return NULL; }
    return d;
}

static void jpeg_reset(void *state)
{
    struct jpeg_decoder *d = state;
    free(d->frame.scan);
    memset(&d->frame, 0, sizeof(d->frame));
}

static void jpeg_destroy(void *state)
{
    struct jpeg_decoder *d = state;
    jpeg_reset(d);
    tjDestroy(d->handle);
    free(d);
}

static VAStatus jpeg_render(void *state, const bc250_buffer *b)
{
    struct jpeg_frame *f = &((struct jpeg_decoder *)state)->frame;
    if (!b->data || b->num_elements != 1) return VA_STATUS_ERROR_INVALID_BUFFER;
    void *dst;
    size_t n;
    switch (b->type) {
    case VAPictureParameterBufferType: dst = &f->pic; n = sizeof(f->pic); break;
    case VAIQMatrixBufferType: dst = &f->quant; n = sizeof(f->quant); break;
    case VAHuffmanTableBufferType: dst = &f->huff; n = sizeof(f->huff); break;
    case VASliceParameterBufferType:
        if (f->slice.slice_data_size) return VA_STATUS_ERROR_INVALID_PARAMETER;
        dst = &f->slice; n = sizeof(f->slice); break;
    case VASliceDataBufferType:
        if (!b->size || f->scan) return VA_STATUS_ERROR_INVALID_PARAMETER;
        f->scan = malloc(b->size);
        if (!f->scan) return VA_STATUS_ERROR_ALLOCATION_FAILED;
        f->bytes = n = b->size;
        dst = f->scan;
        break;
    default: return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    if (b->size < n) return VA_STATUS_ERROR_INVALID_BUFFER;
    memcpy(dst, b->data, n);
    return VA_STATUS_SUCCESS;
}

static void put16(uint8_t **p, unsigned value)
{
    *(*p)++ = value >> 8;
    *(*p)++ = value;
}

/* Maximum header: SOI + 4 DQT + 2 pairs of DHT + SOF0 + DRI + SOS. */
enum { HEADER_MAX = 2 + 4*69 + 2*(33+183) + 19 + 6 + 14 };

static size_t jpeg_header(const struct jpeg_frame *f, uint8_t *out)
{
    uint8_t *p = out;
    put16(&p, 0xffd8);
    for (int i = 0; i < 4; i++) {
        if (!f->quant.load_quantiser_table[i]) continue;
        put16(&p, 0xffdb);
        put16(&p, 67);
        *p++ = i;
        memcpy(p, f->quant.quantiser_table[i], 64);
        p += 64;
    }
    for (int i = 0; i < 2; ++i) {
        if (!f->huff.load_huffman_table[i]) continue;
        for (int ac = 0; ac <= 1; ac++) {
            const uint8_t *counts = ac ? f->huff.huffman_table[i].num_ac_codes
                                       : f->huff.huffman_table[i].num_dc_codes;
            const uint8_t *values = ac ? f->huff.huffman_table[i].ac_values
                                       : f->huff.huffman_table[i].dc_values;
            unsigned n = 0;
            for (int j = 0; j < 16; ++j) n += counts[j];
            if (n > (ac ? 162u : 12u)) return 0;
            if (!n) continue;
            put16(&p, 0xffc4);
            put16(&p, 19 + n);
            *p++ = (ac << 4) | i;
            memcpy(p, counts, 16); p += 16;
            memcpy(p, values, n); p += n;
        }
    }
    put16(&p, 0xffc0);
    put16(&p, 17);
    *p++ = 8;
    put16(&p, f->pic.picture_height);
    put16(&p, f->pic.picture_width);
    *p++ = 3;
    for (int i = 0; i < 3; i++) {
        *p++ = f->pic.components[i].component_id;
        *p++ = (f->pic.components[i].h_sampling_factor << 4) |
               f->pic.components[i].v_sampling_factor;
        *p++ = f->pic.components[i].quantiser_table_selector;
    }
    if (f->slice.restart_interval) {
        put16(&p, 0xffdd);
        put16(&p, 4);
        put16(&p, f->slice.restart_interval);
    }
    put16(&p, 0xffda);
    put16(&p, 12);
    *p++ = 3;
    for (int i = 0; i < 3; i++) {
        *p++ = f->slice.components[i].component_selector;
        *p++ = (f->slice.components[i].dc_table_selector << 4) |
               f->slice.components[i].ac_table_selector;
    }
    *p++ = 0; *p++ = 63; *p++ = 0;
    return (size_t)(p - out);
}

static VAStatus jpeg_decode(void *state, gpu_context_t *gpu, bc250_surface *dst)
{
    struct jpeg_decoder *d = state;
    const struct jpeg_frame *f = &d->frame;
    const unsigned w = f->pic.picture_width, h = f->pic.picture_height;
    const size_t offset = f->slice.slice_data_offset, size = f->slice.slice_data_size;
    if (!w || !h || ((w | h) & 1) || w > dst->image.width || h > dst->image.height ||
        dst->image.format != GPU_IMAGE_NV12 || f->pic.num_components != 3 ||
        f->slice.num_components != 3 || f->pic.color_space || f->pic.rotation ||
        f->slice.slice_data_flag != VA_SLICE_DATA_FLAG_ALL || !size ||
        offset > f->bytes || size > f->bytes - offset || size > SIZE_MAX - HEADER_MAX - 2)
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    uint8_t *packet = malloc(HEADER_MAX + size + 2);
    if (!packet) return VA_STATUS_ERROR_ALLOCATION_FAILED;
    size_t n = jpeg_header(f, packet);
    if (!n) { free(packet); return VA_STATUS_ERROR_INVALID_PARAMETER; }
    memcpy(packet + n, f->scan + offset, size);
    n += size;
    packet[n++] = 0xff;
    packet[n++] = 0xd9;

    int width, height, sampling, space;
    if (tjDecompressHeader3(d->handle, packet, n, &width, &height, &sampling, &space) ||
        sampling != TJSAMP_420 || space != TJCS_YCbCr || width != (int)w || height != (int)h) {
        free(packet);
        return VA_STATUS_ERROR_DECODING_ERROR;
    }
    size_t pixels = (size_t)w * h;
    uint8_t *y = malloc(pixels * 2);
    if (!y) { free(packet); return VA_STATUS_ERROR_ALLOCATION_FAILED; }
    uint8_t *planes[] = { y, y + pixels, y + pixels + pixels/4 };
    int strides[] = { w, w/2, w/2 };
    int rc = tjDecompressToYUVPlanes(d->handle, packet, n, planes, w, strides, h, TJFLAG_ACCURATEDCT);
    free(packet);
    VAStatus status = VA_STATUS_ERROR_DECODING_ERROR;
    if (!rc) {
        uint8_t *uv = y + pixels + pixels/2;
        for (size_t i = 0; i < pixels/4; ++i) {
            uv[2*i] = planes[1][i];
            uv[2*i+1] = planes[2][i];
        }
        rc = gpu_compute_upload_nv12(gpu, &dst->image, dst->memory, y, w, uv, w, w, h);
        status = rc ? VA_STATUS_ERROR_OPERATION_FAILED : VA_STATUS_SUCCESS;
        if (!rc) dst->image.current_layout = VK_IMAGE_LAYOUT_GENERAL;
    }
    free(y);
    return status;
}

const struct bc250_decoder_ops bc250_jpeg_decoder = {
    jpeg_create, jpeg_destroy, jpeg_reset, jpeg_render, jpeg_decode
};
