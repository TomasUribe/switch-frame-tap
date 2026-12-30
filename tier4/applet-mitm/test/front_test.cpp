/* The system applet in front, from the process list. */
#include "../source/applet_mitm_front.hpp"
#include <cassert>
#include <cstdio>
using namespace ams::mitm::applet::front;

static int g_asked = 0;
static uint64_t Program(uint64_t pid) {
    ++g_asked;
    switch (pid) {
        case 137: return 0x0100000000001000;   /* qlaunch */
        case 95:  return 0x010000000000002D;   /* vi */
        case 133: return 0x010000000000100C;   /* overlayDisp */
        case 160: return 0x0100000000001003;   /* controller */
        case 161: return 0x0100000000001005;   /* error, over it */
        case 170: return 0x010090c022978003;   /* a game */
        default:  return 0;
    }
}

int main() {
    Tracker t;
    const uint64_t idle[] = { 95, 133, 137 };
    assert(t.Look(idle, 3, Program) == 0 && g_asked == 3);
    assert(t.Look(idle, 3, Program) == 0 && g_asked == 3);   /* asked once each */
    const uint64_t ctl[] = { 95, 133, 137, 160 };
    assert(t.Look(ctl, 4, Program) == 160);
    const uint64_t err[] = { 161, 95, 133, 137, 160 };
    assert(t.Look(err, 5, Program) == 161);
    assert(t.Look(ctl, 4, Program) == 160);
    const uint64_t game[] = { 95, 133, 137, 170 };
    assert(t.Look(game, 4, Program) == 0);
    assert(g_asked == 6);
    std::puts("front: ok");
}
