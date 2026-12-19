#include "frame_pin.hpp"
#include <cassert>
#include <cstdio>

using ams::mitm::applet::FramePin;

int main() {
    unsigned drops = 0, unmaps = 0;
    auto release = [&](uint32_t h, bool mapped) {
        assert(h != 0);
        ++drops;
        if (mapped) { ++unmaps; }
    };
    FramePin p;
    assert(!p.ShouldTry(-1) && !p.ShouldTry(8));
    assert(p.ShouldTry(0));
    assert(!p.Adopt(0, 1, true, 0, 0, 0x640000, release));
    assert(!p.handle && !p.address && drops == 1 && unmaps == 1);
    assert(!p.ShouldTry(0) && p.ShouldTry(1));
    assert(p.Adopt(1, 2, true, 0, 0x640000, 0x640000, release));
    assert(p.address == 0x640000 && p.handle == 2 && !p.ShouldTry(2));
    p.Reset(release);
    p.Reset(release);  // a cancelled capture cannot drop the same handle twice
    assert(drops == 2 && unmaps == 2 && !p.address && !p.handle);

    // A transient import error owns no handle, a failed map owns only the reference.
    assert(!p.Adopt(1, 0, false, 0, 0x640000, 0x640000, release));
    assert(drops == 2 && unmaps == 2);
    assert(!p.Adopt(2, 3, false, 0, 0xc80000, 0x640000, release));
    assert(drops == 3 && unmaps == 2);
    for (unsigned i = 0; i < FramePin::RetryAfter; ++i) {
        assert(!p.ShouldTry(1) && !p.ShouldTry(2) && p.ShouldTry(3));
    }
    assert(!p.ShouldTry(0) && p.ShouldTry(1) && p.ShouldTry(2));
    assert(p.Adopt(1, 4, true, 0x1000, 0, 0x640000, release));
    p.Reset(release);

    // Check the entire address range, including the 4 GiB exclusive boundary.
    assert(p.Adopt(3, 5, true, 0xfffff000, 0, 4096, release));
    p.Reset(release);
    assert(!p.Adopt(4, 6, true, 0xfffff000, 0, 4097, release));
    assert(!p.Adopt(5, 7, true, 0xfffff000, 4096, 4096, release));
    assert(!p.Adopt(6, 8, true, 0x1000, 1, 4096, release));
    assert(!p.Adopt(7, 9, true, 0x1000, 0, 0, release));
    assert(!p.Adopt(8, 10, true, 0x1000, 0, 4096, release));
    assert(drops == 10 && unmaps == 9);

    // Independent slots sharing a zero-based mapping (#57). A new session resets the mask.
    FramePin session;
    unsigned direct = 0, copies = 0;
    for (unsigned i = 0; i < 600; ++i) {
        const unsigned slot = i % 3;
        if (session.ShouldTry(slot) && session.Adopt(slot, 11, true, 0, slot * 0x640000, 0x640000, release)) {
            ++direct;
            session.Reset(release);
        } else {
            ++copies;
        }
    }
    assert(direct == 400 && copies == 200 && drops == 411 && unmaps == 410);
    puts("In-place pin lifetime, slot isolation, zero base, overflow and retries OK");
}
