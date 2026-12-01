/*
 * Host test for applet_mitm_slotmatch.hpp: a game with one buffer per
 * swapchain slot at shuffled addresses, among other buffers the same size (a
 * render target drawn every frame, one never touched, texture memory that
 * changes now and then - Moonlight loading box art), presents frames the
 * way a GPU finishes them; the matcher has to find which buffer is which slot
 * - and must never settle on a wrong match.
 *
 *   g++ -std=c++20 -Wall -Wextra -I../source slotmatch_test.cpp -o slotmatch_test && ./slotmatch_test
 */
#include "applet_mitm_slotmatch.hpp"
#include <cstdio>
#include <cstdint>
#include <algorithm>
#include <random>
#include <cstring>

namespace sm = ams::mitm::applet::slotmatch;

static int g_fail = 0;

struct Game {
    uint32_t nslots, ncand;
    uint32_t perm[sm::MaxSlots];         /* slot -> candidate */
    int rt = -1, still_buf = -1;         /* a render target drawn every frame, a buffer never drawn */
    int rts[sm::MaxCand] = {}; uint32_t nrts = 0;   /* more render targets drawn every frame */
    int pp[sm::MaxCand][2] = {}; uint32_t npp = 0;  /* ping-pong pairs: one of the two each frame (TAA history) */
    int tex[sm::MaxCand] = {}; uint32_t ntex = 0;   /* texture memory: changes now and then */
    uint32_t content[sm::MaxCand] = {};
    uint32_t picture = 0;                /* what the game draws; equal frames = a still picture */
    uint32_t next_value = 1;

    uint32_t Draw(bool still) { if (!still) { picture = next_value++; } return picture; }
};

struct Opts {
    uint32_t nslots, ncand;
    bool rt, still_buf;
    double early;      /* chance the next slot is already partly drawn when we sample */
    double skip;       /* chance the capture misses a present */
    double still;      /* chance a frame repeats the previous picture */
    uint32_t frames;
    uint32_t ntex = 0; /* texture buffers among the candidates */
    double tex_rate = 0.0;  /* chance per frame that one of them changes */
    uint32_t nrts = 0; /* extra render targets drawn every frame (a deferred renderer's passes) */
    uint32_t npp = 0;  /* ping-pong pairs */
    uint32_t used = 0; /* slots the game draws (0 = all) - Maestro draws 2 of 3 */
};

