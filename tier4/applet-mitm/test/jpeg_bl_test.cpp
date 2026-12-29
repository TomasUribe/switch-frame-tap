/* the console's screen capture into a block-linear picture: a 4:2:2 JPEG of
 * four coloured quarters, then the same file broken in many ways */
#include "../source/jpeg_bl.hpp"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace ams::mitm::applet::jpegbl;

int main(int argc, char **argv) {
    assert(argc == 2);
    std::vector<uint8_t> in(1 << 20), out(OutBytes);
    FILE *f = std::fopen(argv[1], "rb");
    assert(f != nullptr);
    in.resize(std::fread(in.data(), 1, in.size(), f));
    std::fclose(f);

    /* every pixel has its own place inside the picture */
    std::vector<bool> used(OutBytes / 4);
    for (uint32_t y = 0; y < H; ++y) {
        for (uint32_t x = 0; x < W; ++x) {
            const uint32_t o = OffX(x) + OffY(y);
            assert(o % 4 == 0 && o < OutBytes && !used[o / 4]);
            used[o / 4] = true;
        }
    }

    static Decoder d;
    assert(d.Decode(in.data(), in.size(), out.data()));
    const auto near = [&](uint32_t x, uint32_t y, int r, int g, int b) {
        const uint8_t *p = out.data() + OffX(x) + OffY(y);
        return std::abs(p[0] - r) < 5 && std::abs(p[1] - g) < 5 && std::abs(p[2] - b) < 5 && p[3] == 255;
    };
    assert(near(500, 20, 0, 0, 0) && near(1279, 0, 220, 40, 30) && near(0, 719, 20, 180, 60) && near(1279, 719, 40, 60, 230));

    unsigned r = 1;
    const auto rnd = [&] { r = r * 1103515245u + 12345u; return r >> 4; };
    for (int k = 0; k < 200; ++k) {
        std::vector<uint8_t> q = in;
        if (k & 1) { q.resize(rnd() % q.size()); q.shrink_to_fit(); }
        for (int j = 0; j < 20 && !q.empty(); ++j) { q[rnd() % (k & 2 ? q.size() : std::min<size_t>(q.size(), 700))] = static_cast<uint8_t>(rnd()); }
        static_cast<void>(d.Decode(q.data(), q.size(), out.data()));
    }
    assert(!d.Decode(in.data(), 0, out.data()) && !d.Decode(in.data(), 300, out.data()));
    std::puts("jpeg_bl: ok");
}
