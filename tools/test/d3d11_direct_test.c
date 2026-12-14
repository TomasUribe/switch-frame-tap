/* Windows-only integration test. Use an H.264-only SFTR v2 recording.
 * Compare displayed RGB on the same D3D11 device with and without readback.
 * Window stays hidden and no capture hardware is accessed. */
#define SDL_MAIN_HANDLED
#define COBJMACROS
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <SDL2/SDL.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include "../raw-recv/d3d11_direct.h"
#include "../raw-recv/nv12_pool.h"

#define CHECK(cond) do { if (!(cond)) { \
    fprintf(stderr, "D3D11 direct check failed at line %d (%s): %s\n", __LINE__, #cond, SDL_GetError()); \
    exit(1); \
} } while (0)

static enum AVPixelFormat gpu(AVCodecContext *c, const enum AVPixelFormat *p)
{
    (void)c;
    for (; *p != AV_PIX_FMT_NONE; ++p) if (*p == AV_PIX_FMT_D3D11) return *p;
    return AV_PIX_FMT_NONE;
}

/* Test-only synchronization. The live renderer never spins on the GPU. */
static void completed(ID3D11DeviceContext *ctx, ID3D11Query *query)
{
    ID3D11Asynchronous *end = (ID3D11Asynchronous *)query;
    ID3D11DeviceContext_End(ctx, end);
    ID3D11DeviceContext_Flush(ctx);
    const Uint64 limit = SDL_GetTicks64() + 2000;
    HRESULT hr;
    while ((hr = ID3D11DeviceContext_GetData(ctx, end, NULL, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) == S_FALSE) {
        CHECK(SDL_GetTicks64() < limit);
        SwitchToThread();
    }
    CHECK(hr == S_OK);
}

static int cmp(const void *a, const void *b)
{
    const double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    SDL_SetMainReady();
    CHECK(argc == 2);
    FILE *in = fopen(argv[1], "rb");
    uint32_t hdr[8];
    CHECK(in && fread(hdr, 1, sizeof(hdr), in) == sizeof(hdr));
    rewind(in);
    const int w = (int)hdr[2], h = (int)hdr[3];
    CHECK(w > 0 && w <= 1920 && h > 0 && h <= 1080);
    const size_t n = (size_t)w*h;
    uint8_t *a = malloc(n * 4), *b = malloc(n * 4);
    CHECK(a && b);
    CHECK(SDL_SetHint(SDL_HINT_RENDER_DRIVER, "direct3d11") == SDL_TRUE);
    CHECK(SDL_SetHint(SDL_HINT_RENDER_DIRECT3D_THREADSAFE, "1") == SDL_TRUE);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    CHECK(SDL_Init(SDL_INIT_VIDEO) == 0);
    SDL_SetYUVConversionMode(SDL_YUV_CONVERSION_BT709);
    SDL_Window *win = SDL_CreateWindow("SFT offline check", 0, 0, w, h, SDL_WINDOW_HIDDEN);
    SDL_Renderer *r = win ? SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED) : NULL;
    int ow = 0, oh = 0;
    CHECK(win && r && SDL_GetRendererOutputSize(r, &ow, &oh) == 0 && ow == w && oh == h);
    SDL_Texture *sw = SDL_CreateTexture(r, SDL_PIXELFORMAT_NV12, SDL_TEXTUREACCESS_STREAMING, w, h);
    SDL_Texture *target = NULL;
    CHECK(sw);
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext *c = avcodec_alloc_context3(codec);
    AVPacket *pkt = av_packet_alloc();
    AVFrame *src = av_frame_alloc(), *tmp = av_frame_alloc();
    CHECK(c && codec && pkt && src && tmp);
    CHECK((c->hw_device_ctx = sft_d3d11_device(r)) != NULL);
    AVD3D11VADeviceContext *d = (AVD3D11VADeviceContext *)((AVHWDeviceContext *)c->hw_device_ctx->data)->hwctx;
    ID3D11Query *query = NULL;
    D3D11_QUERY_DESC desc = {D3D11_QUERY_EVENT, 0};
    CHECK(SUCCEEDED(ID3D11Device_CreateQuery(d->device, &desc, &query)));
    double timings[2][2][500] = {0};
    unsigned samples[2] = {0};
    c->get_format = gpu;
    c->thread_count = 1;
    c->flags |= AV_CODEC_FLAG_LOW_DELAY;
    CHECK(avcodec_open2(c, codec, NULL) >= 0);
    sft_d3d11_blit blit = {0};
    sft_nv12_pool pool = {0};
    unsigned frames = 0;
    uint64_t hist[256] = {0}, sum = 0, above = 0;
    int peak = 0;
    while (fread(hdr, 1, sizeof(hdr), in) == sizeof(hdr)) {
        CHECK(hdr[0] == 0x52544653u && (hdr[1] >> 16 & 2));
        CHECK(hdr[5] > 0 && hdr[5] <= 16*1024*1024 && av_new_packet(pkt, (int)hdr[5]) == 0);
        CHECK(fread(pkt->data, 1, hdr[5], in) == hdr[5]);
        CHECK(avcodec_send_packet(c, pkt) == 0 && avcodec_receive_frame(c, src) == 0);
        CHECK(src->format == AV_PIX_FMT_D3D11 && src->hw_frames_ctx && src->width == w && src->height == h);
        completed(d->device_context, query);
        unsigned order = frames & 1;
        int measure = frames >= 10 && frames % 49 && samples[order] < 500;
        for (unsigned pass = 0; pass < 2; ++pass) {
            unsigned direct = pass ^ order;
            Uint64 start = SDL_GetPerformanceCounter();
            if (direct) {
                target = sft_d3d11_update(&blit, r, target, src);
                CHECK(target && !SDL_GetRenderTarget(r));
            } else {
                CHECK(sft_nv12_prepare(&pool, tmp, src, (AVHWFramesContext *)src->hw_frames_ctx->data));
                CHECK(av_hwframe_transfer_data(tmp, src, 0) == 0);
                CHECK(SDL_UpdateNVTexture(sw, NULL, tmp->data[0], tmp->linesize[0], tmp->data[1], tmp->linesize[1]) == 0);
            }
            CHECK(SDL_RenderClear(r) == 0 && SDL_RenderCopy(r, direct ? target : sw, NULL, NULL) == 0);
            CHECK(SDL_RenderFlush(r) == 0);
            completed(d->device_context, query);
            if (measure) timings[order][direct][samples[order]] =
                1e6 * (SDL_GetPerformanceCounter() - start) / SDL_GetPerformanceFrequency();
            CHECK(SDL_RenderReadPixels(r, NULL, SDL_PIXELFORMAT_BGRA32, direct ? b : a, w * 4) == 0);
            SDL_RenderPresent(r);
        }
        if (measure) ++samples[order];
        uint64_t delta = 0;
        for (size_t i = 0; i < n*4; i += 4) {
            for (int j = 0; j < 3; ++j) {
                int diff = abs(a[i+j] - b[i+j]);
                hist[diff]++;
                if (diff > peak) peak = diff;
                if (diff > 4) ++above;
                delta += diff;
            }
        }
        CHECK(delta < 3*n);
        sum += delta;
        ++frames;
        if (frames % 49 == 0) {
            sft_d3d11_close(&blit);
            SDL_DestroyTexture(target);
            target = NULL;
        }
        av_packet_unref(pkt);
        av_frame_unref(src);
        av_frame_unref(tmp);
    }
    CHECK(frames > 0 && feof(in));
    double total = (double)frames*n*3;
    unsigned p99 = 0;
    uint64_t count = 0;
    for (; p99 < 255; ++p99) if ((count += hist[p99]) >= 0.99 * total) break;
    printf("%dx%d frames %u mean %.5f p99 %u peak %d >4 %.6f%%\n",
           w, h, frames, sum/total, p99, peak, 100.0*above/total);
    CHECK(sum/total < 0.1 && p99 <= 1 && peak <= 4);
    for (unsigned order = 0; order < 2; ++order) {
        unsigned m = samples[order];
        if (!m) continue;
        for (unsigned direct = 0; direct < 2; ++direct) {
            double *v = timings[order][direct];
            qsort(v, m, sizeof(*v), cmp);
            printf("first=%s method=%s n=%u median_us=%.1f p95_us=%.1f\n",
                   order ? "direct" : "readback", direct ? "direct" : "readback", m,
                   (v[(m-1)/2] + v[m/2]) * 0.5, v[(m*95 + 99)/100-1]);
        }
    }
    ID3D11Query_Release(query);
    sft_d3d11_close(&blit);
    sft_nv12_close(&pool);
    av_frame_free(&src);
    av_frame_free(&tmp);
    av_packet_free(&pkt);
    avcodec_free_context(&c);
    SDL_DestroyTexture(target);
    SDL_DestroyTexture(sw);
    SDL_DestroyRenderer(r);
    SDL_DestroyWindow(win);
    SDL_Quit();
    free(a);
    free(b);
    fclose(in);
    return 0;
}
