#include "size_vote.hpp"
#include <cassert>

using namespace sft::sizevote;

namespace {
    std::uint32_t g_h = 100;
    Probe Black()                       { return { true, true,  true,  true,  1, 1 }; }
    Probe Corner()                      { return { true, true,  true,  false, 1, ++g_h }; }     /* 720p: black outside */
    Probe Flat(std::uint32_t c)         { return { true, false, true,  false, c, ++g_h }; }     /* blue around a moving corner */
    Probe Full()                        { return { true, false, false, false, ++g_h, ++g_h }; } /* moves everywhere */
    Probe Framed(std::uint32_t o)       { return { true, false, false, false, o, ++g_h }; }     /* still outside, moving inside */

    /* the checks until SizeCheck would restart at 1080p, or 0 */
    template<typename F> int ChecksTo1080(Reader &r, F f, int max) {
        unsigned fast = 0, slow = 0;
        for (int i = 0; i < max; ++i) {
            const Vote v = r.Read(i % 3, f(i), false, true);
            fast = v == Vote_1080 ? fast + 1 : 0;
            slow = v == Vote_Still ? slow + 1 : v == Vote_720 ? 0 : slow;
            if (fast >= 2 || slow >= ArrivedChecks) { return i + 1; }
        }
        return 0;
    }
    void Play720(Reader &r) { for (int i = 0; i < 12; ++i) { assert(r.Read(i % 3, Corner(), false, true) != Vote_1080); } }
}

int main() {
    {   /* #114: blue outside for a critical hit, then black again: never 1080p */
        Reader r(true); Play720(r);
        assert(ChecksTo1080(r, [](int) { return Flat(77); }, 400) == 0);
        assert(ChecksTo1080(r, [](int) { return Corner(); }, 40) == 0);
    }
    {   /* docked in play: the whole picture moves - 5 checks (it was 2) */
        Reader r(true); Play720(r);
        assert(ChecksTo1080(r, [](int) { return Full(); }, 40) == 5);
    }
    {   /* through blue to a real 1080p picture */
        Reader r(true); Play720(r);
        assert(ChecksTo1080(r, [](int) { return Flat(77); }, 9) == 0);
        assert(ChecksTo1080(r, [](int) { return Full(); }, 40) == 5);
    }
    {   /* a still 1080p menu comes up: after 5 s of it */
        Reader r(true); Play720(r);
        const int n = ChecksTo1080(r, [](int) { return Framed(55); }, 60);
        assert(n == 3 + static_cast<int>(ArrivedChecks));
    }
    {   /* a still picture outside for 4 s, then gone: no switch */
        Reader r(true); Play720(r);
        assert(ChecksTo1080(r, [](int) { return Framed(55); }, 16) == 0);
        assert(ChecksTo1080(r, [](int) { return Corner(); }, 40) == 0);
    }
    {   /* Mario Kart 8 back in handheld: the old docked frame around the corner, there from the start */
        Reader r(true);
        assert(ChecksTo1080(r, [](int i) { return Framed(200 + i % 3); }, 400) == 0);
    }
    {   /* started on a black screen: a 1080p picture counts at once, as before */
        Reader r(true);
        for (int i = 0; i < 6; ++i) { assert(r.Read(i % 3, Black(), false, true) == Vote_None); }
        assert(ChecksTo1080(r, [](int) { return Full(); }, 40) == 2);
    }
    {   /* a 1920x1080 crop is believed */
        Reader r(true); Play720(r);
        assert(r.Read(0, Flat(77), true, true) == Vote_1080);
    }
    {   /* a 1080p stream: unchanged - black outside or an old picture says 720p, flat counts as old */
        Reader r(false);
        r.Read(0, Full(), false, true);
        assert(r.Read(0, Full(), false, true) == Vote_1080);
        assert(r.Read(0, Corner(), false, true) == Vote_720);
        r.Read(0, Framed(9), false, true);
        assert(r.Read(0, Framed(9), false, true) == Vote_Stale);
        assert(r.Read(0, Framed(9), false, false) == Vote_None);
        r.Read(0, Flat(8), false, true);
        assert(r.Read(0, Flat(8), false, true) == Vote_Stale);
        Probe bad = Full(); bad.ok = false;
        assert(r.Read(0, bad, false, true) == Vote_None);
    }
    return 0;
}