/* frames until a match (0 = none); *wrong set if the match is not the truth */
static uint32_t Run(const Opts &o, uint32_t seed, bool *wrong) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    Game g{};
    g.nslots = o.nslots; g.ncand = o.ncand;
    uint32_t order[sm::MaxCand];
    for (uint32_t c = 0; c < o.ncand; ++c) { order[c] = c; }
    std::shuffle(order, order + o.ncand, rng);
    for (uint32_t s = 0; s < o.nslots; ++s) { g.perm[s] = order[s]; }
    uint32_t k = o.nslots;
    if (o.rt) { g.rt = static_cast<int>(order[k++]); }
    if (o.still_buf) { g.still_buf = static_cast<int>(order[k++]); }
    for (uint32_t t = 0; t < o.ntex && k < o.ncand; ++t) { g.tex[g.ntex++] = static_cast<int>(order[k++]); }
    for (uint32_t t = 0; t < o.nrts && k < o.ncand; ++t) { g.rts[g.nrts++] = static_cast<int>(order[k++]); }
    for (uint32_t t = 0; t < o.npp && k + 1 < o.ncand; ++t) { g.pp[g.npp][0] = static_cast<int>(order[k++]); g.pp[g.npp++][1] = static_cast<int>(order[k++]); }

    sm::Matcher m;
    m.Reset(o.nslots, o.ncand);
    *wrong = false;
    uint32_t fed = 0;   /* the last present sampled */
    for (uint32_t n = 1; n <= o.frames; ++n) {
        const uint32_t slot = n % (o.used ? o.used : o.nslots);
        const bool still = u(rng) < o.still;
        g.content[g.perm[slot]] = g.Draw(still);                     /* the GPU finished present n */
        if (g.rt >= 0) { g.content[g.rt] = 0x80000000u | n; }       /* drawn every frame regardless */
        for (uint32_t t = 0; t < g.nrts; ++t) { g.content[g.rts[t]] = 0x10000000u | (n * 7 + t); }
        for (uint32_t t = 0; t < g.npp; ++t) { g.content[g.pp[t][n & 1]] = 0x08000000u | (n * 5 + t); }
        if (g.ntex && u(rng) < o.tex_rate) { g.content[g.tex[rng() % g.ntex]] ^= 0x20000000u | n; }
        if (u(rng) < o.early) {                                      /* the next frame already started */
            g.content[g.perm[(slot + 1) % o.nslots]] ^= 0x40000000u | n;
        }
        if (u(rng) < o.skip) { continue; }                           /* the capture never looked at present n */
        uint32_t sig[sm::MaxCand];
        for (uint32_t c = 0; c < o.ncand; ++c) { sig[c] = g.content[c] * 2654435761u + c; }
        /* the slots drawn since the last sample, as the console reads them
         * from its present ring (8 entries: up to 6 presents back) */
        uint32_t drawn = 0;
        if (fed != 0 && n - fed <= 6) { for (uint32_t c = fed + 1; c <= n; ++c) { drawn |= 1u << (c % (o.used ? o.used : o.nslots)); } }
        m.AddSpan(n, drawn, sig);
        fed = n;
        uint8_t out[sm::MaxSlots];
        int32_t weakest = 0;
        uint32_t unused = 0;
        if (m.Match(out, &weakest, &unused)) {
            for (uint32_t s = 0; s < (o.used ? o.used : o.nslots); ++s) { if (out[s] != g.perm[s]) { *wrong = true; } }
            for (uint32_t s = 0; s < o.nslots; ++s) { if (((unused >> s) & 1) != (o.used && s >= o.used ? 1u : 0u)) { *wrong = true; } }
            for (uint32_t s = 0; s < o.nslots; ++s) { for (uint32_t t = s + 1; t < o.nslots; ++t) { if (out[s] == out[t]) { *wrong = true; } } }
            return n;
        }
    }
    return 0;
}

static void Expect(const char *what, const Opts &o, uint32_t max_frames, uint32_t seeds = 200) {
    uint32_t worst = 0, failed = 0, wrong = 0;
    for (uint32_t seed = 1; seed <= seeds; ++seed) {
        bool w = false;
        const uint32_t n = Run(o, seed, &w);
        if (w) { ++wrong; }
        if (n == 0 || n > max_frames) { ++failed; }
        if (n > worst) { worst = n; }
    }
    if (wrong != 0 || failed != 0) {
        std::printf("FAIL %s: %u wrong match(es), %u run(s) not matched within %u frames (of %u)\n", what, wrong, failed, max_frames, seeds);
        ++g_fail;
    } else {
        std::printf("ok   %s: matched within %u frames\n", what, worst);
    }
}

static void ExpectNoMatch(const char *what, const Opts &o) {
    for (uint32_t seed = 1; seed <= 50; ++seed) {
        bool w = false;
        if (Run(o, seed, &w) != 0) { std::printf("FAIL %s: matched (seed %u)\n", what, seed); ++g_fail; return; }
    }
    std::printf("ok   %s: no match\n", what);
}

/* v0.7.24 (#98): slot 2's buffer and a twin that changes exactly with it -
 * Match never decides; MatchTies decides slots 0 and 1 and leaves slot 2
 * open between the two */
