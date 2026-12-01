/* Research: the display controller's scanout address (applet_mitm_dcprobe.cpp).
 * 1 on the research/dc-scanout branch only - make_release.sh refuses a release
 * with a probe on, and the NPDM's register maps live on that branch too. */
#pragma once
#define SFT_DC_PROBE 1
namespace ams::mitm::applet {
    void DcProbeStep();   /* the heartbeat, every 250 ms; off without probe-dc.txt */
    /* probe 2: true once after a window dump with "pin" in probe-dc.txt (the
     * stream thread then runs DcPinProbe); DC c window i's armed address at
     * k = c * 3 + i (hi << 32 | lo, 0 off) */
    bool DcPinDue();
    u64 DcWindowAddress(u32 k);
}
