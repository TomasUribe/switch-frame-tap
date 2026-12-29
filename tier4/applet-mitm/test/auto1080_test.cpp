/* "1080p by itself": which games, and when the switch is made. */
#include "../source/applet_mitm_auto1080.hpp"
#include <cassert>
using namespace ams::mitm::applet::auto1080;

static bool W(const char *t, uint64_t id) { return Wanted(t, std::strlen(t), id); }

int main() {
    const uint64_t kh = 0x010090c022978000, totk = 0x0100f2c0115b6000;
    assert(!W("", kh));
    assert(!W("all = 0\n", kh));
    assert(W("all = 1\n", kh));
    assert(!W("all = 1\n0100f2c0115b6000 = 0\n", totk));
    assert(W("all = 1\n0100f2c0115b6000 = 0\n", kh));
    assert(W("all = 0\n010090c022978000 = 1\n", kh));
    assert(W("all = 1\n010090c022978000 = auto\n", kh));
    assert(!W("010090c022978000 = auto\n", kh));

    alignas(8) unsigned char mem[SharedSize] = {};
    assert(Find(mem) == nullptr);
    auto *b = reinterpret_cast<Block *>(mem + 0x40);
    b->magic = Magic;
    assert(Find(mem) == b);

    const uint64_t ms = 1000000;
    {   /* the plugin still loads: nothing; then the console's mode: switched once */
        Switcher s;
        assert(!s.Step(nullptr, 1, 0));
        assert(!s.Step(b, 5 * ms, 5 * ms) && b->docked == 0 && b->def == 0);
        b->def = 1;
        assert(s.Step(b, 10 * ms, 10 * ms) && b->docked == 1 && b->def == 0);
        /* the game's query undid it: again, not reported twice */
        b->docked = 0;
        assert(!s.Step(b, 15 * ms, 15 * ms) && b->docked == 1);
        assert(!s.Step(b, 3100 * ms, 3100 * ms) && s.Done());
        /* the user picks Game default later: left alone */
        b->def = 1; b->docked = 0;
        assert(!s.Step(b, 3200 * ms, 3200 * ms) && b->def == 1);
    }
    for (int saved = 0; saved < 2; ++saved) {   /* a mode saved in ReverseNX-RT stays, also when changed later (KH2: 37 s in) */
        Switcher s;
        b->def = 0; b->docked = static_cast<uint8_t>(saved);
        assert(!s.Step(nullptr, 1, 0));
        for (int t = 1; t < 5000; t += 100) { assert(!s.Step(b, t * ms, t * ms)); }
        assert(b->docked == saved && b->def == 0 && s.Done());
        b->def = 1;
        assert(!s.Step(b, 37000 * ms, 37000 * ms) && b->def == 1);
    }
    {   /* the last game's block is still there when the next one starts */
        Switcher s;
        b->def = 1; b->docked = 0;
        assert(!s.Step(b, 5 * ms, 5 * ms) && b->def == 1);
        assert(!s.Step(nullptr, 60 * ms, 60 * ms));
        assert(s.Step(b, 9000 * ms, 9000 * ms) && b->docked == 1);
    }
    {   /* the viewer opened (or SaltyNX answered) in the middle of a game */
        Switcher s;
        b->def = 1; b->docked = 0;
        assert(s.Step(b, 60000 * ms, 60000 * ms) && b->docked == 1);
    }
    std::puts("auto1080: ok");
}
