/*
 * Research probe 1 for capture from the display's own scanout address (no
 * debugger, no copy): off unless sdmc:/config/switch-frame-tap/probe-dc.txt
 * exists. Read only - registers, nothing written, nothing pinned.
 *
 * The idea is libglass's (github.com/Dimasick-git/libryazhahand-deko,
 * libglass/source/glass_capture.cpp, GPL-2.0-only, Dimasick-git / RCU;
 * pointed out by Souldbminer): the display controller's window registers say
 * which buffer is on screen, as an address in the display's SMMU space; the
 * VIC sits in the same space, so the game's buffer pinned in our VIC channel
 * gets the same address - and the VIC can read it where it is.
 *
 * This probe answers, on our console and the users': does the NPDM map of
 * the DC (0x54200000, 0x54240000) and CAR (0x60006000) registers load; is the
 * DC's address space the VIC's (MC ASID registers, read through exosphere's
 * ReadWriteRegister with mask 0); which window holds the game while it
 * streams (size, format, block height, pitch, depth), and how its armed
 * address moves (one per swapchain buffer). A DC's registers are read only
 * while its clock is on and it is out of reset - a gated DC hangs the bus.
 *
 * When: the first 3 streams of a boot, 10 s after each starts - one window
 * dump, then 1 s of the scene addresses every 2 ms (distinct values and how
 * often each came), then the dump again. From the heartbeat thread.
 *
 * Probe 2 (the word "pin" in probe-dc.txt): after the first dump, the stream
 * thread opens each of the game's swapchain buffers by its nvmap id, pins it
 * in our VIC channel, logs the device address it got next to the DC's, and
 * lets go at once - unmapped and freed in the same pass, about a millisecond
 * (DcPinProbe, applet_mitm_nv.cpp). The same address as a window's says the
 * VIC can read the buffer the display shows, where it is. Holding such a
 * reference past the game's exit hung its relaunch once (M86b, Run L); this
 * holds none.
 */
#include <stratosphere.hpp>
#include <atomic>
#include <cstdio>
#include <cstring>
#include "applet_mitm_log.hpp"
#include "applet_mitm_nv.hpp"
#include "applet_mitm_dcprobe.hpp"

#if SFT_DC_PROBE
namespace ams::mitm::applet {

    namespace {

        constinit bool g_checked = false, g_on = false, g_mapped = false;
        constinit volatile u32 *g_dc[2] = {};
        constinit volatile u32 *g_car = nullptr;
        constinit u32 g_runs = 0;
        constinit u64 g_stream_t0 = 0;
        constinit bool g_done_this_stream = false;
        constinit bool g_pin = false;
        constinit u64 g_win_addr[6] = {};       /* DC c window i at [c * 3 + i]: hi << 32 | armed, 0 off */
        constinit std::atomic<bool> g_pin_due{false};

        /* exosphere ReadWriteRegister (0xF0000002), mask 0: a read */
        bool ReadMc(u32 off, u32 *out) {
            svc::lp64::SecureMonitorArguments a = {};
            a.r[0] = 0xF0000002;
            a.r[1] = 0x70019000 + off;
            svc::CallSecureMonitor(std::addressof(a));
            if (a.r[0] != 0) { return false; }
            *out = static_cast<u32>(a.r[1]);
            return true;
        }

        volatile u32 *Map(u64 phys, u64 size) {
            svc::Address va = 0;
            svc::Size got = 0;
            const Result rc = svc::QueryMemoryMapping(std::addressof(va), std::addressof(got), phys, size);
            LogLine("dcprobe: map %08llx (%llu KB): rc=0x%x va=%llx size=%llx", static_cast<unsigned long long>(phys),
                    static_cast<unsigned long long>(size / 1024), rc.GetValue(), static_cast<unsigned long long>(va), static_cast<unsigned long long>(got));
            return R_SUCCEEDED(rc) && va != 0 && got >= size ? reinterpret_cast<volatile u32 *>(static_cast<uintptr_t>(va)) : nullptr;
        }

