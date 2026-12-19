#pragma once
#include <cstdint>

namespace ams::mitm::applet {

    /* The job writes its picture index to memory and signals a fence.
     * The index alone is only a hint. Never consume an unfenced result. */
    struct EncodePoll {
        uint32_t tag_misses = 0;
        uint32_t fence_reads = 0;

        template<class HasTag, class Reached, class ReadStatus>
        bool Sample(bool &fenced, bool final_check, HasTag has_tag, Reached reached, ReadStatus read_status) {
            if (!fenced) {
                if (!final_check && !has_tag()) { ++tag_misses; return false; }
                ++fence_reads;
                fenced = reached();
            }
            /* Re-read the full status after the fence. On timeout read both
             * unconditionally, so the stall diagnostics say which was late. */
            if (!fenced && !final_check) { return false; }
            const bool ours = read_status();
            return fenced && ours;
        }
    };

}
