#pragma once
#include "frame_intervals.hpp"

namespace ams::mitm::applet {
    /* Observe queueBuffer with the capture worker detached, then again on
     * the next stream of the same game. Only the existing present writer
     * touches the hot path. All state is protected by its mutex. */
    struct CaptureProbe {
        static constexpr uint64_t Second = 1'000'000'000;
        static constexpr uint64_t Warmup = 2 * Second;
        static constexpr uint64_t Window = 10 * Second;
        static constexpr uint64_t GapLimit = Second / 4;
        struct Sample { uint32_t frames, p99_ms, max_us; };
        struct Pair { Sample idle, live; };
        enum class Phase { Off, Idle, Ready, Live, Complete };

        Phase phase = Phase::Off;
        uint64_t pid = 0, begin = 0, first = 0;
        FrameIntervals gaps{};
        Pair result{};

        void Start(Phase next, uint64_t now) {
            phase = next;
            begin = now + Warmup;
            first = 0;
            gaps = {};
        }
        void Detached(uint64_t now, uint64_t game) {
            pid = game;
            result = {};
            Start(game ? Phase::Idle : Phase::Off, now);
        }
        bool Sampling() const { return phase == Phase::Idle || phase == Phase::Live; }
        void Present(uint64_t now, uint64_t game) {
            if (!Sampling()) { return; }
            if (game != pid || now < begin - Warmup || (gaps.last && now <= gaps.last)) {
                phase = Phase::Off;
                return;
            }
            if (now < begin) { return; }
            if (now - begin >= Window) {
                if (phase == Phase::Live) { Finish(now); }
                else if (now - begin > 60 * Second) { phase = Phase::Off; }
                return;
            }
            if (!first) { first = now; }
            gaps.Add(now);
        }
        Sample Read(uint64_t now) const {
            if (now < begin + Window || !gaps.count || first - begin > GapLimit ||
                begin + Window - gaps.last > GapLimit || gaps.max_gap > GapLimit) { return {}; }
            return {gaps.count + 1, gaps.PercentileMs(99), static_cast<uint32_t>(gaps.max_gap / 1000)};
        }
        /* Close the baseline before even attempting to attach. Setup can
         * briefly pause the game and must not count toward either window. */
        void Attaching(uint64_t now, uint64_t game) {
            if (phase == Phase::Idle && game == pid && now <= begin + 60 * Second) {
                result.idle = Read(now);
                if (result.idle.frames) { phase = Phase::Ready; return; }
            }
            phase = Phase::Off;
        }
        void Streaming(uint64_t now, uint64_t game) {
            if (phase == Phase::Ready && game == pid && now >= begin + Window && now <= begin + 60 * Second) {
                Start(Phase::Live, now);
            } else { phase = Phase::Off; }
        }
        void Finish(uint64_t now) {
            if (phase != Phase::Live || now < begin + Window) { return; }
            result.live = Read(now);
            phase = result.live.frames ? Phase::Complete : Phase::Off;
        }
        Pair Snapshot(uint64_t now) {
            Finish(now);
            return phase == Phase::Complete ? result : Pair{};
        }
    };
}
