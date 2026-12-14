/* FFmpeg's VideoToolbox backend can expose the decoder's NV12 planes
 * directly. Keep the read lock only during upload, never while waiting in
 * the display FIFO or in SDL_RenderPresent. This still uploads to SDL. */
#ifndef SFT_VT_MAP_H
#define SFT_VT_MAP_H
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>

static inline int sft_vt_layout(const AVFrame *f, int w, int h)
{
    return w > 0 && h > 0 && !(w & 1) && !(h & 1) &&
           f->format == AV_PIX_FMT_NV12 && f->width == w && f->height == h &&
           f->data[0] && f->data[1] && f->linesize[0] >= w && f->linesize[1] >= w;
}

/* 1 = mapped, 0 = copied, -1 = unusable. Reuse one empty AVFrame.
 * Request READ alone: FFmpeg 8.1 checks the exact flags for a read-only
 * Core Video lock. av_frame_unref releases both the lock and the buffer. */
static inline int sft_vt_prepare(AVFrame *cpu, const AVFrame *hw, int try_map)
{
    av_frame_unref(cpu);
    if (hw->format != AV_PIX_FMT_VIDEOTOOLBOX || !hw->data[3] || !hw->hw_frames_ctx)
        return -1;
    if (try_map) {
        cpu->format = AV_PIX_FMT_NV12;
        if (av_hwframe_map(cpu, hw, AV_HWFRAME_MAP_READ) == 0 &&
            sft_vt_layout(cpu, hw->width, hw->height))
            return 1;
        av_frame_unref(cpu);
    }
    if (av_hwframe_transfer_data(cpu, hw, 0) < 0 ||
        !sft_vt_layout(cpu, hw->width, hw->height)) {
        av_frame_unref(cpu);
        return -1;
    }
    return 0;
}
#endif
