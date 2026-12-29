/* Host test for pacing.h: cc -O2 -Wall -Wextra pacing-test.c -o pacing-test -lm && ./pacing-test */
#include "pacing.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int fails = 0;
static void check(int ok, const char *what, double a, double b)
{
    printf("%s %s (%.2f, %.2f)\n", ok ? "ok  " : "FAIL", what, a, b);
    if (!ok) fails++;
}
static double rnd(void) { return rand() / (double)RAND_MAX; }

/* frames `every` refreshes apart, handed over up to `jit` s late, ready 10 ms
 * later plus up to 4; spread of the shown gaps (ms), without and with pacing */
static void run(double period, int every, double jit, double *raw, double *paced, double *delay)
{
    pacer_t p; pace_reset(&p);
    double prev_r = 0, prev_s = 0, sr = 0, ss = 0, dl = 0; int n = 0;
    for (int f = 0; f < 3000; f++) {
        const double slot = 1.0 + f * every * period, pres = slot + jit * rnd(), ready = pres + 0.010 + 0.004 * rnd();
        double show = pace_next(&p, pres, ready);
        if (show < prev_s) show = prev_s;
        if (f > 300) {
            const double e1 = (ready - prev_r) - every * period, e2 = (show - prev_s) - every * period;
            sr += e1 * e1; ss += e2 * e2; dl += show - ready; n++;
        }
        prev_r = ready; prev_s = show;
    }
    *raw = sqrt(sr / n) * 1000; *paced = sqrt(ss / n) * 1000; *delay = dl / n * 1000;
}

int main(void)
{
    double r, s, d;
    srand(1);
    run(1 / 60.0, 1, 0.008, &r, &s, &d);  check(s < r / 3 && s < 1.2, "60 fps, uneven by 8 ms: spread raw/paced", r, s); check(d < 9, "  its delay, ms", d, 0);
    run(1 / 59.94, 1, 0.008, &r, &s, &d); check(s < r / 3 && s < 1.2, "59.94 fps: spread raw/paced", r, s);
    run(1 / 60.0, 2, 0.008, &r, &s, &d);  check(s < r / 3 && s < 1.2, "30 fps: spread raw/paced", r, s);
    run(1 / 60.0, 1, 0.0, &r, &s, &d);    check(d < 5, "an even game: delay, ms", d, s);

    /* a loading pause, then 20 frames late by 120 ms: back to normal within a second, no lasting delay */
    pacer_t p; pace_reset(&p);
    double shown = 0, worst = 0, end = 0, now = 0;
    for (int f = 0; f < 600; f++) {
        const double pres = 1 + f / 60.0 + (f >= 200 ? 1.5 : 0);
        const double ready = pres + 0.012 + (f >= 200 && f < 220 ? 0.120 : 0);
        double at = pace_next(&p, pres, ready);
        if (at < shown) at = shown;
        shown = at; now = (at - ready) * 1000;
        if (f >= 280 && now > worst) worst = now;
        end = now;
    }
    check(worst < 15 && end < 3, "after a stall: worst wait after 1 s, at the end, ms", worst, end);

    /* the show times never run backwards and are never before the frame is there */
    pace_reset(&p);
    int bad = 0; double last = 0;
    for (int f = 0; f < 5000; f++) {
        const double pres = 1 + f / 60.0 + 0.03 * rnd(), ready = pres + 0.03 * rnd(), at = pace_next(&p, pres, ready);
        if (at < ready - 1e-9 || at > ready + PACE_MAX + 1e-9) bad++;
        last = at;
    }
    check(bad == 0 && last > 0, "never before it is ready, never over 50 ms after", bad, 0);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
