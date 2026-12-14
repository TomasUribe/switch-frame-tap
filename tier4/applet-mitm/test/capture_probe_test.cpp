#include "capture_probe.hpp"
#include <cassert>
#include <initializer_list>

using ams::mitm::applet::CaptureProbe;
static constexpr uint64_t ms = 1'000'000;
static constexpr uint64_t pid = 9, idle = 20'000 * ms;
static constexpr uint64_t attach = idle + 15'000 * ms, live = attach + 400 * ms;

static void presents(CaptureProbe &p, uint64_t start, int period, int skip = -1) {
    for (int i = 0; i < 12000; i += period) {
        if (skip < 0 || i < skip || i >= skip + 300) { p.Present(start + i * ms, pid); }
    }
}

int main() {
    CaptureProbe p{};
    auto baseline = [&] {
        p.Detached(idle, pid);
        presents(p, idle, 40);
    };
    auto paired = [&] {
        baseline();
        p.Attaching(attach, pid);
        p.Streaming(live, pid);
    };
    assert(!p.Sampling());
    p.Streaming(live, pid);
    assert(!p.Sampling());
    paired();
    presents(p, live, 50);
    assert(!p.Snapshot(live + 11999 * ms).live.frames);
    const auto r = p.Snapshot(live + 12000 * ms);
    assert(r.idle.frames == 250 && r.idle.p99_ms == 40 && r.idle.max_us == 40000);
    assert(r.live.frames == 200 && r.live.p99_ms == 50 && r.live.max_us == 50000);
    assert(!p.Sampling() && p.Snapshot(live + 50000 * ms).live.frames == 200);
    paired();
    presents(p, live, 40);
    p.Present(live + 12000 * ms, pid);
    assert(!p.Sampling() && p.Snapshot(live + 12000 * ms).live.frames == 250);
    for (unsigned bad : {0u, 10u}) {
        baseline();
        p.Attaching(attach, bad);
        p.Streaming(live, pid);
        assert(!p.Sampling());
        paired();
        p.Present(live, bad);
        assert(!p.Sampling());
        baseline();
        p.Attaching(attach, pid);
        p.Streaming(live, bad);
        assert(!p.Sampling());
    }
    for (int skip : {2000, 6500, 11700}) {
        p.Detached(idle, pid);
        presents(p, idle, 40, skip);
        p.Attaching(attach, pid);
        p.Streaming(live, pid);
        assert(!p.Sampling());
        paired();
        presents(p, live, 50, skip);
        assert(!p.Snapshot(live + 13000 * ms).live.frames);
    }
    for (unsigned elapsed : {11999u, 70000u}) {
        baseline();
        p.Attaching(idle + elapsed * ms, pid);
        p.Streaming(idle + (elapsed + 400) * ms, pid);
        assert(!p.Sampling());
    }
    baseline();
    p.Present(idle + 6000 * ms, pid);
    assert(!p.Sampling());
    p.Detached(idle, 0);
    assert(!p.Sampling());
}
