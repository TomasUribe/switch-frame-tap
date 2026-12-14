#include "frame_intervals.hpp"
#include <cassert>
#include <cstdio>

using ams::mitm::applet::FrameIntervals;

int main() {
    static_assert(sizeof(FrameIntervals) < 512);
    FrameIntervals s;
    uint64_t t = 1'234'567'890;
    s.Add(t);
    assert(s.count == 0 && s.PercentileMs(95) == 0);
    for (int i = 0; i < 95; ++i) { s.Add(t += 16'666'667); }
    for (int i = 0; i < 3; ++i) { s.Add(t += 33'333'333); }
    s.Add(t += 50'000'000);
    s.Add(t += 100'000'001);
    assert(s.count == 100 && s.PercentileMs(95) == 17 && s.PercentileMs(99) == 50);
    assert(s.PercentileMs(100) == 100 && s.max_gap == 100'000'001);
    assert(s.over50 == 1 && s.over100 == 1);
    s.Add(t += 100'000'000);
    assert(s.over50 == 2 && s.over100 == 1 && s.PercentileMs(99) == 100);
    s.Add(t);
    s.Add(t - 1);
    assert(s.count == 101 && s.PercentileMs(0) == 0 && s.PercentileMs(101) == 0);
    s = {};
    s.Add(1);
    s.Add(9'000'000'001);
    assert(s.count == 1 && s.PercentileMs(95) == 100 && s.max_gap == 9'000'000'000);
    puts("Frame intervals: rank, boundaries, long pauses and resets OK");
}
