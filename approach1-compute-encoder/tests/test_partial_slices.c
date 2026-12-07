/* bc250-encoding-decoding-fix - partial VA slice delivery unit test */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "va_backend.h"

static bc250_buffer param_buffer_h264(VASliceParameterBufferH264 *p)
{
    bc250_buffer b;
    memset(&b, 0, sizeof(b));
    b.allocated = 1;
    b.type = VASliceParameterBufferType;
    b.size = sizeof(*p);
    b.num_elements = 1;
    b.data = p;
    return b;
}

static bc250_buffer param_buffer_hevc(VASliceParameterBufferHEVC *p)
{
    bc250_buffer b;
    memset(&b, 0, sizeof(b));
    b.allocated = 1;
    b.type = VASliceParameterBufferType;
    b.size = sizeof(*p);
    b.num_elements = 1;
    b.data = p;
    return b;
}

static bc250_buffer data_buffer(void *data, size_t size)
{
    bc250_buffer b;
    memset(&b, 0, sizeof(b));
    b.allocated = 1;
    b.type = VASliceDataBufferType;
    b.size = (unsigned int)size;
    b.num_elements = 1;
    b.data = data;
    return b;
}

static void fill_h264(VASliceParameterBufferH264 *p, uint32_t flag, uint32_t size)
{
    memset(p, 0, sizeof(*p));
    p->slice_data_size = size;
    p->slice_data_offset = 0;
    p->slice_data_flag = flag;
}

static void fill_hevc(VASliceParameterBufferHEVC *p, uint32_t flag, uint32_t size)
{
    memset(p, 0, sizeof(*p));
    p->slice_data_size = size;
    p->slice_data_offset = 0;
    p->slice_data_flag = flag;
}

static void test_h264_partial(void)
{
    bc250_context c;
    memset(&c, 0, sizeof(c));
    uint8_t a[] = { 0x00, 0x00, 0x01, 0x65 };
    uint8_t b[] = { 0xaa, 0xbb };
    uint8_t d[] = { 0xcc, 0xdd, 0xee };
    VASliceParameterBufferH264 pa, pb, pd;
    fill_h264(&pa, VA_SLICE_DATA_FLAG_BEGIN, sizeof(a));
    fill_h264(&pb, VA_SLICE_DATA_FLAG_MIDDLE, sizeof(b));
    fill_h264(&pd, VA_SLICE_DATA_FLAG_END, sizeof(d));

    bc250_buffer pbuf = param_buffer_h264(&pa);
    bc250_buffer dbuf = data_buffer(a, sizeof(a));
    assert(bc250_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);
    pbuf = param_buffer_h264(&pb);
    dbuf = data_buffer(b, sizeof(b));
    assert(bc250_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);
    pbuf = param_buffer_h264(&pd);
    dbuf = data_buffer(d, sizeof(d));
    assert(bc250_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);

    assert(c.dec_state.n_slices == 3);
    assert(bc250_dec_compact_slices(&c) == VA_STATUS_SUCCESS);
    assert(c.dec_state.n_slices == 1);
    assert(c.dec_state.slices[0].len == sizeof(a) + sizeof(b) + sizeof(d));
    assert(c.dec_state.slices[0].off == 0);
    assert(c.dec_state.n_data == sizeof(a) + sizeof(b) + sizeof(d));
    const uint8_t expect[] = { 0x00, 0x00, 0x01, 0x65, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
    assert(memcmp(c.dec_state.data, expect, sizeof(expect)) == 0);
    assert(c.dec_state.slices[0].p.slice_data_flag == VA_SLICE_DATA_FLAG_BEGIN);
    bc250_dec_free(&c);
}

static void test_h264_rejects_orphan_middle(void)
{
    bc250_context c;
    memset(&c, 0, sizeof(c));
    uint8_t x[] = { 1 };
    VASliceParameterBufferH264 p;
    fill_h264(&p, VA_SLICE_DATA_FLAG_MIDDLE, sizeof(x));
    bc250_buffer pbuf = param_buffer_h264(&p);
    bc250_buffer dbuf = data_buffer(x, sizeof(x));
    assert(bc250_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);
    assert(bc250_dec_compact_slices(&c) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bc250_dec_free(&c);
}

static void test_hevc_partial(void)
{
    bc250_context c;
    memset(&c, 0, sizeof(c));
    uint8_t a[] = { 0x00, 0x00, 0x01, 0x26 };
    uint8_t b[] = { 0x11, 0x22, 0x33 };
    uint8_t d[] = { 0x44 };
    VASliceParameterBufferHEVC pa, pb, pd;
    fill_hevc(&pa, VA_SLICE_DATA_FLAG_BEGIN, sizeof(a));
    fill_hevc(&pb, VA_SLICE_DATA_FLAG_MIDDLE, sizeof(b));
    fill_hevc(&pd, VA_SLICE_DATA_FLAG_END, sizeof(d));

    bc250_buffer pbuf = param_buffer_hevc(&pa);
    bc250_buffer dbuf = data_buffer(a, sizeof(a));
    assert(bc250_hevc_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_hevc_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);
    pbuf = param_buffer_hevc(&pb);
    dbuf = data_buffer(b, sizeof(b));
    assert(bc250_hevc_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_hevc_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);
    pbuf = param_buffer_hevc(&pd);
    dbuf = data_buffer(d, sizeof(d));
    assert(bc250_hevc_dec_render(&c, &pbuf) == VA_STATUS_SUCCESS);
    assert(bc250_hevc_dec_render(&c, &dbuf) == VA_STATUS_SUCCESS);

    assert(c.hevc_dec_state.n_slices == 3);
    assert(bc250_hevc_dec_compact_slices(&c) == VA_STATUS_SUCCESS);
    assert(c.hevc_dec_state.n_slices == 1);
    assert(c.hevc_dec_state.slices[0].len == sizeof(a) + sizeof(b) + sizeof(d));
    assert(c.hevc_dec_state.slices[0].off == 0);
    assert(c.hevc_dec_state.n_data == sizeof(a) + sizeof(b) + sizeof(d));
    const uint8_t expect[] = { 0x00, 0x00, 0x01, 0x26, 0x11, 0x22, 0x33, 0x44 };
    assert(memcmp(c.hevc_dec_state.data, expect, sizeof(expect)) == 0);
    assert(c.hevc_dec_state.slices[0].p.slice_data_flag == VA_SLICE_DATA_FLAG_BEGIN);
    bc250_hevc_dec_free(&c);
}

int main(void)
{
    test_h264_partial();
    test_h264_rejects_orphan_middle();
    test_hevc_partial();
    printf("Partial slice compaction tests passed\n");
    return 0;
}
