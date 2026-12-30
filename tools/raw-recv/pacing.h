/*
 * "Smooth pacing": when to show each frame, in the game's own rhythm.
 *
 * On the Switch a frame waits for the next refresh, so its screen is even
 * however uneven the game hands its frames over (homebrew above all). The
 * stream sees the handing over, plus the time the console, the cable and the
 * decoder took - all of it varying. So: put the hand-over times back on the
 * Switch's refresh grid (its phase follows slowly), and show each frame a
 * fixed delay after its place on it. The delay is what 95 of 100 recent frames
 * needed to be ready, and moves slowly.
 *
 * The delay counts to when a frame was DECODED, not to when it was shown: that
 * included the wait itself, which after a hiccup kept itself up (20 fps shown,
 * 108 ms behind, for seconds).
 *
 * No SDL in here, so it has a host test (pacing-test.c). Times in seconds.
 */
#ifndef SFT_PACING_H
#define SFT_PACING_H
#include <string.h>

#define PACE_N       128              /* ~2 s of frames at 60 fps */
#define PACE_P       (1.0 / 60.0)     /* the Switch's refresh; a small error only shifts the phase a little */
#define PACE_MAX     0.050            /* never hold a frame back longer than this */
#define PACE_LATE    0.060            /* later than this is a hiccup, not the rhythm: not counted */

typedef struct {
    int have;
    double t;                         /* the last frame's place on the grid */
    double d;                         /* the delay now */
    double lat[PACE_N]; int n, i;     /* ready - place, of recent frames */
} pacer_t;

static void pace_reset(pacer_t *p) { memset(p, 0, sizeof(*p)); }

/* a frame the console presented at `pres`, decoded at `ready` (one clock):
 * when to show it */
static double pace_next(pacer_t *p, double pres, double ready)
{
    const double ahead = pres - p->t;
    if (!p->have || ahead > 0.25 || ahead < -0.10) {     /* the first, or after a pause: a new grid */
        pace_reset(p);
        p->have = 1;
        p->t = pres;
    } else {
        int steps = (int)(ahead / PACE_P + 0.5);
        if (steps < 1) steps = 1;                        /* two frames never share a refresh */
        const double at = p->t + steps * PACE_P;
        p->t = at + 0.05 * (pres - at);
    }
    double l = ready - p->t;
    if (l < 0) l = 0;
    if (l < PACE_LATE) { p->lat[p->i] = l; p->i = (p->i + 1) % PACE_N; if (p->n < PACE_N) p->n++; }
    if (p->n == 0) return ready;
    double s[PACE_N] = { 0 };
    for (int i = 0; i < p->n; i++) {
        const double v = p->lat[i]; int j = i - 1;
        while (j >= 0 && s[j] > v) { s[j + 1] = s[j]; j--; }
        s[j + 1] = v;
    }
    double want = s[(p->n - 1) * 95 / 100];
    if (want > PACE_MAX) want = PACE_MAX;
    if (p->n < 16) p->d = want;                          /* settle at once, then move slowly */
    else if (want > p->d) p->d += want - p->d > 0.0003 ? 0.0003 : want - p->d;
    else p->d -= p->d - want > 0.0001 ? 0.0001 : p->d - want;
    double at = p->t + p->d;
    if (at < ready) at = ready;
    if (at > ready + PACE_MAX) at = ready + PACE_MAX;
    return at;
}
#endif
