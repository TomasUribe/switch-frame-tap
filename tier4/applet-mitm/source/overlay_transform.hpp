#pragma once
#include <cstdint>
#include <cstring>

namespace ams::mitm::applet::overlay {

    // VIC flips its entire output, including the extra slots. Counter-flip
    // only the changed RGBA8 tiles on the overlay worker. A 16x8 GOB is
    // 512 bytes. Each column holds 16 GOBs per 128-row block.
    constexpr uint32_t Mirror(uint32_t x, uint32_t width, bool flip) {
        return flip ? width - 1 - x : x;
    }

    constexpr uint32_t TileOffset(uint32_t col, uint32_t row, uint32_t cols) {
        return ((row / 16 * cols + col) * 16 + row % 16) * 512;
    }

    // Source is one block row (or a horizontal chunk of one), starting
    // at column x0 and block row band. Flip around the visible height,
    // never around the 768 padded rows of a 720-line surface.
    inline void CopyBand(uint8_t *dst, const uint8_t *src, uint32_t cols, uint32_t height,
                         uint32_t x0, uint32_t band, uint32_t count, uint32_t flip) {
        if (!flip) {
            std::memcpy(dst + TileOffset(x0, band * 16, cols), src, count * 8192);
            return;
        }
        for (uint32_t x = 0; x < count; ++x) {
            const uint32_t dx = Mirror(x0 + x, cols, flip & 1);
            for (uint32_t i = 0; i < 16; ++i) {
                const uint32_t y = band * 16 + i;
                if (y >= height / 8) { break; }
                const uint32_t dy = Mirror(y, height / 8, flip & 2);
                auto *out = dst + TileOffset(dx, dy, cols);
                const auto *in = src + TileOffset(x, i, count);
                // Within a GOB, byte-address bits 8,5 are the horizontal
                // 16-byte groups, 7,6,4 the scanline. Preserve RGBA order.
                const uint32_t mask = ((flip & 1) ? 0x120u : 0u) | ((flip & 2) ? 0xd0u : 0u);
                for (uint32_t k = 0; k < 512; k += 16) {
                    const auto *p = in + (k ^ mask);
                    if (!(flip & 1)) { std::memcpy(out + k, p, 16); }
                    else {
                        for (uint32_t j = 0; j < 16; j += 4) {
                            std::memcpy(out + k + j, p + (12 - j), 4);
                        }
                    }
                }
            }
        }
    }

    // Match the destination rectangle as well as the pixels, in output
    // coordinates after the game's crop has been applied.
    inline void MirrorRect(uint32_t &lo, uint32_t &hi, uint32_t extent) {
        const uint32_t old = lo;
        lo = extent - 1 - hi;
        hi = extent - 1 - old;
    }

    constexpr bool Matches(uint32_t pub, uint32_t flip) {
        return (pub & 2) && (pub >> 2) == flip;
    }
}
