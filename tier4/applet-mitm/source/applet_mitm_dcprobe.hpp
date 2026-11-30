/* Research: the display controller's scanout address (applet_mitm_dcprobe.cpp).
 * 1 on the research/dc-scanout branch only - make_release.sh refuses a release
 * with a probe on, and the NPDM's register maps live on that branch too. */
#pragma once
#define SFT_DC_PROBE 1
namespace ams::mitm::applet {
    void DcProbeStep();   /* the heartbeat, every 250 ms; off without probe-dc.txt */
}