        /* CAR: CLK_OUT_ENB_L (word 4) and RST_DEVICES_L (word 1), DISP1 bit 27, DISP2 bit 26 */
        bool DcAwake(u32 c) {
            if (g_car == nullptr || g_dc[c] == nullptr) { return false; }
            const u32 bit = 1u << (c ? 26 : 27);
            return (g_car[4] & bit) != 0 && (g_car[1] & bit) == 0;
        }

        void Setup() {
            g_car = Map(0x60006000, 0x1000);
            g_dc[0] = Map(0x54200000, 0x40000);
            g_dc[1] = Map(0x54240000, 0x40000);
            g_mapped = g_car != nullptr && (g_dc[0] != nullptr || g_dc[1] != nullptr);
            u32 vic = 0, dca = 0, dcb = 0;
            const bool v = ReadMc(0x284, std::addressof(vic)), a = ReadMc(0x240, std::addressof(dca)), b = ReadMc(0x244, std::addressof(dcb));
            LogLine("dcprobe: MC ASID regs (smc): VIC %s0x%08x, DC %s0x%08x, DCB %s0x%08x - %s",
                    v ? "" : "(no) ", vic, a ? "" : "(no) ", dca, b ? "" : "(no) ", dcb,
                    v && a && (vic & 0x800000ff) == (dca & 0x800000ff) ? "the DC and the VIC share an address space" : "not the same space (or not readable)");
        }

        void DumpWindows(const char *when) {
            for (u32 c = 0; c < 2; ++c) {
                if (g_dc[c] == nullptr) { continue; }
                if (!DcAwake(c)) { LogLine("dcprobe %s: DC%u clock off or in reset - not read", when, c); continue; }
                volatile u32 *r = g_dc[c];
                const u32 mode = r[0x032], active = r[0x409], latch = r[0x41];
                LogLine("dcprobe %s: DC%u display command 0x%08x, active %ux%u, latch requests 0x%x", when, c, mode, active & 0x1fff, (active >> 16) & 0x1fff, latch);
                if ((mode & 0x60) == 0) { continue; }
                for (u32 i = 0; i < 3; ++i) {
                    const u32 ctl = 0xb80 + i * 0x200, buf = 0xbc0 + i * 0x200;
                    const u32 opt = r[ctl];
                    if ((opt & 0x40000000) == 0) { LogLine("   window %c: off", 'A' + i); continue; }
                    const u32 fmt = r[ctl + 3], pos = r[ctl + 4], ext = r[ctl + 5], pre = r[ctl + 6], pitch = r[ctl + 10] & 0xffff, depth = r[ctl + 0x16] & 255;
                    const u32 kind = r[buf + 11], lo = r[buf], armed = r[buf + 1], hi = r[buf + 13], ox = r[buf + 6] / 4, oy = r[buf + 8];
                    const u32 compr = r[buf + 0x2f] & 1, swap = r[ctl + 1];
                    g_win_addr[c * 3 + i] = (static_cast<u64>(hi) << 32) | armed;
                    LogLine("   window %c: options 0x%08x format %u, src %ux%u at %u,%u -> %ux%u at %u,%u, pitch %u, depth %u, kind 0x%x (%s, block 2^%u), addr %x_%08x armed %08x, compressed %u, byte swap %u",
                            'A' + i, opt, fmt, (pre & 0x7fff) / 4, (pre >> 16) & 0x1fff, ox, oy, ext & 0x1fff, (ext >> 16) & 0x1fff, pos & 0x1fff, (pos >> 16) & 0x1fff,
                            pitch, depth, kind, (kind & 3) == 2 ? "block linear" : (kind & 3) == 0 ? "pitch" : "tiled", (kind >> 4) & 7, hi, lo, armed, compr, swap);
                }
            }
        }

