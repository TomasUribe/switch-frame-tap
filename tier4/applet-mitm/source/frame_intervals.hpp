#pragma once
#include <cstdint>

namespace ams::mitm::applet {

    /* One fixed histogram per stage, no allocations or per-frame log writes.
     * Upper bounds in ms. The final bucket includes everything over 99 ms,
     * and the long-gap counts and maximum are never capped. */
    struct FrameIntervals {
        static constexpr uint32_t Buckets = 100;
        uint32_t bins[Buckets] = {};
        uint64_t last = 0, max_gap = 0;
        uint32_t count = 0, over50 = 0, over100 = 0;

        void Add(uint64_t now) {
            const uint64_t before = last;
            last = now;
            if (!before || now <= before) { return; }
            const uint64_t gap = now - before;
            const uint64_t bin = (gap - 1) / 1'000'000;
            ++bins[bin < Buckets ? bin : Buckets - 1];
            ++count;
            if (gap > max_gap) { max_gap = gap; }
            if (gap > 50'000'000) { ++over50; }
            if (gap > 100'000'000) { ++over100; }
        }

        uint32_t PercentileMs(uint32_t pct) const {
            if (!count || !pct || pct > 100) { return 0; }
            const uint64_t rank = (static_cast<uint64_t>(count) * pct + 99) / 100;
            uint32_t total = 0;
            for (uint32_t i = 0; i < Buckets; ++i) {
                total += bins[i];
                if (total >= rank) { return i + 1; }
            }
            return Buckets;
        }
    };

}
