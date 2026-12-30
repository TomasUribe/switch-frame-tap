/*
 * Upside-down copies of the overlays (applet_mitm_overlay.cpp).
 *
 * Some games (Doom, Paper Mario TTYD) draw upside down and present with
 * flip-V; the stream's VIC job flips its whole output, overlays included. So
 * for those games the overlays are stored upside down and placed mirrored.
 *
 * The surfaces are block-linear with 16-GOB blocks: 8 KB per 64-byte-wide GOB
 * column of a 128-row block row. Turning one upside down is: the block rows in
 * reverse order (the caller's part), and rows 0-127 of each block reversed.
 *
 * No hardware in here, so it has a host test (test/ovlflip_test.cpp).
 */
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>

namespace ams::mitm::applet::ovlflip {

    constexpr size_t   kBlockBytes = 0x2000;
    constexpr uint32_t kBlockRows  = 128;

    /* where 16-byte column k (0-3) of row y (0-127) sits in a block */
    constexpr size_t UnitOffset(uint32_t k, uint32_t y) {
        const uint32_t yy = y % 8;
        return (y / 8) * 512 + (k / 2) * 256 + (yy / 2) * 64 + (k % 2) * 32 + (yy % 2) * 16;
    }

    /* reverse the 128 rows of every block in p (n: a multiple of 8 KB), in place */
    inline void FlipBlocks(uint8_t *p, size_t n) {
        for (; n >= kBlockBytes; p += kBlockBytes, n -= kBlockBytes) {
            for (uint32_t y = 0; y < kBlockRows / 2; ++y) {
                for (uint32_t k = 0; k < 4; ++k) {
                    uint8_t *a = p + UnitOffset(k, y), *b = p + UnitOffset(k, kBlockRows - 1 - y);
                    uint64_t ta[2], tb[2];
                    std::memcpy(ta, a, 16);
                    std::memcpy(tb, b, 16);
                    std::memcpy(a, tb, 16);
                    std::memcpy(b, ta, 16);
                }
            }
        }
    }

    /* the rows a surface of h rows takes up: whole 128-row block rows */
    constexpr uint32_t PaddedRows(uint32_t h) { return (h + kBlockRows - 1) / kBlockRows * kBlockRows; }
    /* the first row of the picture in the upside-down surface (the padding below it is now above) */
    constexpr uint32_t FirstRow(uint32_t h) { return PaddedRows(h) - h; }

}
