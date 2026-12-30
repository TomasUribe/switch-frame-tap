/* the Applet pool in Super Mario 3D All-Stars, as logged */
#include "../source/applet_mitm_poolcalm.hpp"
#include <cassert>
using ams::mitm::applet::poolcalm::WebStart;

int main() {
    WebStart w;
    /* Super Mario 64 starts: pid 10 */
    assert(!w.Step(0, 96) && !w.Step(10, 287) && !w.Step(10, 287) && !w.Step(10, 457));
    assert(w.Step(10, 298) && w.Step(10, 300) && w.Step(10, 301));
    /* its "-" menu, closed: up again, the process quits - 287 is not calm */
    assert(!w.Step(10, 339) && !w.Step(10, 493) && !w.Step(10, 493));
    assert(!w.Step(10, 287) && !w.Step(0, 287));
    /* the next one: 287 for a while, a long peak (Super Mario Sunshine) */
    for (int i = 0; i < 20; ++i) { assert(!w.Step(11, 287)); }
    for (int i = 0; i < 12; ++i) { assert(!w.Step(11, 457)); }
    assert(!w.Step(11, 451) && w.Step(11, 297) && w.Step(11, 300));
    /* seen for the first time while its menu is open: the peak, then it is gone */
    WebStart v;
    assert(!v.Step(12, 342) && !v.Step(12, 493) && !v.Step(0, 287) && !v.Step(13, 287));
    /* the browser grows and stays */
    WebStart b;
    assert(!b.Step(14, 288) && !b.Step(14, 494) && !b.Step(14, 480));
}
