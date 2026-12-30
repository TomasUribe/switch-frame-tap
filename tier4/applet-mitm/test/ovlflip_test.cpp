/*
 * Host test for applet_mitm_ovlflip.hpp: turning a block-linear overlay
 * surface upside down.
 *
 *   g++ -std=c++20 -Wall -Wextra -I../source ovlflip_test.cpp -o ovlflip_test && ./ovlflip_test
 */
#include "applet_mitm_ovlflip.hpp"
#include <cstdio>
#include <vector>

namespace of = ams::mitm::applet::ovlflip;

static int g_fail = 0;
static void Check(bool ok, const char *what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) { ++g_fail; }
}

/* byte xb (0-63) of row y (0-7) in a GOB: the formula applet_mitm_overlay.cpp uses */
static uint32_t GobOffset(uint32_t xb, uint32_t y) { return (xb / 32) * 256 + (y / 2) * 64 + ((xb % 32) / 16) * 32 + (y % 2) * 16 + (xb % 16); }
/* RGBA8 pixel (x, y) of a surface `cols` GOB columns wide */
static size_t At(uint32_t x, uint32_t y, uint32_t cols) {
    return (size_t)((y / 128) * cols + x / 16) * of::kBlockBytes + (y % 128) / 8 * 512 + GobOffset((x % 16) * 4, y % 8);
}

static void Surface(uint32_t w, uint32_t h, const char *what) {
    const uint32_t cols = (w + 15) / 16, rows = of::PaddedRows(h), brows = rows / 128;
    const size_t row_bytes = cols * of::kBlockBytes;
    std::vector<uint8_t> in(brows * row_bytes), out(in.size());
    auto px = [](uint32_t x, uint32_t y) { return (y << 16 | x) + 1; };
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) { const uint32_t v = px(x, y); std::memcpy(&in[At(x, y, cols)], &v, 4); }
    }
    /* as the overlays do it: strip by strip, the strips in reverse order */
    for (uint32_t r = 0; r < brows; ++r) {
        std::vector<uint8_t> strip(in.begin() + r * row_bytes, in.begin() + (r + 1) * row_bytes);
        of::FlipBlocks(strip.data(), strip.size());
        std::memcpy(&out[(brows - 1 - r) * row_bytes], strip.data(), row_bytes);
    }
    bool ok = true;
    for (uint32_t y = 0; y < h && ok; ++y) {
        for (uint32_t x = 0; x < w && ok; ++x) {
            uint32_t v = 0;
            std::memcpy(&v, &out[At(x, of::FirstRow(h) + y, cols)], 4);
            ok = v == px(x, h - 1 - y);
        }
    }
    Check(ok, what);
}

int main() {
    Surface(448, 128, "the volume bar, 448x128");
    Surface(448, 720, "Tesla, 448x720");
    Surface(464, 720, "the quick settings, 464x720");
    Surface(640, 360, "the power menu at half size, 640x360");
    Surface(1920, 128, "a wide Tesla band, 1920x128");
    Check(of::FirstRow(128) == 0 && of::FirstRow(720) == 48 && of::FirstRow(360) == 24, "the padding above the picture");

    std::vector<uint8_t> a(3 * of::kBlockBytes);
    for (size_t i = 0; i < a.size(); ++i) { a[i] = (uint8_t)(i * 31 + i / 251); }
    std::vector<uint8_t> b = a;
    of::FlipBlocks(b.data(), b.size());
    Check(a != b, "a flip changes the block");
    of::FlipBlocks(b.data(), b.size());
    Check(a == b, "flipped twice it is the same again");

    std::printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
