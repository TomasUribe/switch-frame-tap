#include "slot_candidates.hpp"
#include <cassert>
#include <cstdint>
#include <limits>
int main() {
    using sft::slots::OverlappingBuffers;
    constexpr uint64_t size = 0x3c0000;
    assert(OverlappingBuffers(0x10000000, 0x10000000, size));
    assert(OverlappingBuffers(0x10000000, 0x10001000, size));
    assert(OverlappingBuffers(0x10001000, 0x10000000, size));
    assert(!OverlappingBuffers(0x10000000, 0x10000000 + size, size));
    assert(!OverlappingBuffers(0x10000000 + size, 0x10000000, size));
    assert(!OverlappingBuffers(0, std::numeric_limits<uint64_t>::max(), size));
    assert(OverlappingBuffers(std::numeric_limits<uint64_t>::max() - 1,
                              std::numeric_limits<uint64_t>::max(), size));
}
