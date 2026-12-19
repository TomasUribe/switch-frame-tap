/* The offline model uses the actual viewer policy. The Python front end
 * supplies a single segment in decoded order, with relative times in us.
 * No packets, decoding, sleeping or rendering take place here. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include "../raw-recv/pacing.h"

typedef struct {
    int64_t seq, rx, age, ready, cost;
} sample;

static void simulate(const sample *rows, size_t n, int smooth)
{
    sft_pacing p = {0};
    int64_t previous = rows[0].ready;
    size_t tail = 0;
    for (size_t i = 0; i < n; ++i) {
        const int64_t now = previous > rows[i].ready ? previous : rows[i].ready;
        while (tail < n && rows[tail].ready <= now) ++tail;
        const size_t cap = smooth ? SFT_PACE_AHEAD + 1 : 2;
        if (tail - i > cap) i = tail - cap;
        const sample *r = rows + i;
        int64_t delay = 0;
        if (smooth && r->age >= 0) {
            delay = 1000 * sft_pace_wait(&p, r->seq, r->rx / 1000.,
                (r->age + r->ready - r->rx) / 1000., (r->age + now - r->rx) / 1000.,
                (int)(tail - i - 1));
            /* The real condition wakes early when the queue fills. */
            if (i + SFT_PACE_AHEAD < n) {
                const int64_t limit = rows[i + SFT_PACE_AHEAD].ready - now;
                if (limit < delay) delay = limit > 0 ? limit : 0;
            }
        } else sft_pace_reset(&p);
        previous = now + delay + r->cost;
        printf("%d %zu %" PRId64 " %" PRId64 "\n", smooth, i, previous, delay);
    }
}

int main(void)
{
    size_t n;
    if (scanf("%zu", &n) != 1 || !n || n > 2000000) return 2;
    sample *rows = calloc(n, sizeof(*rows));
    if (!rows) return 1;
    for (size_t i = 0; i < n; ++i) {
        sample *r = rows + i;
        if (scanf("%" SCNd64 "%" SCNd64 "%" SCNd64 "%" SCNd64 "%" SCNd64,
                  &r->seq, &r->rx, &r->age, &r->ready, &r->cost) != 5 ||
            r->rx < -1000000000000LL || r->rx > r->ready || r->ready > 1000000000000LL ||
            r->age < -1 || r->age > 800000 || r->cost < 0 || r->cost > 1000000000 ||
            (i && (r->seq <= rows[i-1].seq || r->ready < rows[i-1].ready || r->rx < rows[i-1].rx))) {
            free(rows);
            return 2;
        }
    }
    simulate(rows, n, 0);
    simulate(rows, n, 1);
    free(rows);
    return 0;
}
