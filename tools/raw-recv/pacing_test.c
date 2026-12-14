/* gcc -std=c99 -O2 pacing_test.c -o /tmp/pace && /tmp/pace --bench */
#include "pacing.h"
#include <assert.h>
#include <stdio.h>
#include <time.h>

/* Original raw-view.c selection, with the same order statistic. */
static double reference_add(sft_pacing *p, double sample)
{
    p->history[p->next] = sample;
    p->next = (p->next + 1) % SFT_PACE_WINDOW;
    if (p->n < SFT_PACE_WINDOW) p->n++;
    double a[SFT_PACE_WINDOW];
    memcpy(a, p->history, sizeof(*a) * (size_t)p->n);
    for (int i = 1; i < p->n; i++) {
        const double v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) { a[j + 1] = a[j]; j--; }
        a[j + 1] = v;
    }
    return a[p->n * 95 / 100];
}

static double sample_at(uint32_t i)
{
    /* Repeated values, ramps in both directions, jitter and bursts. */
    uint32_t x = i * 2654435761u;
    x = (x ^ (x >> 16)) * 2246822519u;
    switch ((i / 512) % 5) {
        case 0: return 12 + x % 7;
        case 1: return 6 + (i % 512) / 16.0;
        case 2: return 40 - (i % 512) / 16.0;
        case 3: return i % 13 ? 16.125 : 80;
        default: return 6 + x % 40000 / 1000.0;
    }
}

static double bench(double (*add)(sft_pacing *, double), double *total)
{
    sft_pacing p = {0};
    const clock_t start = clock();
    *total = 0;
    for (uint32_t i = 0; i < 100000; ++i) *total += add(&p, sample_at(i));
    return (double)(clock() - start) * 1000.0 / CLOCKS_PER_SEC;
}

int main(int argc, char **argv)
{
    sft_pacing a = {0}, b = {0};
    for (uint32_t i = 0; i < 16384; ++i) {
        if (i % 1291 == 0) { sft_pace_reset(&a); sft_pace_reset(&b); }
        const double sample = sample_at(i);
        assert(sft_pace_add(&a, sample) == reference_add(&b, sample));
        for (int j = 1; j < a.n; j++) assert(a.sorted[j - 1] <= a.sorted[j]);
    }
    sft_pacing p = {0};
    for (int i = 0; i < 128; ++i) {
        /* Repeated render stalls never raise the decode-ready target. */
        assert(!sft_pace_wait(&p, i, i * 16, 11, i % 4 ? 11 : 89, 0));
    }
    assert(sft_pace_wait(&p, 128, 2048, 5, 8, 0) == 3);  /* 3 ms already queued */
    assert(sft_pace_wait(&p, 129, 2064, 5, 5, 1) == 6); /* small burst */
    assert(!sft_pace_wait(&p, 130, 2070, 5, 5, SFT_PACE_AHEAD));  /* pressure */
    assert(!sft_pace_wait(&p, 0, 2080, 5, 5, 0) && p.n == 1);
    assert(!sft_pace_wait(&p, 1, 2100, 200, 200, 0));
    assert(!sft_pace_wait(&p, 2, 2116, 8, 8, 0));  /* one isolated startup stall */
    assert(!sft_pace_wait(&p, 3, 2132, 200, 200, 0));
    assert(sft_pace_wait(&p, 4, 2148, 8, 8, 0) == SFT_PACE_LIMIT_MS);
    assert(sft_pace_wait(&p, 5, 2164, 8, 65, 0) == 23); /* cap relative to median */
    assert(!sft_pace_wait(&p, 6, 2664, 4, 4, 0) && p.n == 1);
    assert(!sft_pace_wait(&p, 7, 2680, 850, 850, 0) && p.n == 0);
    assert(!sft_pace_wait(&p, 8, 2696, -1, 0, 0) && p.n == 0);
    for (int i = 0; i < 128; ++i) assert(!sft_pace_wait(&p, i, i * 16, 10, 10, 0));
    for (int i = 128; i < 130; ++i) assert(!sft_pace_wait(&p, i, i * 16, 60, 60, 0));
    assert(!sft_pace_wait(&p, 130, 2080, 10, 10, 0));  /* two isolated delays */
    assert(!sft_pace_wait(&p, 131, 2096, 60, 60, 0));
    assert(sft_pace_wait(&p, 132, 2112, 10, 10, 0) == 50);  /* recurring burst */
    sft_view_intervals v = {0};
    sft_view_add(&v, 1, 1, 0);
    for (int i = 2; i <= 96; i++) sft_view_add(&v, i, 1, 16.66667);
    sft_view_add(&v, 97, 1, 50);
    sft_view_add(&v, 98, 1, 50.001);
    sft_view_add(&v, 99, 1, 90);
    sft_view_add(&v, 100, 1, 100);
    sft_view_add(&v, 101, 1, 271.01);
    assert(v.count == 100 && v.over50 == 4 && v.over100 == 1 && v.max_ns == 271010000);
    assert(sft_view_percentile(&v, 95) == 17 && sft_view_percentile(&v, 99) == 100);
    sft_view_add(&v, 102, 0, 17);
    assert(!v.count && !v.smooth);
    sft_view_add(&v, 103, 0, 50);
    assert(v.count == 1);
    sft_view_add(&v, 0, 0, 233);
    assert(!v.count);
    puts("Smooth pacing, display intervals, backlogs, stale frames and reconnects OK");
    if (argc == 2 && !strcmp(argv[1], "--bench")) {
        double old, now;
        const double t0 = bench(reference_add, &old);
        const double t1 = bench(sft_pace_add, &now);
        assert(old == now);
        printf("100000 p95 updates (CPU ms): sort %.3f sliding %.3f checksum %.3f\n", t0, t1, now);
    }
    return 0;
}
