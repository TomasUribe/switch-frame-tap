/*
 * The docked GPU clock for a game that ReverseNX-RT puts in docked mode.
 *
 * ReverseNX-RT only tells the game that it is docked; the console keeps its
 * handheld clocks. Asking apm:sys for the docked performance mode, as am does
 * in a real dock, was accepted (rc 0) and changed nothing: the mode stayed
 * handheld, the GPU at 307 MHz. So the rate is set through clkrst, the way
 * clock tools do it: 768 MHz, Nintendo's own docked rate and nothing above it.
 * apm sets its own rate again whenever a game changes its configuration, so
 * it is looked at twice a second. The CPU's docked rate is the handheld one,
 * and the memory's 1600 MHz is config memory_boost.
 *
 * Without a charger 460.8 MHz, the most Nintendo runs from the battery.
 *
 * No stratosphere here: test/dockclk_test.cpp builds it on the PC.
 */
#pragma once
#include <cstdint>

namespace ams::mitm::applet::dockclk {

    constexpr uint32_t DockedHz = 768000000, BatteryHz = 460800000, LoadingHz = 76800000;

    /* the GPU rate of an apm performance configuration, 0 = not known */
    inline uint32_t ConfigGpuHz(uint32_t cfg) {
        switch (cfg) {
            case 0x00010000: case 0x00020004: case 0x00020006: return 384000000;
            case 0x00010001:                                   return 768000000;
            case 0x00010002:                                   return 691200000;
            case 0x00020000: case 0x00020002:                  return 230400000;
            case 0x00020001: case 0x00020003: case 0x00020005: return 307200000;
            case 0x92220007: case 0x92220008:                  return 460800000;
            case 0x92220009: case 0x9222000A: case 0x9222000B: case 0x9222000C: return LoadingHz;
            default:                                           return 0;
        }
    }

    class Holder {
        private:
            /* a stream that restarts, a game that starts the next one: not a reason to drop it */
            static constexpr uint64_t GraceNs = UINT64_C(3000000000);
            uint64_t m_unwanted_ns = 0;
            bool m_held = false;
        public:
            bool Held() const { return m_held; }

            /* the rate to set now, 0 = leave it */
            uint32_t Step(bool want, bool charger, uint32_t gpu_hz, uint32_t config_hz, uint64_t now_ns) {
                if (want) {
                    m_unwanted_ns = 0;
                    /* a game's loading boost: the CPU gets the power, the GPU idles */
                    if (config_hz == LoadingHz || gpu_hz == 0) { return 0; }
                    const uint32_t target = charger ? DockedHz : BatteryHz;
                    const bool unplugged = m_held && gpu_hz == DockedHz && target < DockedHz;
                    if (gpu_hz >= target && !unplugged) { return 0; }   /* a real dock, a clock tool's higher rate, or ours */
                    m_held = true;
                    return target;
                }
                if (!m_held) { return 0; }
                if (m_unwanted_ns == 0) { m_unwanted_ns = now_ns; }
                if (now_ns - m_unwanted_ns < GraceNs) { return 0; }
                m_held = false;
                m_unwanted_ns = 0;
                return config_hz != 0 ? config_hz : 307200000;
            }
    };

}
