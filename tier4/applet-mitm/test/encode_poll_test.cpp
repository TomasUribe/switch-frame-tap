#include "encode_poll.hpp"
#include <cassert>
#include <cstdio>

using ams::mitm::applet::EncodePoll;

struct Job {
    bool tag = false, signal = false, full = false;
    bool fenced = false;
    uint32_t tags = 0, fences = 0, reads = 0;
    EncodePoll polls{};

    bool Check(bool final_check = false) {
        const bool done = polls.Sample(fenced, final_check,
            [&] { ++tags; return tag; },
            [&] { ++fences; return signal; },
            [&] { ++reads; return full; });
        assert(fences == polls.fence_reads);
        return done;
    }
};

int main() {
    Job delayed;
    for (unsigned i = 0; i < 64; ++i) { assert(!delayed.Check()); }
    assert(!delayed.fences && !delayed.reads && delayed.polls.tag_misses == 64);
    delayed.tag = delayed.signal = delayed.full = true;
    assert(delayed.Check() && delayed.fences == 1 && delayed.reads == 1);

    Job tag_first;
    tag_first.tag = tag_first.full = true;
    assert(!tag_first.Check() && !tag_first.reads);  // failed/late fence, even with a matching tag
    tag_first.signal = true;
    tag_first.full = false;
    assert(!tag_first.Check() && tag_first.reads == 1);  // stale full status
    tag_first.full = true;
    assert(tag_first.Check() && tag_first.fences == 2 && tag_first.reads == 2);

    Job fence_first;
    fence_first.signal = true;
    assert(!fence_first.Check() && !fence_first.reads);
    fence_first.tag = fence_first.full = true;
    assert(fence_first.Check() && fence_first.fences == 1 && fence_first.reads == 1);

    // The last chance after a deschedule always samples both, even when
    // the last look at the picture index was too early.
    for (int mask = 0; mask < 4; ++mask) {
        Job j;
        j.signal = (mask & 1) != 0;
        j.full = (mask & 2) != 0;
        assert(j.Check(true) == (mask == 3));
        assert(!j.tags && j.fences == 1 && j.reads == 1 && j.fenced == j.signal);
    }
    puts("NVENC tag/fence ordering, stale status, failed fence and deadline OK");
}
