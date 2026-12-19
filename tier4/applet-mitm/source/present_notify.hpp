#pragma once
#include <cstdint>

namespace ams::mitm::applet {
    /* One attempt per syncpoint, only once the previous encode has been
     * collected. Neither a wakeup nor a successful ioctl proves readiness.
     * The caller always reads the same syncpoint again after Try(). */
    struct PresentNotify {
        static constexpr uint64_t LimitNs = 60'000'000;  // allow one 20 fps frame
        bool requested = false, enabled = false;
        uint32_t attempts = 0, fallback = 0, polls = 0;

        template<class Open>
        void Request(bool want, Open open) {
            if (want && !requested) {
                requested = true;
                if (!open()) { ++fallback; }
            }
            enabled = want && !fallback;
        }

        template<class Wait>
        bool Try(bool &tried, bool has_work, uint64_t remaining_ns, Wait wait) {
            if (!enabled || tried || has_work || remaining_ns < 250'000) { return false; }
            tried = true;
            ++attempts;
            const uint64_t cap = remaining_ns < LimitNs ? remaining_ns : LimitNs;
            if (!wait(static_cast<uint32_t>(cap / 1000))) {
                /* Do not pay a failed or unsupported driver call each frame. */
                enabled = false;
                ++fallback;
            }
            return true;
        }
    };
}
