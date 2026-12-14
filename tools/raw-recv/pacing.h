/* The display thread owns one history per live session. Keep the exact
 * 95th percentile of the last 128 decode-ready ages. No allocator or
 * sort of the entire history in the frame loop. Times are milliseconds. */
#ifndef SFT_PACING_H
#define SFT_PACING_H
#include <stdint.h>
#include <string.h>

/* Bound the optional buffer by both elapsed time and decoded successors.
 * A steady stream adds no deliberate wait. */
enum { SFT_PACE_WINDOW = 128, SFT_PACE_AHEAD = 5, SFT_PACE_LIMIT_MS = 80 };
typedef struct {
    double history[SFT_PACE_WINDOW], sorted[SFT_PACE_WINDOW];
    int n, next;
    int64_t last_pts;
    double last_rx;
} sft_pacing;

static inline int sft_pace_lower(const double *a, int n, double sample)
{
    int first = 0;
    while (first < n) {
        const int mid = first + (n - first) / 2;
        if (a[mid] < sample) first = mid + 1;
        else n = mid;
    }
    return first;
}

static inline double sft_pace_add(sft_pacing *p, double sample)
{
    double *a = p->sorted;
    const int to = sft_pace_lower(a, p->n, sample);
    if (p->n < SFT_PACE_WINDOW) {
        memmove(a + to + 1, a + to, (size_t)(p->n - to) * sizeof(*a));
        a[to] = sample;
        p->n++;
    } else if (sample != p->history[p->next]) {
        const int from = sft_pace_lower(a, p->n, p->history[p->next]);
        /* Only the values between the evicted and inserted samples move.
         * For duplicates the first equal value is interchangeable. */
        if (from < to) {
            memmove(a + from, a + from + 1, (size_t)(to - from - 1) * sizeof(*a));
            a[to - 1] = sample;
        } else {
            memmove(a + to + 1, a + to, (size_t)(from - to) * sizeof(*a));
            a[to] = sample;
        }
    }
    p->history[p->next] = sample;
    p->next = (p->next + 1) % SFT_PACE_WINDOW;
    return a[p->n * 95 / 100];
}

static inline void sft_pace_reset(sft_pacing *p) { p->n = p->next = 0; }

/* Train on when the decoder produced this frame, not when the renderer
 * picked it up after vsync or its own previous wait. Subtract queue time
 * when deciding how much slack is left. Do not hold up a backlog. */
static inline unsigned sft_pace_wait(sft_pacing *p, int64_t pts, double rx,
                                    double ready_age, double current_age, int queued)
{
    if (!(ready_age > 0 && ready_age < 500 && current_age >= ready_age && current_age < 500)) {
        sft_pace_reset(p);
        return 0;
    }
    if (p->n && (pts <= p->last_pts || rx < p->last_rx || rx - p->last_rx >= 500))
        sft_pace_reset(p);
    p->last_pts = pts;
    p->last_rx = rx;
    const double p95 = sft_pace_add(p, ready_age);
    /* At 50 observations p98 first excludes the largest sample. A full
     * window ignores two isolated stalls. During warmup also reject a
     * single late startup frame, then use the more conservative p95. */
    double target = p->n >= 50 ? p->sorted[p->n * 98 / 100] : p95;
    if (p->n > 1 && target > p->sorted[p->n - 2]) target = p->sorted[p->n - 2];
    const double limit = p->sorted[p->n / 2] + SFT_PACE_LIMIT_MS;
    const double wait = (target < limit ? target : limit) - current_age;
    if (queued >= SFT_PACE_AHEAD || wait <= 1) return 0;
    return wait < SFT_PACE_LIMIT_MS ? (unsigned)wait : SFT_PACE_LIMIT_MS;
}

/* A separate, cumulative view of the intervals after SDL_RenderPresent
 * returns. Use the console's 1 ms bins and keep uncapped stall counters.
 * Owned by the display thread, including the copy at report_start(). */
typedef struct {
    uint32_t bins[100], count, over50, over100;
    uint64_t max_ns;
    int have_pts, smooth;
    int64_t last_pts;
} sft_view_intervals;

static inline void sft_view_add(sft_view_intervals *v, int64_t pts, int smooth, double gap_ms)
{
    if (!v->have_pts || v->smooth != smooth || pts < v->last_pts) {
        *v = (sft_view_intervals){ .last_pts = pts, .have_pts = 1, .smooth = smooth };
        return;
    }
    v->last_pts = pts;
    if (!(gap_ms > 0)) return;
    const uint64_t ns = (uint64_t)(gap_ms * 1000000.0 + 0.5);
    if (!ns) return;
    const uint64_t bin = (ns - 1) / 1000000;
    ++v->bins[bin < 100 ? bin : 99];
    ++v->count;
    if (ns > 50000000) ++v->over50;
    if (ns > 100000000) ++v->over100;
    if (ns > v->max_ns) v->max_ns = ns;
}

static inline uint32_t sft_view_percentile(const sft_view_intervals *v, unsigned pct)
{
    if (!v->count || !pct || pct > 100) return 0;
    const uint64_t rank = ((uint64_t)v->count * pct + 99) / 100;
    uint32_t sum = 0;
    for (unsigned i = 0; i < 100; i++) {
        sum += v->bins[i];
        if (sum >= rank) return i + 1;
    }
    return 100;
}
#endif
