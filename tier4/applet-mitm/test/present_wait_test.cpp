#include "present_wait.hpp"
#include <algorithm>
#include <cassert>
#include <cstdio>

using ams::mitm::applet::EncodeIdleWork;
using ams::mitm::applet::PresentWait;
using ams::mitm::applet::RefreshAfterWait;

/* Fake clock with no scheduler or syscall cost. The publisher can run
 * before the wait, during the wait, or in the middle of a blocking send. */
struct Timeline {
    uint64_t present, now = 0, ready = 0, send = 0;
    unsigned sends = 0;
    PresentWait stats{};

    static bool Collect(void *ctx) {
        auto &t = *static_cast<Timeline *>(ctx);
        if (t.now < t.ready) { return false; }
        ++t.sends;
        t.now += t.send;
        return true;
    }

    void Run(bool pending = false, uint64_t spurious = UINT64_MAX) {
        EncodeIdleWork work{Collect, this};
        stats.Run(pending ? &work : nullptr, [&] { return now >= present; }, [&] { return now; },
            [&](uint64_t ns) {
                assert(ns > 0 && ns <= PresentWait::TimeoutNs);
                now = std::min(present, now + std::min(ns, spurious));
            });
    }
};

static void TestRefresh() {
    struct Frame { uint32_t count; int slot; };
    Frame pick{10, 1};
    uint32_t reads = 0, probes = 0;
    auto read = [&](uint32_t c, Frame *p) {
        ++reads;
        *p = {c, int(c % 3)};
        return c != 14;  // overwritten
    };
    auto ready = [&](Frame p) { ++probes; return p.count == 12 || p.count == 0; };
    assert(!RefreshAfterWait<8>(pick, 11, 11, false, read, ready));
    assert(reads == 0 && probes == 0);
    assert(RefreshAfterWait<8>(pick, 11, 14, false, read, ready));
    assert(reads == 3 && probes == 2 && pick.count == 12 && pick.slot == 0);
    assert(!RefreshAfterWait<8>(pick, 14, 15, false, read, ready));
    assert(pick.count == 12 && reads == 6);  // never re-read pick itself
    pick = {10, 1};
    assert(RefreshAfterWait<8>(pick, 12, 12, true, read, ready));  // blocked send
    assert(pick.count == 12);
    reads = 0;
    assert(!RefreshAfterWait<8>(pick, 13, 90, true, read, ready));
    assert(reads == 6 && pick.count == 12);  // bounded even after a long stall
    pick = {UINT32_MAX, 2};
    assert(RefreshAfterWait<8>(pick, UINT32_MAX, 1, false, read, ready));
    assert(pick.count == 0 && pick.slot == 0);
}

int main() {
    TestRefresh();
    Timeline queued{0};
    queued.Run(true);
    assert(!queued.stats.waits && !queued.stats.polls);  // Capture polls again before selecting
    Timeline game{16'666'667};
    game.Run();
    assert(game.now == game.present && game.stats.waits == 1 && !game.stats.timeouts);
    Timeline pipe{33'333'333, 0, 5'250'000, 150'000};
    pipe.Run(true);
    assert(pipe.sends == 1 && pipe.now == pipe.present && pipe.stats.waits == 7 && pipe.stats.polls == 7);
    Timeline during_send{4'500'000, 0, 4'000'000, 700'000};
    during_send.Run(true);
    assert(during_send.now == 4'700'000 && during_send.sends == 1);
    Timeline still_encoding{2'400'000, 0, 5'000'000};
    still_encoding.Run(true);
    assert(!still_encoding.sends && still_encoding.now == still_encoding.present);
    Timeline stalled{UINT64_MAX};
    stalled.Run(false, 7'100'000);
    assert(stalled.now == PresentWait::TimeoutNs && stalled.stats.waits == 8 && stalled.stats.timeouts == 1);
    Timeline late{UINT64_MAX, 0, 0, 72'000'000};
    late.Run(true);
    assert(late.sends == 1 && late.now == late.send && !late.stats.waits && late.stats.timeouts == 1);
    Timeline no_encode{UINT64_MAX, 0, UINT64_MAX};
    no_encode.Run(true);
    assert(!no_encode.sends && no_encode.now == PresentWait::TimeoutNs && no_encode.stats.waits == 50);
    puts("Present wake, pending encode, blocking send, spurious wake and timeout OK");
}
