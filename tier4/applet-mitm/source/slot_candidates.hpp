#pragma once
#include <cstdint>
namespace sft::slots {
    /* Different swapchain slots occupy disjoint ranges. An interior address
     * changes with its containing buffer and is not an independent candidate. */
    constexpr bool OverlappingBuffers(uint64_t a, uint64_t b, uint64_t bytes) {
        return (a < b ? b - a : a - b) < bytes;
    }
}
