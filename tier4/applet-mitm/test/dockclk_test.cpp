/* the docked GPU clock: when it is set and given back */
#include "../source/applet_mitm_dockclk.hpp"
#include <cassert>
#include <cstdio>
using namespace ams::mitm::applet::dockclk;

int main() {
    const uint64_t s = 1000000000;
    const uint32_t hand = ConfigGpuHz(0x00020003);
    assert(hand == 307200000 && ConfigGpuHz(0x00010001) == DockedHz && ConfigGpuHz(1) == 0);
    {   /* handheld, the game goes docked, a short gap, then it closes */
        Holder h;
        assert(h.Step(false, true, hand, hand, 1 * s) == 0);
        assert(h.Step(true, true, hand, hand, 2 * s) == DockedHz && h.Held());
        assert(h.Step(true, true, DockedHz, hand, 3 * s) == 0);
        assert(h.Step(true, true, hand, hand, 4 * s) == DockedHz);   /* apm set its own again */
        assert(h.Step(false, true, DockedHz, hand, 5 * s) == 0);
        assert(h.Step(true, true, DockedHz, hand, 6 * s) == 0 && h.Held());
        assert(h.Step(false, true, DockedHz, hand, 10 * s) == 0);
        assert(h.Step(false, true, DockedHz, hand, 14 * s) == hand && !h.Held());
        assert(h.Step(false, true, hand, hand, 20 * s) == 0);
    }
    {   /* the loading boost is left alone */
        Holder h;
        assert(h.Step(true, true, LoadingHz, ConfigGpuHz(0x92220009), 1 * s) == 0);
        assert(h.Step(true, true, hand, hand, 2 * s) == DockedHz);
    }
    {   /* on battery, and the charger pulled out */
        Holder h;
        assert(h.Step(true, false, hand, hand, 1 * s) == BatteryHz);
        assert(h.Step(true, false, BatteryHz, hand, 2 * s) == 0);
        assert(h.Step(true, true, BatteryHz, hand, 3 * s) == DockedHz);
        assert(h.Step(true, false, DockedHz, hand, 4 * s) == BatteryHz);
    }
    {   /* a real dock, or a clock tool that runs it faster: never touched */
        Holder h;
        assert(h.Step(true, true, DockedHz, DockedHz, 1 * s) == 0 && !h.Held());
        assert(h.Step(true, true, 921600000, hand, 2 * s) == 0 && !h.Held());
        assert(h.Step(false, true, DockedHz, DockedHz, 9 * s) == 0);
    }
    std::puts("dockclk: ok");
}
