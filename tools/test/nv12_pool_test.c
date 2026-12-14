/* Lifetime and layout checks on every host. A Windows build also compares
 * the visible planes of the same D3D11VA surface with both readback paths.
 * Pass an H.264-only SFTR v2 file, e.g. logs/m83-runI/stream-first10.sft. */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "../raw-recv/nv12_pool.h"

/* Zig's optimized cross build defines NDEBUG. These expressions must run. */
#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "NV12 readback check failed at line %d\n", __LINE__); \
    exit(1); \
} } while (0)

static void layout(void)
{
    sft_nv12_pool pool = {0};
    AVHWFramesContext ctx = {.sw_format = AV_PIX_FMT_NV12, .width = 1920, .height = 1088};
    AVFrame src = {.width = 1920, .height = 1080};
    AVFrame *a = av_frame_alloc(), *b = av_frame_alloc();
    CHECK(a && b);
    CHECK(!sft_nv12_prepare(&pool, a, &src, NULL));
    CHECK(sft_nv12_prepare(&pool, a, &src, &ctx));
    CHECK(!sft_nv12_prepare(&pool, a, &src, &ctx));
    CHECK(a->height == 1080 && a->width == 1920 && a->format == AV_PIX_FMT_NV12);
    CHECK(a->data[1] == a->data[0] + 1088*a->linesize[0]);
    a->data[1][539*a->linesize[1]+1919] = 0x72;
    CHECK(sft_nv12_prepare(&pool, b, &src, &ctx));
    CHECK(a->data[0] != b->data[0]);
    uint8_t *reuse = b->data[0];
    av_frame_unref(b);
    CHECK(sft_nv12_prepare(&pool, b, &src, &ctx) && reuse == b->data[0]);
    av_frame_unref(b);
    ctx.width = 1280;
    CHECK(!sft_nv12_prepare(&pool, b, &src, &ctx));
    ctx.height = src.height = 720;
    src.width = ctx.width;
    ctx.sw_format = AV_PIX_FMT_YUV420P;
    CHECK(!sft_nv12_prepare(&pool, b, &src, &ctx));
    ctx.sw_format = AV_PIX_FMT_NV12;
    CHECK(sft_nv12_prepare(&pool, b, &src, &ctx));
    CHECK(b->linesize[0] == 1280 && b->height == 720);
    sft_nv12_close(&pool);
    CHECK(a->data[1][539*a->linesize[1]+1919] == 0x72);
    av_frame_free(&a);
    av_frame_free(&b);
    sft_nv12_close(&pool);
}

#ifdef _WIN32
#include <libavcodec/avcodec.h>

static enum AVPixelFormat pick_d3d11(AVCodecContext *c, const enum AVPixelFormat *p)
{
    (void)c;
    for (; *p != AV_PIX_FMT_NONE; ++p)
        if (*p == AV_PIX_FMT_D3D11) return *p;
    return AV_PIX_FMT_NONE;
}

static void compare_readback(const char *path)
{
    FILE *in = fopen(path, "rb");
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext *c = avcodec_alloc_context3(codec);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *src = av_frame_alloc(), *a = av_frame_alloc(), *b = av_frame_alloc();
    sft_nv12_pool pool = {0};
    CHECK(in && c && codec && pkt && src && a && b);
    CHECK(av_hwdevice_ctx_create(&c->hw_device_ctx, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0) >= 0);
    c->get_format = pick_d3d11;
    c->thread_count = 1;
    c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    CHECK(avcodec_open2(c, codec, NULL) >= 0);
    unsigned n = 0;
    for (;;) {
        uint32_t hdr[8];
        size_t read = fread(hdr, 1, sizeof(hdr), in);
        if (!read && feof(in)) break;
        CHECK(read == sizeof(hdr) && hdr[0] == 0x52544653u && (hdr[1] >> 16 & 2));
        CHECK(hdr[5] > 0 && hdr[5] <= 16*1024*1024);
        CHECK(av_new_packet(pkt, (int)hdr[5]) == 0);
        CHECK(fread(pkt->data, 1, hdr[5], in) == hdr[5]);
        CHECK(avcodec_send_packet(c, pkt) == 0 && avcodec_receive_frame(c, src) == 0);
        CHECK(src->format == AV_PIX_FMT_D3D11 && src->hw_frames_ctx);
        CHECK(av_hwframe_transfer_data(a, src, 0) == 0);
        CHECK(sft_nv12_prepare(&pool, b, src, (AVHWFramesContext *)src->hw_frames_ctx->data));
        CHECK(av_hwframe_transfer_data(b, src, 0) == 0);
        CHECK(a->format == b->format && a->width == b->width && a->height == b->height);
        for (int k = 0; k < 2; ++k) {
            for (int y = 0; y < a->height/(k+1); ++y) {
                CHECK(!memcmp(a->data[k] + y*a->linesize[k], b->data[k] + y*b->linesize[k], a->width));
            }
        }
        ++n;
        av_packet_unref(pkt);
        av_frame_unref(src);
        av_frame_unref(a);
        av_frame_unref(b);
    }
    CHECK(n > 0);
    printf("D3D11VA: visible NV12 planes match for %u frames\n", n);
    av_frame_free(&src);
    av_frame_free(&a);
    av_frame_free(&b);
    av_packet_free(&pkt);
    sft_nv12_close(&pool);
    avcodec_free_context(&c);
    fclose(in);
}
#endif

int main(int argc, char **argv)
{
    layout();
    puts("NV12 pooled storage, pitch, resize and reference lifetimes OK");
#ifdef _WIN32
    for (int i = 1; i < argc; ++i) compare_readback(argv[i]);
#else
    (void)argc;
    (void)argv;
#endif
    return 0;
}