static void TestTies() {
    sm::Matcher m;
    const uint32_t nslots = 3, ncand = 6;
    const uint32_t perm[3] = { 1, 2, 3 };   /* DQXI: c1 c2 c3, and c4 its twin */
    m.Reset(nslots, ncand);
    uint32_t sigs[sm::MaxCand] = {}, v = 1;
    for (uint32_t i = 1; i <= 400; ++i) {
        const uint32_t slot = i % 3;
        sigs[perm[slot]] = v++;
        if (slot == 2) { sigs[4] = v++; }
        sigs[5] = v++;                       /* a render target every frame */
        m.Add(i, slot, sigs);
    }
    uint8_t out[8] = {}, other[8] = {};
    uint32_t ties = 0;
    int32_t w = 0;
    const bool plain = m.Match(out, &w);
    const bool loose = m.MatchTies(out, other, &ties);
    const bool ok = !plain && loose && ties == 4u && out[0] == 1 && out[1] == 2 &&
                    ((out[2] == 3 && other[2] == 4) || (out[2] == 4 && other[2] == 3));
    std::printf("%s  ties: slot 2 open between its buffer and a twin (Match %d, MatchTies %d, ties %u, out %u %u %u / %u)\n",
                ok ? "ok  " : "FAIL", plain, loose, ties, out[0], out[1], out[2], other[2]);
    if (!ok) { ++g_fail; }
    /* and a clear game: MatchTies agrees with Match, no ties */
    m.Reset(nslots, ncand);
    std::memset(sigs, 0, sizeof(sigs));
    for (uint32_t i = 1; i <= 400; ++i) {
        const uint32_t slot = i % 3;
        sigs[perm[slot]] = v++;
        sigs[5] = v++;
        m.Add(i, slot, sigs);
    }
    uint8_t a[8] = {};
    const bool p2 = m.Match(a, &w), l2 = m.MatchTies(out, other, &ties);
    const bool ok2 = p2 && l2 && ties == 0 && std::memcmp(a, out, 3) == 0;
    std::printf("%s  ties: a clear match has none and agrees with Match\n", ok2 ? "ok  " : "FAIL");
    if (!ok2) { ++g_fail; }
}

