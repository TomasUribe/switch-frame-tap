/* Windows live viewer. Keep the decoder surfaces on SDL's D3D11 device and
 * convert NV12 directly into a retained SDL render target. SDL still draws
 * the crop, pan, zoom, orientation and overlays. No access to SDL internals.
 * Renderer creation must opt into SDL_HINT_RENDER_DIRECT3D_THREADSAFE first. */
#pragma once
#ifdef _WIN32
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <d3d10.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <SDL2/SDL.h>

/* Call only on the render thread. Pass the owned reference to the decoder. */
static AVBufferRef *sft_d3d11_device(SDL_Renderer *ren)
{
    static const GUID iid_mt = {0x9b7e4e00, 0x342c, 0x4106, {0xa1,0x9f,0x4f,0x27,0x04,0xf6,0x89,0xf0}};
    ID3D11Device *dev = ren ? SDL_RenderGetD3D11Device(ren) : NULL;
    if (!dev) return NULL;
    ID3D10Multithread *mt = NULL;
    if ((ID3D11Device_GetCreationFlags(dev) & D3D11_CREATE_DEVICE_SINGLETHREADED) ||
        FAILED(ID3D11Device_QueryInterface(dev, &iid_mt, (void **)&mt))) {
        ID3D11Device_Release(dev);
        return NULL;
    }
    ID3D10Multithread_SetMultithreadProtected(mt, TRUE);
    BOOL protected_ok = ID3D10Multithread_GetMultithreadProtected(mt);
    ID3D10Multithread_Release(mt);
    AVBufferRef *ref = protected_ok ? av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA) : NULL;
    if (!ref) {
        ID3D11Device_Release(dev);
        return NULL;
    }
    AVHWDeviceContext *hw = (AVHWDeviceContext *)ref->data;
    AVD3D11VADeviceContext *d3d = (AVD3D11VADeviceContext *)hw->hwctx;
    d3d->device = dev;   /* FFmpeg owns the reference from SDL now. */
    if (av_hwdevice_ctx_init(ref) < 0) av_buffer_unref(&ref);
    return ref;
}

typedef struct {
    ID3D11Texture2D *nv12;
    ID3D11CommandList *convert;
    ID3D11Device *device;
    int width, height;
} sft_d3d11_blit;

static void sft_d3d11_close(sft_d3d11_blit *b)
{
    if (b->convert) ID3D11CommandList_Release(b->convert);
    if (b->nv12) ID3D11Texture2D_Release(b->nv12);
    if (b->device) ID3D11Device_Release(b->device);
    *b = (sft_d3d11_blit){0};
}

/* This is a rendering pass to the visible dimensions, without the eight
 * padding lines of a 1080p decoder surface. Sample both planes at the same
 * normalized coordinates, using bilinear chroma and BT.709 limited range. */
static const char sft_d3d11_program[] =
    "struct V { float4 p : SV_Position; float2 uv : TEXCOORD0; };"
    "V vs(uint i : SV_VertexID) { V o; o.uv=float2((i<<1)&2,i&2);"
    "o.p=float4(o.uv*float2(2,-2)+float2(-1,1),0,1);return o; }"
    "Texture2D<float> y_plane : register(t0);"
    "Texture2D<float2> uv_plane : register(t1);"
    "SamplerState linear_clamp : register(s0);"
    "float4 ps(V f) : SV_Target {"
    "float y=(y_plane.Sample(linear_clamp,f.uv)-16.0/255.0)*(255.0/219.0);"
    "float2 uv=(uv_plane.Sample(linear_clamp,f.uv)-128.0/255.0)*(255.0/224.0);"
    "return float4(y + 1.5748*uv.y, y - dot(uv,float2(0.187324,0.468124)), y + 1.8556*uv.x, 1); }";

