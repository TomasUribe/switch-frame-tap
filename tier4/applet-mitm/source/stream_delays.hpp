#pragma once
#include <cstdint>

namespace ams::mitm::applet {

    /* The capture thread owns all of this. Keep fixed-size summaries only.
     * Times are in ns until a late interval is retained. */
    struct StreamDelays {
        struct Marks {
            uint64_t present, captured, converted, submit_start, collect_start;
            uint64_t encoded, staged, drained, audio, report, header, post;
        };
        struct Cpu {
            uint32_t wall_us, idle_us, ran_us;
            int32_t core;
        };
        struct Spike {
            uint32_t frame, gap, selected, age;
            uint32_t capture, vic, prepare, overlap, nvwait, copy, drain, audio, report, header, post;
            /* Subsets of capture. Fence time may include work on the
             * previous frame, or waiting for a subsequently replaced slot. */
            uint32_t fence, wake;
            Cpu cpu;
        };
        uint64_t previous_post = 0, previous_present = 0;
        uint32_t late = 0, interrupted = 0, selected_late = 0, wake_late = 0;
        uint32_t capture_late = 0, vic_late = 0, encode_late = 0, transfer_late = 0;
        Spike worst{}, latest{};

        static constexpr uint32_t Us(uint64_t ns) {
            return ns / 1000 > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(ns / 1000);
        }
        static constexpr uint64_t Since(uint64_t end, uint64_t begin) {
            return begin && end > begin ? end - begin : 0;
        }
        void Add(uint32_t frame, const Marks &m, uint64_t fence_ns, uint64_t wake_ns, Cpu cpu) {
            const uint64_t gap = Since(m.post, previous_post);
            const uint64_t selected = Since(m.present, previous_present);
            previous_post = m.post;
            previous_present = m.present;
            if (gap <= 50'000'000) { return; }
            /* A reconnect should not obscure recurring smaller delays. It
             * still counts in the complete post histogram. */
            if (gap > 500'000'000) { ++interrupted; return; }
            ++late;
            const uint64_t capture = Since(m.captured, m.present);
            if (selected > 50'000'000) { ++selected_late; }
            if (wake_ns > 5'000'000) { ++wake_late; }
            if (capture > 50'000'000) { ++capture_late; }
            if (Since(m.converted, m.captured) > 25'000'000) { ++vic_late; }
            if (Since(m.encoded, m.submit_start) > 25'000'000) { ++encode_late; }
            if (Since(m.post, m.staged) > 25'000'000) { ++transfer_late; }
            latest = {
                frame, Us(gap), Us(selected), Us(Since(m.report, m.present)),
                Us(capture), Us(Since(m.converted, m.captured)), Us(Since(m.submit_start, m.converted)),
                Us(Since(m.collect_start, m.submit_start)), Us(Since(m.encoded, m.collect_start)),
                Us(Since(m.staged, m.encoded)), Us(Since(m.drained, m.staged)),
                Us(Since(m.audio, m.drained)), Us(Since(m.report, m.audio)),
                Us(Since(m.header, m.report)), Us(Since(m.post, m.header)),
                Us(fence_ns), Us(wake_ns), cpu
            };
            if (latest.gap > worst.gap) { worst = latest; }
        }
    };

}
