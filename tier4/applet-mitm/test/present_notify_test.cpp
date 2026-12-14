#include "present_notify.hpp"
#include <cassert>
#include <cstdio>

using ams::mitm::applet::PresentNotify;

int main() {
    PresentNotify n{};
    bool tried = false;
    uint32_t waited = 0;
    auto wait = [&](uint32_t us) { waited = us; return true; };
    assert(!n.Try(tried, false, 1'000'000, wait));
    unsigned opens = 0;
    auto open = [&] { ++opens; return true; };
    n.Request(false, open);
    assert(!opens && !n.enabled);
    n.Request(true, open);
    assert(n.enabled && opens == 1);
    n.Request(false, open);
    assert(!n.enabled);
    n.Request(true, open);
    assert(n.enabled && opens == 1);
    assert(!n.Try(tried, true, 30'000'000, wait));
    assert(!n.Try(tried, false, 249'999, wait));
    assert(!tried && !waited && !n.attempts);
    assert(n.Try(tried, false, 500'900, wait) && waited == 500);
    assert(!n.Try(tried, false, 500'000, wait));
    tried = false;
    assert(n.Try(tried, false, 250'000'000, wait) && waited == 60000);
    tried = false;
    assert(n.Try(tried, false, 500'000, [](uint32_t) { return false; }));
    tried = false;
    assert(!n.Try(tried, false, 250'000'000, wait));
    assert(n.attempts == 3 && n.fallback == 1 && !n.enabled);
    n.Request(true, open);
    assert(!n.enabled && opens == 1);
    n = {};
    n.Request(true, [] { return false; });
    n.Request(true, open);
    assert(n.requested && !n.enabled && n.fallback == 1 && opens == 1);

    /* Zero IPC cost, exact timers, previous encode busy for 3 ms.
     * Compare driver read counts, including the post-event confirmation. */
    for (unsigned event = 0; event < 2; ++event) {
        unsigned total = 0;
        n = {};
        n.enabled = event != 0;
        for (unsigned frame = 0; frame < 600; ++frame) {
            unsigned now = 0;
            const unsigned ready = 20000 + frame % 5 * 1000;
            tried = false;
            for (;;) {
                ++total;
                if (now >= ready) { break; }
                if (n.Try(tried, now < 3000, 250'000'000 - now*1000, [&](uint32_t limit) {
                    assert(now >= 3000 && limit >= ready - now);
                    now = ready;
                    return true;
                })) { continue; }
                now += 250;
            }
            assert(now == ready);
        }
        assert(total == (event ? 8400u : 53400u));
        std::printf("model: %u fence reads, %u event requests\n", total, n.attempts);
    }
}
