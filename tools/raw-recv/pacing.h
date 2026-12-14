/* The display thread owns one history per live session. Keep the exact
 * 95th percentile of the last 128 decode-ready ages. No allocator or
 * sort of the entire history in the frame loop. Times are milliseconds. */
#ifndef SFT_PACING_H
#define SFT_PACING_H
#include <stdint.h>
#include <string.h>

/* Four display refreshes at 60 Hz, or two frames from a 30 fps game.
 * Both caps are ceilings. A steady stream adds no deliberate wait. */
enum { SFT_PACE_WINDOW = 128, SFT_PACE_AHEAD = 4, SFT_PACE_LIMIT_MS = 67 };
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
    const double target = sft_pace_add(p, ready_age);
    /* A cluster of stalls can dominate p95 for two seconds. Bound its
     * margin over the typical decode age as well as any single wait. */
    const double limit = p->sorted[p->n / 2] + SFT_PACE_LIMIT_MS;
    const double wait = (target < limit ? target : limit) - current_age;
    if (queued >= SFT_PACE_AHEAD || wait <= 1) return 0;
    return wait < SFT_PACE_LIMIT_MS ? (unsigned)wait : SFT_PACE_LIMIT_MS;
}
#endif
