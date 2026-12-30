#pragma once
/* When a web applet the game keeps open in the background has had its start-up
 * peak. Super Mario 3D All-Stars starts OfflineWeb with every game and again
 * after its "-" menu: the Applet pool goes 287 -> 457 -> 298 MB, then stays.
 * The same process up by 130 MB and down again
 * (more than our own 42 MB coming or going could look like): that was the peak, and the
 * stream need not wait the full 2 s of calm. A process that peaks a second
 * time (its menu opens, 342 -> 493 MB, then it quits: 287) never counts again. */
#include <cstdint>

namespace ams::mitm::applet::poolcalm {

    constexpr uint64_t SpikeMb = 130, RiseMb = 24;

    class WebStart {
        public:
            /* every ~100 ms: the pool without our own memory, the web applet's
             * pid (0: none). true: its start-up peak is over */
            bool Step(uint64_t pid, uint64_t mb) {
                if (pid != m_pid) { *this = WebStart{}; m_pid = pid; m_low = m_high = mb; }
                if (pid == 0) { return false; }
                if (m_over) {
                    if (mb < m_low) { m_low = mb; }
                    if (mb >= m_low + RiseMb) { m_over = false; m_spent = true; }
                    return m_over;
                }
                if (m_spent) { return false; }
                if (m_high < m_low + SpikeMb && mb < m_low) { m_low = m_high = mb; }
                if (mb > m_high) { m_high = mb; }
                if (m_high >= m_low + SpikeMb && mb + SpikeMb <= m_high) { m_over = true; m_low = mb; }
                return m_over;
            }
        private:
            uint64_t m_pid = 0, m_low = 0, m_high = 0;
            bool m_over = false, m_spent = false;
    };

}
