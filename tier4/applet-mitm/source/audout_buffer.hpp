#pragma once
#include <cstdint>

namespace sft::audout {
// AudioOutBuffer next/data_offset are unused by audout. Retail games can
// leave them uninitialized; neither participates in the sample address.
struct Buffer {
    std::uint64_t next, buffer, buffer_size, data_size, data_offset;
};
static_assert(sizeof(Buffer)==0x28);
inline bool ValidSamples(const Buffer &b) {
    return b.buffer!=0 && b.data_size!=0 && b.data_size<=0x40000 &&
           b.data_size<=b.buffer_size && b.data_size<=UINT64_MAX-b.buffer;
}
}
