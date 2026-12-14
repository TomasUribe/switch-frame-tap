#pragma once
#include <cstdint>

namespace ams::mitm::applet {

    /* A session has at most eight swapchain slots. Borrow a mapping for
     * one VIC job only. A failure in one slot must not penalize the others. */
    struct FramePin {
        static constexpr uint32_t Slots = 8;
        static constexpr uint8_t RetryAfter = 30;  // uses of this slot
        uint8_t cooldown[Slots] = {};
        uint32_t copy_mask = 0;
        uint32_t handle = 0;
        uint32_t address = 0;

        bool ShouldTry(int32_t slot) {
            if (slot < 0 || static_cast<uint32_t>(slot) >= Slots || handle != 0) { return false; }
            if (copy_mask & (1u << slot)) { return false; }
            if (!cooldown[slot]) { return true; }
            --cooldown[slot];
            return false;
        }

        template<class Release>
        void Reset(Release release) {
            if (handle != 0) { release(handle, true); }
            handle = address = 0;
        }

        /* Takes ownership of the imported handle, even when mapping fails.
         * A base of zero is legal, a final VIC address of zero is not (#57).
         * The command encodes addresses in units of 256 bytes. */
        template<class Release>
        bool Adopt(uint32_t slot, uint32_t h, bool mapped, uint32_t base,
                   uint32_t offset, uint32_t size, Release release) {
            const uint64_t at = static_cast<uint64_t>(base) + offset;
            if (slot < Slots && !handle && h && mapped && at && (at & 255) == 0 &&
                size && at + size <= (UINT64_C(1) << 32)) {
                handle = h;
                address = static_cast<uint32_t>(at);
                return true;
            }
            if (h) { release(h, mapped); }
            if (slot < Slots) {
                if (mapped) { copy_mask |= 1u << slot; }  // incompatible address for this geometry
                else { cooldown[slot] = RetryAfter; }    // transient driver error
            }
            return false;
        }
    };

}
