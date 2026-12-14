/* One capture worker. A present wakes it immediately, even while waiting
 * for an earlier encode. Time spent sending that encode counts towards
 * the deadline. No platform headers here, so the timing is testable. */
#pragma once
#include <cstdint>
#include "applet_mitm_idlework.hpp"

namespace ams::mitm::applet {

    struct PresentWait {
        static constexpr uint64_t TimeoutNs = 50'000'000;
        static constexpr uint64_t PollNs = 1'000'000;

        uint32_t waits = 0;
        uint32_t polls = 0;
        uint32_t timeouts = 0;

        /* wait(ns) must recheck the count under the publisher's lock.
         * A wake is only a hint. The ring, not the signal, owns the frame. */
        template<class Changed, class Clock, class Wait>
        void Run(EncodeIdleWork *work, Changed changed, Clock now, Wait wait) {
            if (changed()) { return; }
            const uint64_t start = now();
            for (;;) {
                if (work && work->fn) {
                    ++polls;
                    work->Poll();
                    if (changed()) { return; }  // a send can block
                }
                const uint64_t elapsed = now() - start;
                if (elapsed >= TimeoutNs) { ++timeouts; return; }
                const uint64_t left = TimeoutNs - elapsed;
                ++waits;
                wait(work && work->fn && left > PollNs ? PollNs : left);
                if (changed()) { return; }
            }
        }
    };

}
