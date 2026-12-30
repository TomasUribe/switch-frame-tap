/*
 * A full-screen overlay (the power menu) at half size, for applet_mitm_overlay.cpp:
 * 1280x720 premultiplied RGBA8 in, 640x360 straight alpha out, both block-linear
 * with 16-GOB blocks; each 2x2 averaged, then un-premultiplied.
 *
 * The menu redraws all the time, and its picture is only taken when it did not
 * change while it was worked on - so this has to be quick. Most of the screen
 * is one dimmed colour: four equal pixels like the last four are not worked
 * out again.
 *
 * No hardware in here, so it has a host test (test/ovlhalf_test.cpp).
 */
#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <initializer_list>
#include "applet_mitm_ovlflip.hpp"

namespace ams::mitm::applet::ovlhalf {

    constexpr uint32_t W = 640, H = 360, Cols = 40;   /* GOB columns of the output; the input has twice as many */

    /* where 16-byte column u (0-3) of row y (0-7) sits in a GOB */
    constexpr size_t Unit(uint32_t u, uint32_t y) { return (u / 2) * 256 + (y / 2) * 64 + (u % 2) * 32 + (y % 2) * 16; }

    /* four premultiplied pixels -> one straight; inv[a] = (255 << 16) / a */
    inline uint32_t Mix(uint32_t p0, uint32_t p1, uint32_t p2, uint32_t p3, const uint32_t *inv) {
        const uint32_t a = ((p0 >> 24) + (p1 >> 24) + (p2 >> 24) + (p3 >> 24) + 2) / 4;
        if (a == 0) { return 0; }
        uint32_t px = a << 24;
        for (uint32_t s = 0; s < 24; s += 8) {
            const uint32_t v = ((((p0 >> s & 255) + (p1 >> s & 255) + (p2 >> s & 255) + (p3 >> s & 255) + 2) / 4) * inv[a]) >> 16;
            px |= (v > 255 ? 255 : v) << s;
        }
        return px;
    }

    /* is this block row finished? The power menu dims the whole screen first and
     * draws on top of that, which never makes a pixel more see-through: one that
     * is, is still being drawn (the menu came as dashed text with the bright
     * background in the gaps). The dimming is read at the four corners. */
    inline bool Finished(const uint8_t *in, uint32_t R) {
        const uint32_t rows = (R + 1) * 128 <= H * 2 ? 128 : H * 2 - R * 128;
        const auto alpha = [in](uint32_t x, uint32_t y) -> uint32_t { return in[(x / 16) * ovlflip::kBlockBytes + (y / 8) * 512 + Unit((x % 16) / 4, y % 8) + (x % 4) * 4 + 3]; };
        uint32_t dim = 255;
        for (const uint32_t y : { 0u, rows - 1 }) {
            for (const uint32_t x : { 0u, 2 * W - 1 }) { if (alpha(x, y) < dim) { dim = alpha(x, y); } }
        }
        if (dim <= 2) { return true; }          /* not dimmed (yet): nothing to tell by */
        for (uint32_t c = 0; c < Cols * 2; ++c) {
            const uint8_t *g = in + c * ovlflip::kBlockBytes;
            uint32_t low = 255;
            for (uint32_t i = 0; i < rows / 8 * 512; i += 4) { low = g[i + 3] < low ? g[i + 3] : low; }
            if (low + 2 < dim) { return false; }
        }
        return true;
    }

    /* the same for the quick settings: a strip `cols` GOB columns wide, one
     * dimmed colour from edge to edge with everything drawn on top. Its first
     * column is left out - the panel begins inside it (x 820; the strip at 816).
     * The dimming is the least see-through of the corners: a hole can lie in a
     * corner itself (they ran diagonally from the top left one). */
    inline bool PanelFinished(const uint8_t *in, uint32_t R, uint32_t cols) {
        const uint32_t rows = (R + 1) * 128 <= H * 2 ? 128 : H * 2 - R * 128;
        const auto alpha = [in](uint32_t x, uint32_t y) -> uint32_t { return in[(x / 16) * ovlflip::kBlockBytes + (y / 8) * 512 + Unit((x % 16) / 4, y % 8) + (x % 4) * 4 + 3]; };
        uint32_t dim = 0;
        for (const uint32_t y : { 0u, rows - 1 }) {
            for (const uint32_t x : { 16u, cols * 16 - 1 }) { if (alpha(x, y) > dim) { dim = alpha(x, y); } }
        }
        for (uint32_t c = 1; c < cols; ++c) {
            const uint8_t *g = in + c * ovlflip::kBlockBytes;
            for (uint32_t i = 0; i < rows / 8 * 512; i += 4) { if (g[i + 3] + 2u < dim) { return false; } }
        }
        return true;
    }

    /* the 128-row block row R (0-5) of the input into dst; flip: dst is stored upside down */
    inline void HalveRow(const uint8_t *in, uint32_t R, uint8_t *dst, bool flip, const uint32_t *inv) {
        constexpr size_t Block = ovlflip::kBlockBytes;
        uint32_t last = 0, last_px = 0;                      /* four transparent pixels -> transparent */
        for (uint32_t oy = 0; oy < 64; ++oy) {
            const uint32_t Y = R * 64 + oy;
            if (Y >= H) { break; }
            const uint32_t iy = 2 * oy, DY = flip ? ovlflip::PaddedRows(H) - 1 - Y : Y;
            const uint8_t *srow = in + (iy / 8) * 512;
            uint8_t *drow = dst + (DY / 128) * Cols * Block + ((DY % 128) / 8) * 512;
            for (uint32_t ou = 0; ou < W / 4; ++ou) {        /* 4 pixels out: 8 x 2 in */
                uint32_t t[8], b[8], o[4];
                const uint8_t *g = srow + (ou / 2) * Block;
                const uint32_t iu = (ou % 2) * 2;
                std::memcpy(t,     g + Unit(iu,     iy % 8),     16);
                std::memcpy(t + 4, g + Unit(iu + 1, iy % 8),     16);
                std::memcpy(b,     g + Unit(iu,     iy % 8 + 1), 16);
                std::memcpy(b + 4, g + Unit(iu + 1, iy % 8 + 1), 16);
                for (uint32_t k = 0; k < 4; ++k) {
                    const uint32_t p = t[2 * k];
                    if (((p ^ t[2 * k + 1]) | (p ^ b[2 * k]) | (p ^ b[2 * k + 1])) == 0) {
                        if (p != last) { last = p; last_px = Mix(p, p, p, p, inv); }
                        o[k] = last_px;
                    } else {
                        o[k] = Mix(p, t[2 * k + 1], b[2 * k], b[2 * k + 1], inv);
                    }
                }
                std::memcpy(drow + (ou / 4) * Block + Unit(ou % 4, DY % 8), o, 16);
            }
        }
    }

}
