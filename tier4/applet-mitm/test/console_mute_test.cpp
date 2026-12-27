#include "console_mute.hpp"
#include "applet_mitm_armfile.hpp"
#include <cassert>
#include <vector>

using namespace sft::consolemute;

namespace {

    struct Console {
        Reading r[Targets] = { { true, false, 10 }, { true, false, 7 } };
        std::vector<int> calls;   /* +target+1 muted, -(target+1) unmuted */
        bool fail = false;

        void Step(Follower &f, bool want) {
            f.Step(want, r, [this](int i, bool mute) {
                if (fail) { return false; }
                r[i].muted = mute;
                calls.push_back(mute ? i + 1 : -(i + 1));
                return true;
            });
        }
    };

}

int main() {
    {   /* mutes once, unmutes when the stream ends */
        Console c; Follower f;
        c.Step(f, false);
        assert(c.calls.empty());
        c.Step(f, true);
        assert((c.calls == std::vector<int>{ 1, 2 }) && f.Owns());
        for (int k = 0; k < 10; ++k) { c.Step(f, true); }
        assert(c.calls.size() == 2);
        c.Step(f, false);
        assert((c.calls == std::vector<int>{ 1, 2, -1, -2 }) && !f.Owns());
        assert(!c.r[0].muted && !c.r[1].muted);
    }
    {   /* a target muted before the stream is not ours: left muted */
        Console c; Follower f;
        c.r[1].muted = true;
        c.Step(f, true);
        c.Step(f, false);
        assert((c.calls == std::vector<int>{ 1, -1 }) && c.r[1].muted);
    }
    {   /* the console unmutes itself on a volume press: the other target too, and no re-mute */
        Console c; Follower f;
        c.Step(f, true);
        c.r[0].muted = false;
        c.Step(f, true);
        assert((c.calls == std::vector<int>{ 1, 2, -2 }) && f.UserOverride() && !f.Owns());
        for (int k = 0; k < 10; ++k) { c.Step(f, true); }
        assert(c.calls.size() == 3);
        c.Step(f, false);
        assert(c.calls.size() == 3);
        /* the next stream mutes again */
        c.Step(f, true);
        assert((c.calls == std::vector<int>{ 1, 2, -2, 1, 2 }) && !f.UserOverride());
    }
    {   /* a volume press that leaves the mute on: we unmute */
        Console c; Follower f;
        c.Step(f, true);
        c.r[0].volume = 11;
        c.Step(f, true);
        assert((c.calls == std::vector<int>{ 1, 2, -1, -2 }) && f.UserOverride());
        assert(!c.r[0].muted && !c.r[1].muted);
        c.Step(f, true);
        assert(c.calls.size() == 4);
    }
    {   /* a failed read is not taken for the user's doing */
        Console c; Follower f;
        c.Step(f, true);
        c.r[0] = { false, false, 0 };
        c.Step(f, true);
        assert(!f.UserOverride() && f.Owns() && c.calls.size() == 2);
    }
    {   /* a mute that did not take is not ours to undo */
        Console c; Follower f;
        c.fail = true;
        c.Step(f, true);
        assert(!f.Owns());
        c.fail = false;
        c.Step(f, false);
        assert(c.calls.empty());
    }
    {   /* config.ini key -> arm token */
        using namespace ams::mitm::applet::armfile;
        char arm[512];
        const char on[] = "mute_console = 1\n";
        size_t n = BuildReleaseArm(on, sizeof(on) - 1, arm, sizeof(arm));
        assert(n && Contains(arm, n, "muteconsole"));
        const char off[] = "mute_console = 0\n";
        n = BuildReleaseArm(off, sizeof(off) - 1, arm, sizeof(arm));
        assert(n && !Contains(arm, n, "muteconsole"));
        const char both[] = "screen_off = 1\nmute_console = 1\n";
        n = BuildReleaseArm(both, sizeof(both) - 1, arm, sizeof(arm));
        assert(n && Contains(arm, n, "screenoff") && Contains(arm, n, "muteconsole"));
    }
    return 0;
}
