#include <cassert>
#include <vector>
#include "overlay_transform.hpp"

using namespace ams::mitm::applet::overlay;

// Independent pixel address using the Tegra RGBA8 block-linear layout.
static uint32_t addr(uint32_t x, uint32_t y, uint32_t w) {
    return (y / 128 * w * 512 + x / 16 * 8192 + y % 128 / 8 * 512 +
            x % 16 / 8 * 256 + y % 8 / 2 * 64 + x % 8 / 4 * 32 +
            y % 2 * 16 + x % 4 * 4) / 4;
}

static void check(uint32_t w, uint32_t h, bool wide = false) {
    const auto bands = (h + 127) / 128, cols = w / 16;
    const uint32_t chunk = wide ? 28 : cols;
    std::vector<uint32_t> src(w * bands * 128, 0);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) { src[addr(x,y,w)] = 0xab000000 + w*y + x; }
    }
    for (uint32_t flip = 0; flip < 4; ++flip) {
        std::vector<uint32_t> dst(src.size() + 2, 0xdeadbeef);
        for (uint32_t band = 0; band < bands; ++band) {
            for (uint32_t col = 0; col < cols; col += chunk) {
                const auto start = addr(col * 16, band * 128, w);
                CopyBand(reinterpret_cast<uint8_t *>(dst.data()+1),
                         reinterpret_cast<const uint8_t *>(src.data()+start), cols, h,
                         col, band, cols - col < chunk ? cols - col : chunk, flip);
            }
        }
        assert(dst.front() == 0xdeadbeef && dst.back() == 0xdeadbeef);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const auto dx = flip & 1 ? w-1-x : x, dy = flip & 2 ? h-1-y : y;
                assert(dst[1+addr(dx,dy,w)] == 0xab000000 + w*y + x);
            }
        }
        for (uint32_t old = 0; old < 4; ++old) {
            assert(Matches(3 | (old << 2), flip) == (old == flip));
            assert(!Matches(old << 2, flip));
        }
    }
}

int main() {
    check(448,720); check(464,720); check(448,128);
    check(1280,128,true); check(1920,128,true);
    uint32_t top = 0, bottom = 191;
    MirrorRect(top,bottom,1080);
    assert(top == 888 && bottom == 1079);
    MirrorRect(top,bottom,1080);
    assert(top == 0 && bottom == 191);
    uint32_t left = 816, right = 1279;
    MirrorRect(left,right,1280);
    assert(left == 0 && right == 463);
}
