#pragma once
#include <cstddef>
namespace sft::audout {
inline std::size_t ReadBytes(std::size_t remaining, std::size_t scratch, unsigned channels) {
    if(channels==0 || channels>8)return 0;
    const std::size_t frame=channels*2;
    const std::size_t n=remaining<scratch?remaining:scratch;
    return n/frame*frame;
}
}
