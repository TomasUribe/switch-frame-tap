#pragma once
#include <cstddef>
#include <cstdint>

namespace sft::volume {
inline unsigned Normalize(unsigned value) { return value > 100 ? 100 : value / 5 * 5; }
inline unsigned Parse(const char *text) {
    if (!text || !*text) return 100;
    unsigned value = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9') return 100;
        value = value * 10 + static_cast<unsigned>(*text - '0');
        if (value > 100) return 100;
    }
    return Normalize(value);
}
inline void Apply(std::uint8_t *pcm, std::size_t bytes, unsigned percent) {
    percent = Normalize(percent);
    if (percent == 100) return;
    for (std::size_t i = 0; i + 1 < bytes; i += 2) {
        const unsigned raw = unsigned(pcm[i]) | (unsigned(pcm[i+1]) << 8);
        const std::int32_t sample = raw >= 32768 ? std::int32_t(raw) - 65536 : std::int32_t(raw);
        const std::uint16_t scaled = static_cast<std::uint16_t>(sample * std::int32_t(percent) / 100);
        pcm[i] = static_cast<std::uint8_t>(scaled);
        pcm[i+1] = static_cast<std::uint8_t>(scaled >> 8);
    }
}
}
