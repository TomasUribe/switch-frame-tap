/* D3D11VA readback storage. The decoder owns the pool. Buffer references
 * follow each frame through the FIFO, including across decoder restarts. */
#ifndef SFT_NV12_POOL_H
#define SFT_NV12_POOL_H
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>

typedef struct {
    AVBufferPool *buffers;
    int width, height;
} sft_nv12_pool;

static inline void sft_nv12_close(sft_nv12_pool *p)
{
    av_buffer_pool_uninit(&p->buffers);
    p->width = p->height = 0;
}

/* dst must be empty. Match the hardware allocation, including any coded
 * rows beyond the visible height (e.g. 1088 for a 1080-line picture). */
static inline int sft_nv12_prepare(sft_nv12_pool *p, AVFrame *dst, const AVFrame *src,
                                   const AVHWFramesContext *ctx)
{
    enum { ALIGNMENT = 64 };
    if (!ctx || ctx->sw_format != AV_PIX_FMT_NV12 || dst->buf[0] ||
        src->width <= 0 || src->height <= 0 || src->width > ctx->width ||
        src->height > ctx->height || ctx->width > 4096 || ctx->height > 4096 ||
        (ctx->width & 1) || (ctx->height & 1)) return 0;
    if (!p->buffers || p->width != ctx->width || p->height != ctx->height) {
        const int size = av_image_get_buffer_size(AV_PIX_FMT_NV12, ctx->width, ctx->height, ALIGNMENT);
        if (size <= 0) return 0;
        sft_nv12_close(p);
        p->buffers = av_buffer_pool_init((size_t)size + ALIGNMENT, NULL);
        if (!p->buffers) return 0;
        p->width = ctx->width;
        p->height = ctx->height;
    }
    dst->buf[0] = av_buffer_pool_get(p->buffers);
    if (!dst->buf[0]) return 0;
    const int filled = av_image_fill_arrays(dst->data, dst->linesize, dst->buf[0]->data,
                                             AV_PIX_FMT_NV12, p->width, p->height, ALIGNMENT);
    if (filled < 0 || (size_t)filled > dst->buf[0]->size) {
        av_frame_unref(dst);
        return 0;
    }
    dst->width = src->width;
    dst->height = src->height;
    dst->format = AV_PIX_FMT_NV12;
    dst->extended_data = dst->data;
    return 1;
}
#endif
