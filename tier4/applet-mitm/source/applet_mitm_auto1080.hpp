/*
 * "1080p by itself": a game is put in ReverseNX-RT's docked mode when it
 * starts, without opening an overlay each time.
 *
 * The choice is sdmc:/config/switch-frame-tap/auto-1080p.txt, written by our
 * overlay and read again for every app that starts (so nothing needs a
 * restart, and the manager app's rewrite of config.ini cannot drop it):
 *
 *   all = 1                   every game (0 or no line: none)
 *   010090c022978000 = 0      this one is left alone  (1: always, "auto": as "all")
 *   clocks = 1                the docked GPU clock too (applet_mitm_dockclk.hpp; 0 or no line: not)
 *
 * The mode is a block in SaltyNX's shared memory. SaltyNX zeroes it when a
 * game starts; its plugin in the game then writes the magic, reads what the
 * user saved in ReverseNX-RT for that game, and only after that sets `def` -
 * and only when nothing was saved. So `def` seen true means "loaded, and the
 * user has no choice of their own", which is the one state we change.
 *
 * No stratosphere here: test/auto1080_test.cpp builds it on the PC.
 */
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "applet_mitm_armfile.hpp"

namespace ams::mitm::applet::auto1080 {

    constexpr uint32_t Magic = 0x5452584E;   /* "NXRT" */
    constexpr size_t SharedSize = 0x1000;

    struct __attribute__((packed)) Block {
        uint32_t magic;
        uint8_t  docked;     /* forced mode, when def is 0 */
        uint8_t  def;        /* 1: the console's own mode */
        uint8_t  active;     /* the game asked for its mode */
        uint8_t  res;
        uint8_t  ddr_used;
    };
    static_assert(sizeof(Block) == 9);

    /* is this game to be put in docked mode? */
    inline bool Wanted(const char *txt, size_t n, uint64_t program_id) {
        char key[17], v[8];
        std::snprintf(key, sizeof(key), "%016llx", static_cast<unsigned long long>(program_id));
        if (armfile::IniValue(txt, n, key, v, sizeof(v))) {
            if (std::strcmp(v, "1") == 0) { return true; }
            if (std::strcmp(v, "0") == 0) { return false; }
        }
        return armfile::IniValue(txt, n, "all", v, sizeof(v)) && std::strcmp(v, "1") == 0;
    }

    inline volatile Block *Find(void *shared) {
        auto *p = static_cast<unsigned char *>(shared);
        for (size_t off = 0; off + sizeof(Block) <= SharedSize; off += 4) {
            if (*reinterpret_cast<volatile uint32_t *>(p + off) == Magic) { return reinterpret_cast<volatile Block *>(p + off); }
        }
        return nullptr;
    }

    /* one game's switch: Step until Done */
    class Switcher {
        private:
            static constexpr uint64_t HoldNs = UINT64_C(3000000000);
            static constexpr uint64_t OwnChoiceNs = UINT64_C(2000000000);
            static constexpr uint64_t StaleNs = UINT64_C(1500000000);
            uint64_t m_first_ns = 0, m_own_ns = 0;
            bool m_written = false, m_done = false, m_fresh = false;
        public:
            bool Done() const { return m_done; }

            /* true when it switched the game just now (the first time);
             * age_ns: since the game started */
            bool Step(volatile Block *b, uint64_t now_ns, uint64_t age_ns) {
                if (m_done) { return false; }
                /* right after the start the block may still be the last game's,
                 * until SaltyNX has cleared it */
                m_fresh = m_fresh || b == nullptr || age_ns >= StaleNs;
                if (b == nullptr || !m_fresh) { return false; }
                /* loaded, and not in the console's mode: the user's own choice.
                 * It stays, also when they change it later in the game */
                if (!m_written && b->def == 0) {
                    if (m_own_ns == 0) { m_own_ns = now_ns; }
                    if (now_ns - m_own_ns >= OwnChoiceNs) { m_done = true; }
                    return false;
                }
                if (m_written && now_ns - m_first_ns >= HoldNs) { m_done = true; return false; }   /* from here on it is the user's */
                /* the game's own query, caught between its look at `def` and
                 * its write of `docked`, can undo ours: written again */
                if (b->def == 0 && !(m_written && b->docked == 0)) { return false; }
                b->docked = 1;
                b->def = 0;
                if (m_written) { return false; }
                m_written = true;
                m_first_ns = now_ns;
                return true;
            }
    };

}
