#pragma once
#include <cstdint>

namespace ams::mitm::applet {

    // A press alone also precedes Quick Settings. Classify it on release.
    struct HomeGesture {
        static constexpr uint64_t HoldNs = 450'000'000;
        static constexpr uint32_t RecentMs = 1200;
        uint64_t down_ns = 0;
        bool down = false;

        bool Update(bool held, uint64_t now_ns) {
            if (held == down) { return false; }
            down = held;
            if (held) { down_ns = now_ns; return false; }
            return now_ns - down_ns < HoldNs;
        }
    };

    // A game can still queue the same picture at 60 Hz under HOME.
    // Allow the app time to suspend before probing on the tap alone.
    constexpr bool ProbeUnderGame(uint64_t tap_age_ms) {
        return tap_age_ms >= 120 && tap_age_ms <= HomeGesture::RecentMs;
    }

    // Only a validated UI session over a still-presenting game gives the
    // menu priority. Return on another tap or when the menu stops drawing
    // while the game continues to present. An applet takeover always wins.
    constexpr bool UiShouldYield(bool background, bool tapped, uint64_t menu_age_ms,
                                 uint64_t game_age_ms, bool applet) {
        return !background || applet || (game_age_ms < 200 && (tapped || menu_age_ms >= 1200));
    }

    // A static game can have a live panel on top. Only suppress the
    // unconfirmed stall fallback, never a tap or an applet memory request.
    constexpr bool HomeStallFallback(uint64_t age_ms, uint32_t limit_ms, bool panel) {
        return !panel && age_ms >= limit_ms;
    }

    struct PanelHold {
        // Leave time to send the closing composite and resume presenting
        // before a long pause can be mistaken for an unconfirmed HOME.
        uint32_t remaining = 0;
        void Update(bool panel) {
            if (panel) { remaining = 4; }
            else if (remaining) { --remaining; }
        }
        bool Active() const { return remaining != 0; }
    };

    // The viewer discards stale game frames. A new composite (including
    // removal of an overlay) has its own timestamp even on a paused game.
    // Keep the game's actual present time intact for telemetry and HOME.
    struct CompositeClock {
        uint32_t clear_frames = 0;
        uint64_t ForViewer(uint64_t present_ns, uint64_t compose_ns, bool overlay) {
            if (overlay) { clear_frames = 3; }
            else if (clear_frames) { --clear_frames; }
            else { return present_ns; }
            return compose_ns;
        }
    };

    // Fresh evidence per VI session. A dead layer from the last visit
    // must not outrank a different layer which is presenting now.
    template<uint32_t N>
    struct HomeLayers {
        uint8_t moves[N] = {};
        int32_t best = -1;

        void Observe(uint32_t k, bool same_source, bool moved) {
            if (!same_source) { moves[k] = 0; return; }
            if (moved) { ++moves[k]; }
        }

        bool Select(uint32_t count, bool tap) {
            best = -1;
            for (uint32_t k = 0; k < count; ++k) {
                if (moves[k] && (best < 0 || moves[k] > moves[best])) { best = static_cast<int32_t>(k); }
            }
            return best >= 0 && (moves[best] >= 3 || tap);
        }
    };

}