int main() {
    TestTies();
    /* Smash Ultimate: three slots, three buffers, nothing else */
    Expect("3 slots, 3 buffers",                    { 3, 3,  false, false, 0.0,  0.0,  0.0,  600 }, 60);
    Expect("3 slots among 6 buffers",               { 3, 6,  true,  true,  0.0,  0.0,  0.0,  600 }, 60);
    Expect("+ next slot drawn early 30%",           { 3, 6,  true,  true,  0.30, 0.0,  0.0,  1200 }, 300);
    Expect("+ 20% presents missed",                 { 3, 6,  true,  true,  0.10, 0.20, 0.0,  1200 }, 300);
    Expect("+ 40% still frames",                    { 3, 6,  true,  true,  0.10, 0.10, 0.40, 2000 }, 600);
    Expect("double-buffered game",                  { 2, 4,  true,  true,  0.10, 0.10, 0.0,  1200 }, 300);
    Expect("12 candidates",                         { 3, 12, true,  true,  0.10, 0.10, 0.10, 1200 }, 300);
    /* Moonlight: three 4 MB blocks among its texture memory, box art loading */
    Expect("homebrew: 3 slots among 24, textures",  { 3, 24, true,  true,  0.10, 0.10, 0.10, 2000, 18, 0.30 }, 400);
    /* DuckStation: two slots of one object; every big region gives two
     * candidates, the emulated VRAM uploaded every frame */
    Expect("homebrew: 2 slots among 16, textures",  { 2, 16, true,  true,  0.10, 0.10, 0.20, 2000, 12, 0.30 }, 400);
    /* Minecraft with Vibrant Visuals (v0.7.9): 43 buffers of the slot size, a
     * deferred renderer's passes drawn every frame, TAA-style ping-pong
     * pairs, and the stream taking only ~2 in 5 presents */
    Expect("VV: 3 slots among 43, 60% missed",      { 3, 43, true,  true,  0.10, 0.60, 0.05, 3000, 0, 0.0, 28, 4 }, 900);
    Expect("VV: + 80% missed",                      { 3, 43, true,  true,  0.10, 0.80, 0.05, 6000, 0, 0.0, 28, 4 }, 3000);
    /* Maestro (v0.7.23, #70): 95 buffers of the slots' size, the slots
     * anywhere among them (past the first 64 too), the stream at ~27 fps */
    Expect("Maestro: 3 slots among 95",             { 3, 95, true,  true,  0.10, 0.50, 0.05, 6000, 20, 0.10, 40, 8 }, 900);
    /* Maestro's 720p and 1080p sets (v0.7.24): 3 slots, only 0 and 1 drawn
     * (no ping-pong pairs here: one that flips with the two slots changes
     * exactly as they do - no match, never a wrong one, as always-early) */
    Expect("Maestro: slots 0, 1 of 3 drawn",        { 3, 95, true,  true,  0.10, 0.10, 0.05, 6000, 20, 0.10, 40, 0, 2 }, 300);
    Expect("2 of 3 drawn, 60% missed",              { 3, 12, true,  true,  0.10, 0.60, 0.05, 6000, 0, 0.0, 4, 0, 2 }, 900);
    {
        uint32_t wrong = 0;
        for (uint32_t seed = 1; seed <= 100; ++seed) { bool w = false; Run({ 3, 12, true, true, 0.10, 0.10, 0.05, 3000, 0, 0.0, 4, 2, 2 }, seed, &w); wrong += w; }
        if (wrong) { std::printf("FAIL 2 of 3 + ping-pong in step: %u wrong match(es)\n", wrong); ++g_fail; }
        else { std::printf("ok   2 of 3 + ping-pong in step: never a wrong match\n"); }
    }
    /* a picture that never moves says nothing about which buffer is which */
    ExpectNoMatch("still picture",                  { 3, 6,  true,  true,  0.0,  0.0,  1.0,  2000 });
    /* and it stops sampling after MaxSamples even when nothing ever changes */
    {
        sm::Matcher m; m.Reset(3, 6);
        uint32_t sig[sm::MaxCand] = {};
        for (uint32_t n = 1; n <= sm::MaxSamples; ++n) { m.Add(n, n % 3, sig); }
        if (!m.GaveUp()) { std::printf("FAIL still picture: still sampling after %u samples\n", sm::MaxSamples); ++g_fail; }
        else { std::printf("ok   still picture: gives up after %u samples\n", sm::MaxSamples); }
    }
    /* Describe: what the log says when no match comes */
    {
        sm::Matcher m; m.Reset(3, 6);
        uint32_t sig[sm::MaxCand] = {};
        for (uint32_t n = 1; n <= 40; ++n) { sig[n % 3] = n; sig[5] = n; m.Add(n, n % 3, sig); }
        char b[320];
        m.Describe(b, sizeof(b));
        const bool ok = std::strstr(b, "slot 0: drawn in 13, not in 26, best c0 1000") != nullptr && std::strstr(b, "slot 2:") != nullptr;
        std::printf(ok ? "ok   describe: %s\n" : "FAIL describe: %s\n", b);
        if (!ok) { ++g_fail; }
    }
    /* the next slot drawn early EVERY time: every slot's buffer and the
     * next one change together - ambiguous, so no match rather than a wrong one */
    {
        uint32_t wrong = 0;
        for (uint32_t seed = 1; seed <= 200; ++seed) { bool w = false; Run({ 3, 6, true, true, 1.0, 0.0, 0.0, 2000 }, seed, &w); wrong += w; }
        if (wrong) { std::printf("FAIL always-early: %u wrong match(es)\n", wrong); ++g_fail; }
        else { std::printf("ok   always-early: never a wrong match\n"); }
    }
    /* StillGuess: the swapchain's slots hold the same still picture */
    {
        const uint32_t sigs[]  = { 7, 9, 5, 5, 4, 4, 3, 8 };
        const bool varied[]    = { 1, 1, 1, 1, 0, 0, 1, 1 };
        uint8_t out[sm::MaxSlots] = {};
        /* one object, two slots: pairs (0,1) (2,3) (4,5) (6,7) - (2,3) matches, (4,5) is a cleared buffer */
        const bool g1 = sm::StillGuess(sigs, varied, 8, 2, true, out) && out[0] == 2 && out[1] == 3;
        /* one object per slot, three slots: no three equal varied signatures */
        const bool g2 = !sm::StillGuess(sigs, varied, 8, 3, false, out);
        const uint32_t sigs3[] = { 1, 6, 2, 6, 6, 9 };
        const bool varied3[]   = { 1, 1, 1, 1, 1, 1 };
        const bool g3 = sm::StillGuess(sigs3, varied3, 6, 3, false, out) && out[0] == 1 && out[1] == 3 && out[2] == 4;
        /* grouped sets never straddle two regions */
        const uint32_t sigs4[] = { 1, 2, 2, 3 };
        const bool g4 = !sm::StillGuess(sigs4, varied3, 4, 2, true, out);
        if (g1 && g2 && g3 && g4) { std::printf("ok   still-picture guess: equal slots, cleared buffers skipped\n"); }
        else { std::printf("FAIL still-picture guess: %d %d %d %d\n", g1, g2, g3, g4); ++g_fail; }
    }
    std::printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail ? 1 : 0;
}
