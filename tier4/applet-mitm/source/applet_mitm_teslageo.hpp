/*
 * Tesla / Ultrahand frame-buffer geometries (applet_mitm_overlay.cpp).
 *
 * Stock Tesla draws 2 x 448x720 RGBA4444 (1344 KB). libultrahand-based
 * overlays (Status Monitor's MangoHUD / Mini / FPS / Micro modes) ask for
 * larger layers instead: 1280x720 normally, 832x1080 pixel-perfect when
 * docked, smaller ones on a 4 MB heap or for the Micro mode.
 *
 * All are block-linear RGBA4444: 64-byte GOB columns (32 px at 2 B/px),
 * 128-row block rows of 8 KB per column. Columns per band =
 * ceil(width / 32), bands = ceil(height / 128), one buffer =
 * cols * bands * 8 KB, two buffers per region.
 *
 * The stream keeps blending Tesla at 448x720 top-left (the existing VIC
 * slots and area are sized for that), so for wider / taller surfaces only
 * the leftmost 448 px of each 128-row band is read and converted. MangoHUD
 * and friends draw top-left, so their content survives the crop; anything
 * dragged past 448 px / 720 rows clips (logged once per geometry).
 *
 * No hardware in here, so it has a host test (test/teslageo_test.cpp).
 */
#pragma once
#include <cstdint>
#include <cstddef>

namespace ams::mitm::applet::teslageo {

    constexpr uint64_t kBlockBytes = 0x2000;
    constexpr uint32_t kOutW = 448;          /* what the stream blends (px) */
    constexpr uint32_t kOutCols = 14;        /* 448 / 32 */
    constexpr uint32_t kOutBands = 6;       /* ceil(720 / 128) */
    constexpr uint64_t kBandBytes = (uint64_t)kOutCols * kBlockBytes;   /* 112 KB */

    struct Geo {
        uint32_t w, h;          /* framebuffer pixels */
        uint32_t cols, bands;   /* GOB columns per band, 128-row bands */
        uint64_t buf;           /* one buffer, bytes */
        uint64_t region;        /* both buffers, bytes */
    };

    constexpr uint64_t BufBytes(uint32_t cols, uint32_t bands) {
        return (uint64_t)cols * bands * kBlockBytes;
    }

    /* Preferred first on a region-size collision (Mango/Mini/FPS over Micro). */
    struct Entry { uint32_t w, h, cols, bands; };
    constexpr Entry kEntries[] = {
        { 448,  720, 14, 6 },   /* stock Tesla / Ultrahand menu */
        { 1280, 720, 40, 6 },   /* MangoHUD, Mini, FPS, game-resolutions */
        { 832, 1080, 26, 9 },   /* docked pixel-perfect (1080p) */
        { 832,  554, 26, 5 },   /* docked pixel-perfect, 4 MB heap */
        { 1280, 360, 40, 3 },   /* Micro, 4 MB heap */
        { 1920, 480, 60, 4 },   /* Micro, docked pixel-perfect (same region as 1280x720) */
        { 1920, 240, 60, 2 },   /* Micro, docked pixel-perfect, 4 MB heap (same region as 1280x360) */
    };
    constexpr uint32_t kEntryCount = sizeof(kEntries) / sizeof(kEntries[0]);

    constexpr uint64_t RegionOf(const Entry &e) {
        return 2ull * (uint64_t)e.cols * e.bands * kBlockBytes;
    }
    constexpr uint64_t BufOf(const Entry &e) {
        return (uint64_t)e.cols * e.bands * kBlockBytes;
    }

    constexpr Geo GeoOf(const Entry &e) {
        return Geo{ e.w, e.h, e.cols, e.bands, BufOf(e), RegionOf(e) };
    }

    /* First table entry whose region is `size` bytes, else -1. */
    constexpr int FindFirst(uint64_t size) {
        for (uint32_t i = 0; i < kEntryCount; ++i) {
            if (RegionOf(kEntries[i]) == size) { return (int)i; }
        }
        return -1;
    }

    /* Next entry after `after` with the same region size (region collisions),
     * else -1. Lets the reader flip to the alternate when the preferred one
     * stays empty while Tesla presents. */
    constexpr int FindNext(uint64_t size, int after) {
        for (uint32_t i = (uint32_t)(after + 1); i < kEntryCount; ++i) {
            if (RegionOf(kEntries[i]) == size) { return (int)i; }
        }
        return -1;
    }

    constexpr bool HasAlternate(uint64_t size) {
        int first = FindFirst(size);
        return first >= 0 && FindNext(size, first) >= 0;
    }

    /* Byte offset of band `band`'s leftmost crop inside slot `slot`'s buffer:
     * slot base + band * full stride; the read itself is kBandBytes. */
    constexpr uint64_t BandSrcOff(uint32_t slot, uint64_t buf, uint32_t cols, uint32_t band) {
        return (uint64_t)slot * buf + (uint64_t)band * cols * kBlockBytes;
    }

    /* The leftmost crop fits the reader's band buffer for every entry. */
    constexpr bool CropFits(const Entry &e) {
        return e.cols >= kOutCols;
    }

}
