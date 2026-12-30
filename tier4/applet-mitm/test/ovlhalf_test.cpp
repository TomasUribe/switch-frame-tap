/*
 * Host test for applet_mitm_ovlhalf.hpp: the halved power menu against a plain
 * pixel-by-pixel version, the right way up and upside down.
 *
 *   g++ -std=c++20 -O2 -Wall -Wextra -I../source ovlhalf_test.cpp -o ovlhalf_test && ./ovlhalf_test
 */
#include "applet_mitm_ovlhalf.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace oh = ams::mitm::applet::ovlhalf;
namespace of = ams::mitm::applet::ovlflip;

static uint32_t GobOffset(uint32_t xb, uint32_t y) { return (xb / 32) * 256 + (y / 2) * 64 + ((xb % 32) / 16) * 32 + (y % 2) * 16 + (xb % 16); }
static size_t At(uint32_t x, uint32_t y, uint32_t cols) {
    return (size_t)((y / 128) * cols + x / 16) * of::kBlockBytes + (y % 128) / 8 * 512 + GobOffset((x % 16) * 4, y % 8);
}

int main() {
    uint32_t inv[256] = {};
    for (uint32_t a = 1; a < 256; ++a) { inv[a] = (255u << 16) / a; }
    const size_t row = 80 * of::kBlockBytes;
    std::vector<uint8_t> in(6 * row);
    std::srand(1);
    for (uint32_t y = 0; y < 768; ++y) {
        for (uint32_t x = 0; x < 1280; ++x) {
            uint8_t p[4] = { 0, 0, 0, 128 };                       /* the dimmed screen */
            if (y < 40) { p[3] = 0; }                              /* nothing */
            else if (x > 300 && x < 900 && y > 200 && y < 500) {   /* the dialog: anything premultiplied */
                p[3] = (uint8_t)(std::rand() & 255);
                for (int k = 0; k < 3; ++k) { p[k] = p[3] ? (uint8_t)(std::rand() % (p[3] + 1)) : 0; }
            }
            std::memcpy(&in[At(x, y, 80)], p, 4);
        }
    }
    int fail = 0;
    for (int flip = 0; flip < 2; ++flip) {
        std::vector<uint8_t> out(3 * oh::Cols * of::kBlockBytes, 0xEE);
        for (uint32_t r = 0; r < 6; ++r) { oh::HalveRow(&in[r * row], r, out.data(), flip != 0, inv); }
        uint32_t bad = 0;
        for (uint32_t y = 0; y < oh::H; ++y) {
            for (uint32_t x = 0; x < oh::W; ++x) {
                uint32_t s[4] = {};
                for (uint32_t q = 0; q < 4; ++q) { for (uint32_t k = 0; k < 4; ++k) { s[k] += in[At(2 * x + (q & 1), 2 * y + (q >> 1), 80) + k]; } }
                for (uint32_t k = 0; k < 4; ++k) { s[k] = (s[k] + 2) / 4; }
                uint8_t w[4] = { 0, 0, 0, (uint8_t)s[3] };
                for (uint32_t k = 0; k < 3 && s[3] != 0; ++k) { const uint32_t v = (s[k] * inv[s[3]]) >> 16; w[k] = (uint8_t)(v > 255 ? 255 : v); }
                const uint32_t dy = flip ? of::PaddedRows(oh::H) - 1 - y : y;
                if (std::memcmp(w, &out[At(x, dy, oh::Cols)], 4) != 0) { ++bad; }
            }
        }
        std::printf("%s %s: %u pixels differ\n", bad ? "FAIL" : "ok  ", flip ? "upside down" : "right way up", bad);
        fail += bad != 0;
    }
    /* finished or half drawn: the screen dimmed to 200, a dialog on top */
    for (uint32_t y = 0; y < 768; ++y) {
        for (uint32_t x = 0; x < 1280; ++x) {
            const bool dialog = x > 300 && x < 900 && y > 200 && y < 500;
            const uint8_t p[4] = { 0, 0, 0, (uint8_t)(y >= 720 ? 0 : dialog ? 200 + (x + y) % 56 : 200) };   /* rows 720-767 are never drawn */
            std::memcpy(&in[At(x, y, 80)], p, 4);
        }
    }
    const auto check = [&](bool ok, const char *what) { std::printf("%s %s\n", ok ? "ok  " : "FAIL", what); fail += !ok; };
    bool all = true;
    for (uint32_t r = 0; r < 6; ++r) { all = all && oh::Finished(&in[r * row], r); }
    check(all, "a finished menu");
    for (uint32_t x = 480; x < 488; ++x) { in[At(x, 301, 80) + 3] = 40; }     /* 8 x 1 pixels not drawn yet */
    check(!oh::Finished(&in[2 * row], 2) && oh::Finished(&in[3 * row], 3), "a hole in one strip");
    std::vector<uint8_t> none(row);
    check(oh::Finished(none.data(), 0), "nothing dimmed: no verdict");
    /* the quick settings: 29 columns, the panel from x 4 on, dimmed to 230 */
    const uint32_t qc = 29;
    std::vector<uint8_t> qs(6 * qc * of::kBlockBytes);
    const size_t qrow = qc * of::kBlockBytes;
    for (uint32_t y = 0; y < 720; ++y) {
        for (uint32_t x = 4; x < qc * 16; ++x) { qs[At(x, y, qc) + 3] = (uint8_t)(x > 40 && x < 420 && y > 240 && y < 320 ? 255 : 230); }
    }
    const auto whole = [&] { bool ok = true; for (uint32_t r = 0; r < 6; ++r) { ok = ok && oh::PanelFinished(&qs[r * qrow], r, qc); } return ok; };
    check(whole(), "finished quick settings");
    qs[At(200, 300, qc) + 3] = 60;
    check(!oh::PanelFinished(&qs[2 * qrow], 2, qc) && oh::PanelFinished(&qs[1 * qrow], 1, qc), "quick settings: a hole in one strip");
    qs[At(200, 300, qc) + 3] = 255;
    qs[At(16, 0, qc) + 3] = 0;
    check(!oh::PanelFinished(&qs[0], 0, qc), "quick settings: a hole in the corner itself");
    qs[At(16, 0, qc) + 3] = 230;
    qs[At(300, 719, qc) + 3] = 0;
    check(!oh::PanelFinished(&qs[5 * qrow], 5, qc), "quick settings: a hole in the last row");
    std::vector<uint8_t> gone(qrow);
    check(oh::PanelFinished(gone.data(), 0, qc), "quick settings: an empty strip is finished");
    return fail != 0;
}
