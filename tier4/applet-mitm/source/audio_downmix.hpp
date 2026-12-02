#pragma once
#include <cstdint>
namespace sft::pcm {
// The captured six-channel output carries narration in sample index 2.
// Fold that channel equally into L/R at -3 dB. Preserve the old first-pair
// policy for other layouts until their channel semantics are verified.
inline std::int16_t ReadS16(const std::uint8_t *p) {
    const std::uint32_t u=std::uint32_t(p[0]) | std::uint32_t(p[1])<<8;
    return static_cast<std::int16_t>(u<32768 ? static_cast<std::int32_t>(u) : static_cast<std::int32_t>(u)-65536);
}
inline void StereoFrame(const std::uint8_t *p, unsigned channels, std::uint8_t *out) {
    const std::int32_t center=channels==6 ? static_cast<std::int32_t>(ReadS16(p+4))*23170/32768 : 0;
    for(unsigned side=0;side<2;++side) {
        std::int32_t sample=ReadS16(p+(channels==1?0:side*2))+center;
        if(sample>32767)sample=32767;
        if(sample< -32768)sample= -32768;
        const auto u=static_cast<std::uint16_t>(sample);
        out[side*2]=static_cast<std::uint8_t>(u);
        out[side*2+1]=static_cast<std::uint8_t>(u>>8);
    }
}
}