/* Keep the target alive until the command list is released. */
static ID3D11RenderTargetView *sft_d3d11_target(SDL_Renderer *ren, SDL_Texture *target, ID3D11DeviceContext *ctx)
{
    SDL_Texture *old = SDL_GetRenderTarget(ren);
    if (old == target || SDL_SetRenderTarget(ren, target) != 0) return NULL;
    ID3D11RenderTargetView *view = NULL;
    if (SDL_RenderDrawPoint(ren, 0, 0) == 0 && SDL_RenderFlush(ren) == 0)
        ID3D11DeviceContext_OMGetRenderTargets(ctx, 1, &view, NULL);
    if (SDL_SetRenderTarget(ren, old) != 0 && view) {
        ID3D11RenderTargetView_Release(view);
        view = NULL;
    }
    return view;
}

/* Record one small pass per output texture. ExecuteCommandList restores
 * SDL's pipeline state. No back buffer or private SDL structure is retained. */
static int sft_d3d11_setup(sft_d3d11_blit *b, AVD3D11VADeviceContext *d, SDL_Renderer *ren,
                           SDL_Texture *target, int w, int h)
{
    sft_d3d11_close(b);
    ID3D11Device *dev = b->device = SDL_RenderGetD3D11Device(ren);
    if (!dev || dev != d->device) return 0;
    b->width = w;
    b->height = h;
    ID3D11DeviceContext *ctx = NULL;
    ID3D11RenderTargetView *out = NULL;
    ID3D11ShaderResourceView *planes[2] = {NULL, NULL};
    ID3D11VertexShader *vs = NULL;
    ID3D11PixelShader *ps = NULL;
    ID3D11SamplerState *sampler = NULL;
    ID3DBlob *vb = NULL, *pb = NULL;
    D3D11_TEXTURE2D_DESC td = {0};
    D3D11_SHADER_RESOURCE_VIEW_DESC sv = {0};
    D3D11_SAMPLER_DESC sd = {0};
    const D3D11_VIEWPORT viewport = {0, 0, (FLOAT)w, (FLOAT)h, 0, 1};
    HMODULE compiler = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!compiler) return 0;
    FARPROC proc = GetProcAddress(compiler, "D3DCompile");
    pD3DCompile compile = NULL;
    memcpy(&compile, &proc, sizeof(compile));
    if (!compile ||
        FAILED(compile(sft_d3d11_program, sizeof(sft_d3d11_program)-1, NULL, NULL, NULL,
                       "vs", "vs_4_0", 0, 0, &vb, NULL)) ||
        FAILED(compile(sft_d3d11_program, sizeof(sft_d3d11_program)-1, NULL, NULL, NULL,
                       "ps", "ps_4_0", 0, 0, &pb, NULL))) goto done;
    if (FAILED(ID3D11Device_CreateVertexShader(dev, vb->lpVtbl->GetBufferPointer(vb),
                vb->lpVtbl->GetBufferSize(vb), NULL, &vs)) ||
        FAILED(ID3D11Device_CreatePixelShader(dev, pb->lpVtbl->GetBufferPointer(pb),
                pb->lpVtbl->GetBufferSize(pb), NULL, &ps)) ||
        FAILED(ID3D11Device_CreateDeferredContext(dev, 0, &ctx))) goto done;

    td.Width = (UINT)w; td.Height = (UINT)h;
    td.Format = DXGI_FORMAT_NV12;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(ID3D11Device_CreateTexture2D(dev, &td, NULL, &b->nv12))) goto done;
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    for (int i = 0; i < 2; ++i) {
        sv.Format = i ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM;
        if (FAILED(ID3D11Device_CreateShaderResourceView(dev, (ID3D11Resource *)b->nv12, &sv, &planes[i]))) goto done;
    }
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxAnisotropy = 1;
    if (FAILED(ID3D11Device_CreateSamplerState(dev, &sd, &sampler))) goto done;
    out = sft_d3d11_target(ren, target, d->device_context);
    if (!out) goto done;
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, &out, NULL);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &viewport);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, ps, NULL, 0);
    ID3D11DeviceContext_PSSetSamplers(ctx, 0, 1, &sampler);
    ID3D11DeviceContext_PSSetShaderResources(ctx, 0, 2, planes);
    ID3D11DeviceContext_Draw(ctx, 3, 0);
    if (FAILED(ID3D11DeviceContext_FinishCommandList(ctx, FALSE, &b->convert))) goto done;
