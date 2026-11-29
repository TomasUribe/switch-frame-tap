/*
 * Host test for applet_mitm_teslageo.hpp: Tesla / Ultrahand frame-buffer
 * geometries - stock 448x720 plus the larger libultrahand layers (Status
 * Monitor MangoHUD / Mini / FPS / Micro, docked pixel-perfect).
 *
 *   g++ -std=c++20 -Wall -Wextra -I../source teslageo_test.cpp -o teslageo_test && ./teslageo_test
 */
#include "applet_mitm_teslageo.hpp"
#include <cstdio>
#include <cstdint>

namespace tg = ams::mitm::applet::teslageo;

static int g_fail = 0;
static void Check(bool ok, const char *what) {
    if (ok) { std::printf("ok   %s\n", what); }
    else { std::printf("FAIL %s\n", what); ++g_fail; }
}

int main() {
    /* region sizes the reader keys on */
    Check(tg::RegionOf(tg::kEntries[0]) == 1344u * 1024, "stock 448x720 region is 1344 KB");
    Check(tg::RegionOf(tg::kEntries[1]) == 3840u * 1024, "1280x720 region is 3840 KB");
    Check(tg::RegionOf(tg::kEntries[2]) == 3744u * 1024, "832x1080 region is 3744 KB");
    Check(tg::RegionOf(tg::kEntries[3]) == 2080u * 1024, "832x554 region is 2080 KB");
    Check(tg::RegionOf(tg::kEntries[4]) == 1920u * 1024, "1280x360 region is 1920 KB");

    /* one buffer is half the region */
    for (uint32_t i = 0; i < tg::kEntryCount; ++i) {
        if (tg::BufOf(tg::kEntries[i]) * 2 != tg::RegionOf(tg::kEntries[i])) {
            std::printf("FAIL entry %u: buf*2 != region\n", i);
            ++g_fail;
        }
    }
    std::printf("ok   every entry: buf*2 == region\n");

    /* stock lookup still finds the old geometry first */
    Check(tg::FindFirst(1344u * 1024) == 0, "1344 KB -> stock entry 0");
    Check(tg::FindFirst(3744u * 1024) == 2, "3744 KB -> 832x1080 entry 2");
    Check(tg::FindFirst(2080u * 1024) == 3, "2080 KB -> 832x554 entry 3");
    Check(tg::FindFirst(1234u * 1024) == -1, "unknown size -> -1");

    /* collisions prefer Mango/Mini/FPS shapes, Micro reachable via FindNext */
    Check(tg::FindFirst(3840u * 1024) == 1, "3840 KB prefers 1280x720 over 1920x480");
    Check(tg::FindNext(3840u * 1024, 1) == 5, "3840 KB alternate is 1920x480");
    Check(tg::FindNext(3840u * 1024, 5) == -1, "3840 KB has no third candidate");
    Check(tg::FindFirst(1920u * 1024) == 4, "1920 KB prefers 1280x360 over 1920x240");
    Check(tg::FindNext(1920u * 1024, 4) == 6, "1920 KB alternate is 1920x240");
    Check(tg::HasAlternate(3840u * 1024), "3840 KB reports an alternate");
    Check(tg::HasAlternate(1920u * 1024), "1920 KB reports an alternate");
    Check(!tg::HasAlternate(1344u * 1024), "1344 KB has no alternate");

    /* every entry is at least as wide as the 448 px crop */
    {
        bool ok = true;
        for (uint32_t i = 0; i < tg::kEntryCount; ++i) { ok &= tg::CropFits(tg::kEntries[i]); }
        Check(ok, "leftmost 448 px crop fits every entry");
    }

    /* band offsets: slot base + band * full stride; the crop read is 112 KB */
    {
        const auto e = tg::kEntries[1];   /* 1280x720: 40 cols */
        const uint64_t buf = tg::BufOf(e);
        Check(tg::BandSrcOff(0, buf, e.cols, 0) == 0, "1280x720 slot 0 band 0 at +0");
        Check(tg::BandSrcOff(0, buf, e.cols, 1) == 40ull * 8192, "1280x720 band stride is 40*8KB");
        Check(tg::BandSrcOff(1, buf, e.cols, 0) == buf, "1280x720 slot 1 at +buf");
        Check(tg::BandSrcOff(1, buf, e.cols, 5) == buf + 5ull * 40 * 8192, "1280x720 slot 1 band 5");
        Check(tg::BandSrcOff(1, buf, e.cols, 5) + tg::kBandBytes <= 2 * buf,
              "1280x720 last crop read stays inside the region");
    }
    {
        const auto e = tg::kEntries[2];   /* 832x1080: 26 cols, 9 bands */
        const uint64_t buf = tg::BufOf(e);
        Check(tg::BandSrcOff(0, buf, e.cols, 8) == 8ull * 26 * 8192, "832x1080 band 8 stride is 26*8KB");
        Check(tg::BandSrcOff(0, buf, e.cols, 5) + tg::kBandBytes <= buf,
              "832x1080 output bands 0..5 stay inside one buffer");
    }
    {
        const auto e = tg::kEntries[0];   /* stock: contiguous bands */
        const uint64_t buf = tg::BufOf(e);
        Check(tg::BandSrcOff(0, buf, e.cols, 1) == 14ull * 8192, "stock band stride is 14*8KB (contiguous)");
    }

    /* the reader's six 112 KB output bands fit the old Tesla buffer allowance */
    Check(6ull * tg::kBandBytes == 672u * 1024, "six crop bands are 672 KB (old TeslaSrcBuf)");

    std::printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