        /* 1 s of every window's armed address, 2 ms apart: the distinct
         * values (one per buffer it flips between) and how often each came */
        void SampleAddresses() {
            struct Seen { u32 addr; u32 n; };
            for (u32 c = 0; c < 2; ++c) {
                if (!DcAwake(c) || (g_dc[c][0x032] & 0x60) == 0) { continue; }
                for (u32 i = 0; i < 3; ++i) {
                    volatile u32 *r = g_dc[c];
                    const u32 ctl = 0xb80 + i * 0x200, buf = 0xbc0 + i * 0x200;
                    if ((r[ctl] & 0x40000000) == 0) { continue; }
                    Seen seen[8] = {};
                    u32 nseen = 0, changes = 0, last = 0, reads = 0;
                    const u64 t0 = armTicksToNs(armGetSystemTick());
                    while (armTicksToNs(armGetSystemTick()) - t0 < UINT64_C(1000000000)) {
                        if (!DcAwake(c)) { break; }
                        const u32 a = r[buf + 1];
                        ++reads;
                        if (a != last) { ++changes; last = a; }
                        u32 k = 0;
                        while (k < nseen && seen[k].addr != a) { ++k; }
                        if (k == nseen && nseen < 8) { seen[nseen++] = { a, 0 }; }
                        if (k < nseen) { ++seen[k].n; }
                        os::SleepThread(TimeSpan::FromMilliSeconds(2));
                    }
                    char line[256];
                    int len = std::snprintf(line, sizeof(line), "dcprobe: DC%u window %c armed address over 1 s: %u reads, %u changes, %u distinct:", c, 'A' + i, reads, changes, nseen);
                    for (u32 k = 0; k < nseen && len > 0 && static_cast<size_t>(len) < sizeof(line); ++k) {
                        len += std::snprintf(line + len, sizeof(line) - len, " %08x x%u", seen[k].addr, seen[k].n);
                    }
                    LogLine("%s", line);
                }
            }
        }

    }

    void DcProbeStep() {
        if (!g_checked) {
            g_checked = true;
            fs::DirectoryEntryType t;
            g_on = R_SUCCEEDED(fs::GetEntryType(std::addressof(t), "sdmc:/config/switch-frame-tap/probe-dc.txt"));
            if (!g_on) { return; }
            {
                char words[64] = {};
                fs::FileHandle f;
                if (R_SUCCEEDED(fs::OpenFile(std::addressof(f), "sdmc:/config/switch-frame-tap/probe-dc.txt", fs::OpenMode_Read))) {
                    size_t got = 0;
                    static_cast<void>(fs::ReadFile(std::addressof(got), f, 0, words, sizeof(words) - 1));
                    fs::CloseFile(f);
                }
                g_pin = std::strstr(words, "pin") != nullptr;
            }
            LogLine("dcprobe: on (probe-dc.txt) - display registers read only, 10 s into each of the first 3 streams%s",
                    g_pin ? "; probe 2: the game's buffers pinned in our VIC for a moment, their addresses next to the display's" : "");
            Setup();
        }
        if (!g_on || !g_mapped || g_runs >= 3) { return; }
        const bool streaming = g_streaming_now.load(std::memory_order_relaxed);
        const u64 now = armTicksToNs(armGetSystemTick());
        if (!streaming) { g_stream_t0 = 0; g_done_this_stream = false; return; }
        if (g_stream_t0 == 0) { g_stream_t0 = now; return; }
        if (g_done_this_stream || now - g_stream_t0 < UINT64_C(10000000000)) { return; }
        g_done_this_stream = true;
        ++g_runs;
        LogLine("dcprobe: stream %u - game %ux%u, %u slot(s), slot nvmap ids %u %u %u", g_runs, g_game_surface.width, g_game_surface.height, g_game_surface.num_slots,
                g_game_surface.slot_nvmap[0], g_game_surface.slot_nvmap[1], g_game_surface.slot_nvmap[2]);
        for (auto &a : g_win_addr) { a = 0; }
        DumpWindows("before");
        if (g_pin) { g_pin_due.store(true, std::memory_order_release); }
        SampleAddresses();
        DumpWindows("after");
    }

    bool DcPinDue() { return g_pin_due.exchange(false, std::memory_order_acq_rel); }
    u64 DcWindowAddress(u32 k) { return k < 6 ? g_win_addr[k] : 0; }

}
#else
namespace ams::mitm::applet { void DcProbeStep() { } bool DcPinDue() { return false; } u64 DcWindowAddress(u32) { return 0; } }
#endif