done:
    if (ctx) ID3D11DeviceContext_Release(ctx);
    if (out) ID3D11RenderTargetView_Release(out);
    for (int i = 0; i < 2; ++i) if (planes[i]) ID3D11ShaderResourceView_Release(planes[i]);
    if (vs) ID3D11VertexShader_Release(vs);
    if (ps) ID3D11PixelShader_Release(ps);
    if (sampler) ID3D11SamplerState_Release(sampler);
    if (vb) vb->lpVtbl->Release(vb);
    if (pb) pb->lpVtbl->Release(pb);
    FreeLibrary(compiler);
    return b->convert != NULL;
}

/* The caller closes b before destroying the target or switching renderers.
 * Each AVFrame owns its decoder surface until the blit has been submitted.
 * All GPU commands use the same protected immediate context. */
static int sft_d3d11_draw(sft_d3d11_blit *b, SDL_Renderer *ren, SDL_Texture *target, const AVFrame *src)
{
    if (!target || !src || src->format != AV_PIX_FMT_D3D11 || !src->hw_frames_ctx ||
        !src->data[0] || src->width <= 0 || src->height <= 0 || (src->width | src->height) & 1)
        return 0;
    AVHWFramesContext *f = (AVHWFramesContext *)src->hw_frames_ctx->data;
    if (!f || f->sw_format != AV_PIX_FMT_NV12 || !f->device_ctx || f->device_ctx->type != AV_HWDEVICE_TYPE_D3D11VA)
        return 0;
    AVD3D11VADeviceContext *d = (AVD3D11VADeviceContext *)f->device_ctx->hwctx;
    ID3D11Texture2D *tex = (ID3D11Texture2D *)src->data[0];
    const uintptr_t index = (uintptr_t)src->data[1];
    D3D11_TEXTURE2D_DESC td;
    ID3D11Texture2D_GetDesc(tex, &td);
    if (!d || !d->device_context || td.MipLevels != 1 || td.Format != DXGI_FORMAT_NV12 ||
        index >= td.ArraySize || (UINT)src->width > td.Width || (UINT)src->height > td.Height)
        return 0;
    if (!b->convert || b->device != d->device || b->width != src->width || b->height != src->height) {
        if (!sft_d3d11_setup(b, d, ren, target, src->width, src->height)) {
            sft_d3d11_close(b);
            return 0;
        }
    }
    /* A decoder array is not directly shader-readable. One on-device copy
     * keeps its surface available for reuse after the frame is released. */
    D3D11_BOX crop = {0, 0, 0, (UINT)src->width, (UINT)src->height, 1};
    ID3D11DeviceContext_CopySubresourceRegion(d->device_context, (ID3D11Resource *)b->nv12,
        0, 0, 0, 0, (ID3D11Resource *)tex, (UINT)index, &crop);
    ID3D11DeviceContext_ExecuteCommandList(d->device_context, b->convert, TRUE);
    return 1;
}

/* On failure the caller still owns the old texture, and the AVFrame can
 * be downloaded normally. Never publish an uninitialized render target. */
static SDL_Texture *sft_d3d11_update(sft_d3d11_blit *b, SDL_Renderer *ren, SDL_Texture *old, const AVFrame *src)
{
    SDL_Texture *target = old;
    if (!old || b->width != src->width || b->height != src->height) {
        sft_d3d11_close(b);
        target = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_TARGET, src->width, src->height);
        if (target) SDL_SetTextureBlendMode(target, SDL_BLENDMODE_NONE);
    }
    if (target && sft_d3d11_draw(b, ren, target, src)) return target;
    sft_d3d11_close(b);
    if (target && target != old) SDL_DestroyTexture(target);
    return NULL;
}
#endif
