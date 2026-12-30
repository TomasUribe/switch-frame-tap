/*
 * The system applet in front: the controller screen, the keyboard, the user
 * picker, the Album... Each is a process of its own, started when it opens and
 * gone when it closes, and the final output recorder hears one process at a
 * time - with only qlaunch recorded, all of them were silent in the stream.
 *
 * They can open each other (an error over the controller screen); the newest
 * one, the highest process id, is in front.
 *
 * No stratosphere here: test/front_test.cpp builds it on the PC.
 */
#pragma once
#include <cstddef>
#include <cstdint>

namespace ams::mitm::applet::front {

    /* not qlaunch (1000), which is what is behind them, nor the overlay
     * display (100C), which always runs */
    constexpr bool IsLibraryApplet(uint64_t program_id) {
        return program_id >= UINT64_C(0x0100000000001001) && program_id <= UINT64_C(0x0100000000001013) &&
               program_id != UINT64_C(0x010000000000100C);
    }

    class Tracker {
        private:
            static constexpr size_t Max = 8;
            uint64_t m_applet[Max] = {};   /* oldest first */
            size_t m_n = 0;
            uint64_t m_seen = 0;           /* process ids only go up: each is asked for its program once */
        public:
            /* pids: every process now, in any order; program_of(pid) -> program id, 0 = unknown.
             * Returns the front applet's process id, 0 = none. */
            template<typename F>
            uint64_t Look(const uint64_t *pids, size_t n, F program_of) {
                size_t kept = 0;
                for (size_t i = 0; i < m_n; ++i) {
                    bool alive = false;
                    for (size_t j = 0; j < n && !alive; ++j) { alive = pids[j] == m_applet[i]; }
                    if (alive) { m_applet[kept++] = m_applet[i]; }
                }
                m_n = kept;
                uint64_t top = m_seen;
                for (size_t j = 0; j < n; ++j) {
                    if (pids[j] <= m_seen) { continue; }
                    if (pids[j] > top) { top = pids[j]; }
                    if (m_n < Max && IsLibraryApplet(program_of(pids[j]))) { m_applet[m_n++] = pids[j]; }
                }
                m_seen = top;
                uint64_t front = 0;
                for (size_t i = 0; i < m_n; ++i) { if (m_applet[i] > front) { front = m_applet[i]; } }
                return front;
            }
    };

}
