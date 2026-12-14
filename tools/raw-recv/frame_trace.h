/* Optional, display-thread-only diagnostics. Keep the user's settings intact.
 * Ticks are from the PC's monotonic clock. age_us is the separate duration
 * sent by the console. No packet contents or device identifiers are saved. */
#ifndef SFT_FRAME_TRACE_H
#define SFT_FRAME_TRACE_H
#include <stdio.h>
#include <stdint.h>

typedef struct {
    FILE *file;
    uint64_t start, hz, block, last_flush;
    int phase, logged;
} frame_trace;

static int trace_begin(frame_trace *tr, const char *path, unsigned seconds, uint64_t hz)
{
    if (!path) return 1;
    tr->file = report_fopen(path, "wbx");
    if (!tr->file) { perror("frame trace"); return 0; }
    tr->hz = hz;
    tr->block = seconds * hz;
    tr->logged = -1;
    fputs("phase,smooth,seq,width,height,key,bytes,age_us,audio_us,header_us,payload_us,"
          "decode_us,ready_us,pick_us,draw_us,show_us,depth,skips,underflows,resyncs,ui,vsync,"
          "wire_bytes,pcm_bytes,batch\n", tr->file);
    return 1;
}

/* Block 0 is warmup. 1..4 are off/on/on/off, followed by the preference
 * again. Only the effective decision changes. Never overwrite viewer.ini. */
static int trace_mode(frame_trace *tr, uint64_t now, int pref)
{
    if (!tr->file) return pref;
    if (!tr->start) tr->start = now;
    int phase = 0;
    if (tr->block) {
        const uint64_t elapsed = now - tr->start;
        if (elapsed >= 4 * tr->hz) {
            const uint64_t step = (elapsed - 4 * tr->hz) / tr->block;
            phase = step >= 4 ? 5 : (int)step + 1;
        }
    }
    tr->phase = phase;
    return phase >= 1 && phase <= 4 ? phase == 2 || phase == 3 : pref;
}

static long long trace_us(const frame_trace *tr, uint64_t t)
{
    /* The reader can have buffered packets before the first display pick. */
    if (!t) return -1;
    return (long long)((t >= tr->start ? (double)(t - tr->start) : -(double)(tr->start - t)) *
                       (1000000.0 / (double)tr->hz));
}

static void trace_end(frame_trace *tr)
{
    if (!tr->file) return;
    int failed = ferror(tr->file);
    if (fclose(tr->file) || failed) fprintf(stderr, "frame trace: write failed\n");
    tr->file = NULL;
}

static void trace_frame(frame_trace *tr, const live_info *p, int smooth, unsigned w, unsigned h,
                        uint64_t pick, uint64_t draw, uint64_t show, int depth, long skipped)
{
    if (!tr->file) return;
    /* No logging in trace_mode(), which runs under the decoded FIFO lock. */
    if (tr->phase != tr->logged) {
        tr->logged = tr->phase;
        fprintf(stderr, "frame trace: phase %d\n", tr->phase);
    }
    fprintf(tr->file, "%d,%d,%lld,%u,%u,%u,%u,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,%lld,"
            "%d,%ld,%ld,%ld,%d,%d,%u,%u,%d\n", tr->phase, smooth, (long long)p->pts, w, h, (unsigned)p->key,
            (unsigned)(p->kb * 1024.0f), p->age_ms < 0 ? -1LL : (long long)(p->age_ms * 1000 + .5),
            trace_us(tr, p->timing.audio), trace_us(tr, p->rx), trace_us(tr, p->timing.body),
            trace_us(tr, p->decode), trace_us(tr, p->ready), trace_us(tr, pick),
            trace_us(tr, draw), trace_us(tr, show), depth, skipped, p->timing.underflows, p->timing.resyncs,
            g_ui_open, g_vsync, p->timing.wire_bytes, p->timing.pcm_bytes, p->timing.batch);
    if (show - tr->last_flush >= tr->hz) {
        tr->last_flush = show;
        if (fflush(tr->file) || ferror(tr->file)) trace_end(tr);
    }
}
#endif
