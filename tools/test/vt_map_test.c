/* Check the same frame through a mapped NV12 view and the copy fallback.
 * On macOS this exercises FFmpeg's real CVPixelBuffer pool without a display
 * or a hardware H.264 decoder. Other hosts check the error paths and lifetime. */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <libavutil/hwcontext.h>
#include <libavutil/frame.h>

static int reject_map, calls;

static int test_map(AVFrame *dst, const AVFrame *src, int flags)
{
    ++calls;
    assert(flags == AV_HWFRAME_MAP_READ);
    if (reject_map) return -1;
#ifdef __APPLE__
    return av_hwframe_map(dst, src, flags);
#else
    return av_frame_ref(dst, (AVFrame *)src->data[3]);
#endif
}

#ifndef __APPLE__
static int test_copy(AVFrame *dst, const AVFrame *src, int flags)
{
    const AVFrame *pixels = (const AVFrame *)src->data[3];
    assert(!flags);
    dst->format = pixels->format;
    dst->width = pixels->width;
    dst->height = pixels->height;
    assert(av_frame_get_buffer(dst, 64) == 0);
    return av_frame_copy(dst, pixels);
}
#define av_hwframe_transfer_data test_copy
#endif
#define av_hwframe_map test_map
#include "../raw-recv/vt_map.h"
#undef av_hwframe_map
#undef av_hwframe_transfer_data

static void check_size(int w, int h)
{
    AVFrame *hw = av_frame_alloc(), *pixels = av_frame_alloc(), *view = av_frame_alloc();
    assert(hw && pixels && view);
    pixels->format = AV_PIX_FMT_NV12;
    pixels->width = w;
    pixels->height = h;
    assert(av_frame_get_buffer(pixels, 64) == 0);
    for (int p = 0; p < 2; ++p)
        for (int y = 0; y < h >> p; ++y)
            for (int x = 0; x < w; ++x)
                pixels->data[p][y * pixels->linesize[p] + x] = (x + 31 * y + 17 * p) & 255;

#ifdef __APPLE__
    AVBufferRef *dev = NULL;
    assert(av_hwdevice_ctx_create(&dev, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, NULL, NULL, 0) == 0);
    AVBufferRef *pool = av_hwframe_ctx_alloc(dev);
    assert(pool);
    AVHWFramesContext *ctx = (AVHWFramesContext *)pool->data;
    ctx->format = AV_PIX_FMT_VIDEOTOOLBOX;
    ctx->sw_format = AV_PIX_FMT_NV12;
    ctx->width = (w + 15) & ~15;
    ctx->height = (h + 15) & ~15;
    assert(av_hwframe_ctx_init(pool) == 0);
    assert(av_hwframe_get_buffer(pool, hw, 0) == 0);
    assert(av_hwframe_transfer_data(hw, pixels, 0) == 0);
    av_buffer_unref(&pool);
    av_buffer_unref(&dev);
#else
    hw->hw_frames_ctx = av_buffer_alloc(1);
    assert(hw->hw_frames_ctx);
    hw->format = AV_PIX_FMT_VIDEOTOOLBOX;
    hw->data[3] = (uint8_t *)pixels;
#endif
    hw->width = w;
    hw->height = h;
    calls = 0;
    for (int i = 0; i < 7; ++i) {
        reject_map = i % 3 == 1;
        const int attempt = i % 3 != 2;
        assert(sft_vt_prepare(view, hw, attempt) == (attempt && !reject_map));
        /* A mapped view retains the source after the queue releases it. */
        if (i == 6) av_frame_unref(hw);
        assert(!sft_vt_layout(view, w, h + 2));
        for (int p = 0; p < 2; ++p) {
            int stride = view->linesize[p];
            view->linesize[p] = w - 1;
            assert(!sft_vt_layout(view, w, h));
            view->linesize[p] = stride;
            for (int y = 0; y < h >> p; ++y)
                assert(!memcmp(view->data[p] + y * stride, pixels->data[p] + y * pixels->linesize[p], w));
        }
        av_frame_unref(view);
    }
    assert(calls == 5);
    assert(sft_vt_prepare(view, hw, 1) == -1);
    av_frame_free(&view);
    av_frame_free(&hw);
    av_frame_free(&pixels);
    printf("NV12 %dx%d mapped and copied planes match\n", w, h);
}

int main(void)
{
    check_size(1920, 1080);
    check_size(1918, 1078);
    return 0;
}
