/*
 * v0.7.14: the system overlays in the stream. Off unless config.ini has
 * overlays = 1 (the manager's toggle) or sdmc:/config/switch-frame-tap/
 * overlays.txt exists (test builds); beta.
 *
 * The stream copies the game's own frames, before the console composites
 * anything over them, and the composited screen cannot be read. So the
 * overlays come from their own processes, as the HOME menu's pictures do
 * from vi's:
 *   - overlayDisp (the volume bar, 010000000000100C) draws into a 7680 KB
 *     region: 2 x 1280x720 RGBA8, block-linear, 16-GOB blocks, premultiplied
 *     alpha (probe 1, logs/v0714-ovl1-run1/decoded). The bar sits in the
 *     top-left 448x128 - the first 224 KB of a buffer. It is read 5 times a
 *     second per buffer; when it changed it is copied, and shown for 2.5 s
 *     after its last change (the buffers keep the bar after it fades, so the
 *     content alone cannot say it is gone - probe 2).
 *   - the quick settings panel (hold HOME) is overlayDisp's too: x 816-1279,
 *     the full height, and its pixels clear when it closes (the probe, ovl4) -
 *     shown while they are there, looked at 20 times a second.
 *   - a full-screen one (the power menu: hold POWER) - the same, kept at
 *     half size (a whole buffer does not fit the area).
 *   - Tesla / Ultrahand (nx-ovlloader) draws 2 x 448x720 RGBA4444 (1344 KB,
 *     premultiplied). libultrahand overlays (Status Monitor's MangoHUD / Mini
 *     / FPS / Micro) ask for larger layers instead (1280x720, 832x1080 docked
 *     pixel-perfect, ...): those are found by region size and their leftmost
 *     448x720 is streamed (applet_mitm_teslageo.hpp). Its presents come
 *     through vi:m (wrapped while this is on); while it presents, the buffer
 *     it last queued is looked at 10 times a second (30 while its picture
 *     keeps changing - someone navigating it) and converted to RGBA8 when it
 *     changed; it is attached only then (attaching stalls it
 *     while a debug event waits; events are answered every 10 ms).
 * Both go into an area of the VIC's own output buffer that streaming does not
 * use (applet_mitm_nv.cpp lends it while the engines are up), double-
 * buffered, un-premultiplied: the VIC blends a slot over the game with
 * straight alpha whatever its factor fields say (the blend card, ovl2). The
 * VIC job adds them as slots 1 and 2 only while they show - with no overlay
 * on screen the job is the same as without this.
 * That area is uncached (the VIC reads it), and the CPU is slow there - ovl3b
 * spent 13% of a core hashing it. Reads, hashes and conversions happen in
 * cached memory (the upper 1 MB of the dmnt:cht bounce); only finished
 * pixels are copied in. overlayDisp has no "frame done" signal: a read that
 * overlapped its drawing gave a torn notification (ovl3b, a dotted icon over
 * the previous picture), so a picture is taken only when a second read 5 ms
 * after the first agrees (reads right after each other can both land in the
 * middle of its drawing - ovl7).
 * No floats are formatted (a stratosphere module has no newlib heap).
 */
#include <stratosphere.hpp>
#include <cstdio>
#include <cstring>
#include "applet_mitm_log.hpp"
#include "applet_mitm_dmdbg.hpp"
#include "applet_mitm_uibinder.hpp"
#include "applet_mitm_ovlprobe.hpp"
#include "applet_mitm_overlay.hpp"
#include "applet_mitm_teslageo.hpp"
#include "applet_mitm_ovlflip.hpp"
#include "applet_mitm_ovlhalf.hpp"
#include "vic40_config.hpp"

namespace ams::mitm::applet {

    constinit std::atomic<bool> g_ovl_vi_mitm{false};
    constinit std::atomic<u32> g_tesla_txns{0}, g_tesla_presents{0};

    namespace {

        constexpr const char *OverlaysFile = "sdmc:/config/switch-frame-tap/overlays.txt";
        constexpr const char *ProbeFile    = "sdmc:/config/switch-frame-tap/probe-ovl.txt";
        constexpr u64 OverlayDispProgramId = UINT64_C(0x010000000000100C);

        constinit bool g_armed = false;
        constinit std::atomic<bool> g_calibrated{false};

        /* Tesla's presents, from its binder (the vi:m wrap) */
        constinit std::atomic<u64> g_tesla_present_tick{0};
        /* v0.7.27 (#79): how long its last present stays in the stream - 1.5x
         * the gap before it, at least TeslaHoldNs: Status Monitor's Mini and
         * Micro present about once a second and blinked out after 0.3 s; a
         * menu that draws every frame still leaves the stream 0.3 s after it
         * stops */
        constinit std::atomic<u64> g_tesla_hold_ns{0};
        constinit std::atomic<u32> g_tesla_slot{0};
        constinit std::atomic<u32> g_tesla_buffers_gen{0};   /* setPreallocatedBuffer: new buffers */
        constinit u32 g_tesla_logged[16] = {};

        /* the area the engines lend */
        constinit os::SdkMutex g_area_lock;
        constinit u8 *g_area = nullptr;
        constinit u8 *g_cached = nullptr;
        constinit std::atomic<u32> g_area_dev{0};
        constinit std::atomic<bool> g_area_up{false};

        /* its layout. Block-linear rows of 128 (16 GOBs of 8 rows), 8 KB per
         * 64-byte-wide GOB column of a block row */
        constexpr size_t BlockBytes = 0x2000;
        constexpr u32 BarW = 448, BarH = 128;                   /* 28 GOB columns, one block row */
        constexpr size_t BarBytes = 28 * BlockBytes;            /* 224 KB: the start of an overlayDisp buffer */
        constexpr u32 TeslaW = 448, TeslaH = 720;
        constexpr size_t TeslaSrcRow = 14 * BlockBytes;         /* a block row of its RGBA4444 (112 KB) */
        constexpr size_t TeslaSrcBuf = 6 * TeslaSrcRow;         /* one buffer, 768 rows (672 KB) */
        constexpr size_t TeslaRegion = 2 * TeslaSrcBuf;         /* 1344 KB */
        constexpr size_t TeslaDstRow = 28 * BlockBytes;         /* the same rows in RGBA8 (224 KB) */
        /* v0.7.24 (#116, P-D-Ace): a wide, short layer (Status Monitor's Micro
         * mode) streams its top 128-row band at full width, up to 1920 px:
         * 60 RGBA4444 GOB columns in, 120 RGBA8 columns out */
        constexpr u32 TeslaWideMaxCols = 60;
        constexpr u32 TeslaWideH = 128;
        constexpr size_t TeslaWideMaxSrc = TeslaWideMaxCols * BlockBytes;         /* 480 KB */
        constexpr size_t TeslaWideMaxDst = (2 * TeslaWideMaxCols) * BlockBytes;   /* 960 KB */
        /* the quick settings panel: x 816-1279 (GOB columns 51-79), all six
         * block rows of an overlayDisp buffer */
        constexpr u32 QsX = 816, QsW = 464, QsH = 720, QsCol0 = 51, QsCols = 29;
        constexpr size_t QsRow = QsCols * BlockBytes;           /* 232 KB */
        /* Tesla and the quick settings panel share two "big" buffers - they
         * rarely show together, and when they do the panel wins */
        constexpr size_t BigBuf = 6 * QsRow;                    /* 1392 KB; Tesla uses 1344 of it */
        constexpr size_t OffBar[2]   = { 0, BarBytes };
        constexpr size_t OffBig[2]   = { 2 * BarBytes, 2 * BarBytes + BigBuf };
        constexpr size_t AreaNeeded  = 2 * BarBytes + 2 * BigBuf;
        /* a full-screen overlay (the power menu) at half size: 640x360, 40
         * GOB columns x 3 block rows (384) */
        constexpr u32 FsW = 640, FsH = 360, FsCols = 40;
        constexpr size_t FsBuf = 3 * FsCols * BlockBytes;       /* 960 KB */
        constexpr size_t OdRow = 80 * BlockBytes;               /* one 128-row block row of overlayDisp (640 KB) */
        static_assert(FsBuf <= BigBuf);
        static_assert(TeslaWideMaxSrc <= TeslaSrcBuf, "a wide Tesla band fits CachedTeslaIn");
        static_assert(TeslaWideMaxDst <= BigBuf, "a wide Tesla band fits a big buffer");
        static_assert((TeslaWideMaxCols + 13) / 14 <= 6, "a wide band's 14-column chunks fit g_tesla_held");
        static_assert(AreaNeeded <= 0x330000, "the overlays must fit the VIC output buffer past the self-tests' 64 KB");
        /* the cached working memory: the bar's corner, one of Tesla's buffers
         * (or a row of the panel), a block row converted, the conversion's
         * tables */
        constexpr size_t CachedBar      = 0;
        constexpr size_t CachedTeslaIn  = BarBytes;
        constexpr size_t CachedTeslaOut = CachedTeslaIn + TeslaSrcBuf;
        constexpr size_t CachedLutRg    = CachedTeslaOut + TeslaDstRow;   /* u16[16][256]: r,g for an alpha and a first byte */
        constexpr size_t CachedLutB     = CachedLutRg + 16 * 256 * 2;     /* u8[16][16]: b for an alpha */
        constexpr size_t CachedNeeded   = CachedLutB + 256;
        static_assert(CachedNeeded <= 0x140000 && QsRow <= TeslaSrcBuf && OdRow <= TeslaSrcBuf && BlockBytes <= TeslaDstRow);

        constexpr u64 OdBufBytes = UINT64_C(1280) * 768 * 4;     /* one overlayDisp buffer */
        constexpr u64 OdRegionBytes = 2 * OdBufBytes;            /* 7680 KB */

        /* the game on screen presents upside down (flip-V) and the VIC job
         * flips its output: the overlays are stored upside down for it
         * (applet_mitm_ovlflip.hpp). g_flip_want: the stream's word, from each
         * frame; g_flip: what the overlay thread writes now */
        constinit std::atomic<bool> g_flip_want{false};
        constinit bool g_flip = false;
        u32 FlipBit() { return g_flip ? 4u : 0u; }

        /* what the VIC side reads: bit 0 the buffer, bit 1 set once it holds
         * pixels, bit 2 they are upside down */
        constinit std::atomic<u32> g_bar_pub{0};
        constinit std::atomic<u64> g_bar_change_tick{0};
        constinit std::atomic<u32> g_tesla_pub{0};
        /* the size of what each of our two Tesla buffers holds (w x h) and
         * where the VIC draws it (dw x dh): 448x720 1:1, or a wide band */
        struct TeslaDim { u32 w, h, dw, dh; };
        constinit TeslaDim g_tesla_dim[2] = {
            { TeslaW, TeslaH, TeslaW, TeslaH },
            { TeslaW, TeslaH, TeslaW, TeslaH },
        };
        constinit std::atomic<u32> g_qs_pub{0};
        constinit std::atomic<bool> g_qs_active{false};
        constinit std::atomic<u32> g_fs_pub{0};
        constinit std::atomic<bool> g_fs_active{false};
        constexpr u64 BarHoldNs   = UINT64_C(2500000000);        /* shown this long after its last change */
        constexpr u64 TeslaHoldNs = UINT64_C(300000000);         /* shown while it presented this recently */
        constexpr u64 TeslaHoldMaxNs = UINT64_C(1500000000);     /* ... or up to this for a slow one (#79) */
        u64 TeslaHold() { const u64 h = g_tesla_hold_ns.load(std::memory_order_relaxed); return h > TeslaHoldNs ? h : TeslaHoldNs; }

        alignas(os::ThreadStackAlignment) constinit u8 g_ovl_stack[8_KB];
        constinit os::ThreadType g_ovl_thread;

        /* un-premultiplying: c * 255 / a as (c * g_inv[a]) >> 16 */
        constinit u32 g_inv[256] = {};
        /* byte offsets inside a GOB: RGBA4444 pixel x (0-31) of row y, RGBA8 pixel x (0-15) */
        constinit u16 g_src_off[8][32] = {}, g_dst_off[8][16] = {};

        u32 GobOffset(u32 xb, u32 y) { return (xb / 32) * 256 + (y / 2) * 64 + ((xb % 32) / 16) * 32 + (y % 2) * 16 + (xb % 16); }
        u64 AgoNs(u64 tick) { return tick == 0 ? UINT64_MAX : armTicksToNs(armGetSystemTick() - tick); }
        u64 NowNs() { return armTicksToNs(armGetSystemTick()); }
        bool FileThere(const char *path) {
            fs::DirectoryEntryType t;
            return R_SUCCEEDED(fs::GetEntryType(std::addressof(t), path));
        }
        u64 PidOf(u64 program_id) {
            os::ProcessId pid{0};
            if (R_FAILED(::ams::pm::dmnt::GetProcessId(std::addressof(pid), ncm::ProgramId{program_id}))) { return 0; }
            return pid.value;
        }
        u32 Fnv(const u8 *p, size_t n) {
            u32 h = 2166136261u;
            for (size_t i = 0; i < n; i += 4) { h = (h ^ (p[i] | (p[i + 1] << 8) | (p[i + 2] << 16) | (static_cast<u32>(p[i + 3]) << 24))) * 16777619u; }
            return h;
        }
        bool IsAllZero(const u8 *p, size_t n) {
            for (size_t i = 0; i + 4 <= n; i += 4) {
                u32 w = 0;
                std::memcpy(std::addressof(w), p + i, sizeof(w));
                if (w != 0) { return false; }
            }
            return true;
        }

        /* an attached overlay process */
        struct Proc {
            svc::Handle h = svc::InvalidHandle;
            u64 base = 0;
            u64 retry_at = 0;
            const char *name = "";
        };
        constinit Proc g_od, g_tesla;

        void Detach(Proc &p, const char *why) {
            if (p.h != svc::InvalidHandle) {
                svc::CloseHandle(p.h);
                LogLine("overlays: %s detached (%s)", p.name, why);
            }
            p.h = svc::InvalidHandle;
            p.base = 0;
        }
        /* a debug event (a thread starting or ending) stops the whole process
         * until it is answered */
        void Pump(Proc &p) {
            if (p.h == svc::InvalidHandle) { return; }
            s32 idx = 0;
            if (R_SUCCEEDED(svc::WaitSynchronization(std::addressof(idx), std::addressof(p.h), 1, 0))) {
                u32 n = 0;
                static_cast<void>(DbgResume(p.h, std::addressof(n)));
            }
        }
        /* the device-shared region of exactly `size` bytes (log: say what there is) */
        u64 FindRegion(svc::Handle h, u64 size, const char *log = nullptr) {
            u64 addr = 0;
            for (u32 guard = 0; guard < 4096; ++guard) {
                svc::MemoryInfo mi = {};
                svc::PageInfo pi = {};
                if (!DbgQuery(h, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { break; }
                const bool dev = (static_cast<u32>(mi.attribute) & svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count != 0;
                if (dev && log != nullptr) {
                    LogLine("overlays: %s device-shared %010llx %llu KB state 0x%x perm %u dev %u", log, static_cast<unsigned long long>(mi.base_address),
                            static_cast<unsigned long long>(mi.size / 1024), static_cast<u32>(mi.state), static_cast<u32>(mi.permission), mi.device_count);
                }
                if (dev && mi.size == size && (mi.permission & svc::MemoryPermission_Read) != 0 && log == nullptr) { return mi.base_address; }
                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { break; }
                addr = next;
            }
            return 0;
        }
        /* Tesla / Ultrahand layers come in several sizes (teslageo): the
         * device-shared region whose size matches a known geometry. Returns
         * the table index, or -1. */
        int FindTeslaEntry(svc::Handle h, u64 *out_base) {
            u64 addr = 0;
            for (u32 guard = 0; guard < 4096; ++guard) {
                svc::MemoryInfo mi = {};
                svc::PageInfo pi = {};
                if (!DbgQuery(h, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { break; }
                const bool dev = (static_cast<u32>(mi.attribute) & svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count != 0;
                if (dev && (mi.permission & svc::MemoryPermission_Read) != 0) {
                    const int e = teslageo::FindFirst(mi.size);
                    if (e >= 0) {
                        if (out_base != nullptr) { *out_base = mi.base_address; }
                        return e;
                    }
                }
                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { break; }
                addr = next;
            }
            return -1;
        }
        /* keep: stay attached without the region (Tesla makes its buffers as it
         * opens - ovl3d found none 0.3 s in, detached and waited 5 s, and a
         * menu opened and closed within that never showed) */
        bool Attach(Proc &p, u64 program, u64 region, bool keep = false) {
            if (p.h != svc::InvalidHandle) { return true; }
            if (NowNs() < p.retry_at) { return false; }
            p.retry_at = NowNs() + UINT64_C(5000000000);
            const u64 pid = PidOf(program);
            if (pid == 0) { return false; }
            svc::Handle h = svc::InvalidHandle;
            if (const Result rc = svc::DebugActiveProcess(std::addressof(h), pid); R_FAILED(rc)) {
                LogLine("overlays: %s (pid %llu) - DebugActiveProcess rc=0x%x", p.name, static_cast<unsigned long long>(pid), rc.GetValue());
                return false;
            }
            u32 nev = 0;
            static_cast<void>(DbgResume(h, std::addressof(nev)));
            p.h = h;
            p.base = FindRegion(h, region);
            if (p.base == 0) {
                LogLine("overlays: %s (pid %llu) - no %llu KB region yet", p.name, static_cast<unsigned long long>(pid), static_cast<unsigned long long>(region / 1024));
                if (keep) { return true; }
                Detach(p, "no frame buffers");
                return false;
            }
            LogLine("overlays: %s attached (pid %llu), frame buffers at %010llx", p.name, static_cast<unsigned long long>(pid), static_cast<unsigned long long>(p.base));
            return true;
        }

        /* premultiplied RGBA8 -> straight, in place; true if any pixel shows */
        bool Unpremultiply(u8 *p, size_t n) {
            bool any = false;
            for (size_t i = 0; i < n; i += 4) {
                const u32 a = p[i + 3];
                if (a == 0) { p[i] = p[i + 1] = p[i + 2] = 0; continue; }
                any = true;
                if (a == 255) { continue; }
                for (u32 c = 0; c < 3; ++c) {
                    const u32 v = (p[i + c] * g_inv[a]) >> 16;
                    p[i + c] = static_cast<u8>(v > 255 ? 255 : v);
                }
            }
            return any;
        }

        /* `cols` (1-14) GOB columns of one 128-row block row of Tesla:
         * RGBA4444 (r in the low nibble of the first byte ... a in the high
         * nibble of the second, premultiplied) -> straight RGBA8 (2 * cols GOB
         * columns, which fit CachedTeslaOut) */
        void ConvertTeslaCols(const u8 *src, u8 *dst, u32 cols) {
            const u16 *lut_rg = reinterpret_cast<const u16 *>(g_cached + CachedLutRg);
            const u8 *lut_b = g_cached + CachedLutB;
            for (u32 gx = 0; gx < cols; ++gx) {
                for (u32 gy = 0; gy < 16; ++gy) {
                    const u8 *sg = src + gx * BlockBytes + gy * 512;
                    u8 *dg0 = dst + (2 * gx) * BlockBytes + gy * 512;
                    u8 *dg1 = dg0 + BlockBytes;
                    for (u32 y = 0; y < 8; ++y) {
                        for (u32 x = 0; x < 32; ++x) {
                            const u8 *s = sg + g_src_off[y][x];
                            const u32 a4 = s[1] >> 4;
                            /* the tables hold c * 255 / a for every 4-bit pair
                             * (ovl4 worked it out per pixel: ~2 ms a strip) */
                            const u32 px = a4 == 0 ? 0u : (lut_rg[a4 * 256 + s[0]] | (static_cast<u32>(lut_b[a4 * 16 + (s[1] & 15)]) << 16) | ((a4 * 17) << 24));
                            *reinterpret_cast<u32 *>((x < 16 ? dg0 : dg1) + g_dst_off[y][x & 15]) = px;
                        }
                    }
                }
            }
        }

        /* counters for the minute's log line */
        constinit u32 g_bar_copies = 0, g_tesla_frames = 0;
        constinit u64 g_work_ns = 0;

        constexpr u64 SettleMs = 5;   /* see Panel */

        /* the volume bar: one buffer's corner a tick (they alternate). When it
         * differs from the last look it is read again SettleMs later: two
         * reads that agree are a finished picture (not one being drawn) -
         * copied in */
        bool FullScreenShows(u64 buf);
        constinit u32 g_bar_hash[2] = {}, g_bar_turn = 0;
        constinit bool g_bar_seen[2] = {};
        void StepBar() {
            if (g_od.h == svc::InvalidHandle) {
                if (!Attach(g_od, OverlayDispProgramId, OdRegionBytes)) { return; }
                g_bar_seen[0] = g_bar_seen[1] = false;
            }
            const u32 b = (g_bar_turn++) & 1;
            u8 *r0 = g_cached + CachedBar;
            const u64 va = g_od.base + b * OdBufBytes;
            if (!DbgRead(g_od.h, r0, va, BarBytes)) { Detach(g_od, "read failed"); return; }
            const u32 h = Fnv(r0, BarBytes);
            if (!g_bar_seen[b]) { g_bar_seen[b] = true; g_bar_hash[b] = h; return; }   /* the first look is not a change */
            if (h == g_bar_hash[b]) { return; }
            const u32 pub = g_bar_pub.load(std::memory_order_relaxed);
            Pump(g_od);
            os::SleepThread(TimeSpan::FromMilliSeconds(SettleMs));
            if (!DbgRead(g_od.h, r0, va, BarBytes)) { Detach(g_od, "read failed"); return; }
            if (Fnv(r0, BarBytes) != h) {
                /* being drawn: it still changes, so what shows stays up */
                if ((pub & 2) && !FullScreenShows(va)) { g_bar_change_tick.store(armGetSystemTick(), std::memory_order_relaxed); }
                return;
            }
            /* the power menu dims this corner as well: that is not the volume
             * bar (it stood there as a dark box for 2.5 s after each fade) */
            if (FullScreenShows(va)) { g_bar_change_tick.store(0, std::memory_order_relaxed); return; }
            g_bar_hash[b] = h;
            const bool any = Unpremultiply(r0, BarBytes);
            const u32 di = (pub & 2) ? ((pub & 1) ^ 1) : 0;    /* never the buffer being shown */
            if (g_flip) { ovlflip::FlipBlocks(r0, BarBytes); }
            std::memcpy(g_area + OffBar[di], r0, BarBytes);
            armDCacheFlush(g_area + OffBar[di], BarBytes);
            g_bar_change_tick.store(any ? armGetSystemTick() : 0, std::memory_order_relaxed);
            g_bar_pub.store(di | (any ? 2u : 0u) | FlipBit(), std::memory_order_release);
            ++g_bar_copies;
        }

        bool BlockShows(u64 buf, u32 brow, u32 col);
        /* does this overlayDisp buffer hold a full-screen overlay (the power
         * menu, or it fading in or out)? It dims everything, the volume bar's
         * corner and the quick settings' strip too */
        bool FullScreenShows(u64 buf) { return BlockShows(buf, 2, 10) && BlockShows(buf, 2, 40); }

        /* is anything drawn in this 8 KB block (a GOB column of a 128-row
         * block row)? */
        bool BlockShows(u64 buf, u32 brow, u32 col) {
            u8 *p = g_cached + CachedTeslaOut;
            if (!DbgRead(g_od.h, p, buf + (brow * 80 + col) * BlockBytes, BlockBytes)) { return false; }
            for (u32 i = 3; i < BlockBytes; i += 4) { if (p[i] != 0) { return true; } }
            return false;
        }

        /* a full-screen overlay - the power menu (hold POWER) dims the whole
         * screen and puts a dialog in the middle; ovl5 showed only the quick
         * settings' strip of it. A whole buffer is 3.75 MB and the overlays'
         * area 3.25 MB, so it is kept at half size: each 2x2 averaged
         * (premultiplied, then made straight), and the VIC scales it back up -
         * soft, but all of it. R: the 128-row block row of the input */
        void HalveRow(const u8 *in, u32 R, u8 *dst) {
            static_assert(ovlhalf::W == FsW && ovlhalf::H == FsH && ovlhalf::Cols == FsCols);
            ovlhalf::HalveRow(in, R, dst, g_flip, g_inv);
        }

        /* a quick check of a read: four 64-bit lanes, so the multiplies
         * overlap (the panels hash 1.4-3.75 MB a look) */
        u64 Hash64(const u8 *p, size_t n) {
            const u64 *w = reinterpret_cast<const u64 *>(p);
            constexpr u64 K = UINT64_C(0x9E3779B97F4A7C15);
            u64 a = 1, b = 2, c = 3, d = 4;
            for (size_t i = 0; i + 4 <= n / 8; i += 4) {
                a = (a ^ w[i]) * K;
                b = (b ^ w[i + 1]) * K;
                c = (c ^ w[i + 2]) * K;
                d = (d ^ w[i + 3]) * K;
            }
            return a ^ ((b << 16) | (b >> 48)) ^ ((c << 32) | (c >> 32)) ^ ((d << 48) | (d >> 16));
        }

        /* SettleMs: how long a picture must stay put before it is taken.
         * overlayDisp has no "frame done" signal, and a strip it is drawing
         * can read the same twice in a row: ovl7 read each strip again at
         * once (0.1 ms later) and showed dashed text and coloured streaks;
         * ovl6, whose second read came ~5 ms after the first, showed none */

        /* a panel of overlayDisp's that fills one of the big buffers: the
         * quick settings (x 816-1279, copied as is) or a full-screen one (the
         * power menu, halved). It redraws all the time (a highlight pulses).
         * 20 looks a second, each reading the whole panel from one of
         * overlayDisp's buffers (1.4 MB, or 3.75 MB for the full screen -
         * reads run at ~1.7 GB/s, the ovl2 probe) and hashing it by 128-row
         * strips. A strip that differs from what shows means a new picture or
         * one being drawn: it is read again SettleMs later, and taken only if
         * it still reads the same and has no holes (ovlhalf::Finished). The
         * strips that changed are taken together or not at all: all were read
         * before the first is read again, so they are of one moment (the
         * highlight's frame lies across two of them in the quick settings: its
         * upper and lower edge pulsed and moved apart). Only after
         * TogetherTries looks in a row without a quiet moment, and for the
         * first picture, each strip on its own. If something moved and
         * nothing was shown, the other buffer is tried: the one being drawn is
         * not the one on screen. */
        constexpr u32 ProbeCol = 28;                 /* x 448-463: the left edge of the power menu's dialog */
        constexpr u32 TogetherTries = 10;
        struct Panel {
            const char *name;
            u32 col0, cols;                          /* GOB columns of an overlayDisp buffer */
            bool half;                               /* the full screen at half size */
            std::atomic<u32> *pub;
            std::atomic<bool> *active;
            u32 turn;                                /* the overlayDisp buffer looked at next */
            u64 held[2][6];                          /* per buffer of ours: each strip's hash, 0 = none */
            u32 copies, torn;
            /* v0.7.25 (#127): each overlayDisp buffer's strips when last looked
             * at. A buffer that has not changed since is an older picture (the
             * one not being drawn) - copying it each other look flipped the
             * stream between it and the new one: the quick settings flickered */
            u64 seen[2][6];                          /* 0 = not known */
            u64 hot_ns[6], probe[2][6];              /* when each strip last changed; its block at ProbeCol */
            u32 missed, apart;                       /* looks in a row without all changed strips; pictures put together strip by strip */
            u32 holes[6], unfinished;                /* looks in a row that found the strip half drawn; all of them */
        };
        constinit Panel g_qs = { "the quick settings", QsCol0, QsCols, false, &g_qs_pub, &g_qs_active, 0, {}, 0, 0, {}, {}, {}, 0, 0, {}, 0 };
        constinit Panel g_fs = { "a full-screen one (the power menu?)", 0, 80, true, &g_fs_pub, &g_fs_active, 0, {}, 0, 0, {}, {}, {}, 0, 0, {}, 0 };

        void PanelReset(Panel &p) {
            p.pub->store(0, std::memory_order_relaxed);
            std::memset(p.held, 0, sizeof(p.held));
            std::memset(p.seen, 0, sizeof(p.seen));
            std::memset(p.holes, 0, sizeof(p.holes));
            std::memset(p.probe, 0, sizeof(p.probe));
            p.missed = 0;
        }

        enum class Look { Same, Copied, Moving, Failed };

        /* overlayDisp's buffer b: is there a new picture, and has it settled? */
        Look PanelTry(Panel &p, u32 b) {
            const u64 buf = g_od.base + b * OdBufBytes;
            u8 *in = g_cached + CachedTeslaIn;
            const size_t row_bytes = p.cols * BlockBytes;
            const u32 pub = p.pub->load(std::memory_order_relaxed);
            const bool shown = (pub & 2) != 0;
            const u32 si = pub & 1;
            const u32 di = shown ? (si ^ 1) : 0;
            u8 *dst = g_area + OffBig[di];
            bool moved = false, fresh = false, news = false;
            u64 h1[6] = {}, t1[6] = {};              /* the strips with something new in them; 0 = none */
            u64 same[6] = {};                        /* those that read as what shows, and moved in the last second */
            bool differs = false;
            for (u32 r = 0; r < 6; ++r) {
                const u64 va = buf + (r * 80 + p.col0) * BlockBytes;
                /* the highlight is in one or two strips: of those that stood
                 * still for a second only the block at the dialog's left edge
                 * (the highlight's frame is there), and all of it now and then */
                if (p.half && shown && NowNs() - p.hot_ns[r] > UINT64_C(1000000000) && ((p.turn >> 1) & 7) != 0) {
                    if (!DbgRead(g_od.h, in, va + ProbeCol * BlockBytes, BlockBytes)) { return Look::Failed; }
                    const u64 h = Hash64(in, BlockBytes);
                    if (p.probe[b][r] == h) { continue; }
                    p.probe[b][r] = h;
                }
                if (!DbgRead(g_od.h, in, va, row_bytes)) { return Look::Failed; }
                const u64 t = NowNs(), h = Hash64(in, row_bytes);
                const bool old = p.seen[b][r] == h;
                p.seen[b][r] = h;
                /* it reads as what shows: the looks that found it half drawn no
                 * longer count (they added up over seconds of good ones, and
                 * every 20th was shown: a glitch each 2.3 s) */
                if (shown && p.held[si][r] == h) { p.holes[r] = 0; }
                /* what shows already - or, in this buffer, the older picture */
                if (p.held[shown ? si : di][r] == h) {
                    if (shown && t - p.hot_ns[r] < UINT64_C(1000000000)) { same[r] = h; }
                    continue;
                }
                differs = true;
                h1[r] = h;
                t1[r] = t;
                if (shown && old) { continue; }      /* taken along if another strip is new: this buffer is the newer one then */
                p.hot_ns[r] = t;
                news = true;
            }
            if (!differs) { p.missed = 0; }
            if (!news) { return Look::Same; }
            const bool together = shown && p.missed < TogetherTries;
            for (u32 r = 0; r < 6; ++r) {
                if (h1[r] == 0) { continue; }
                if (together && moved) { break; }
                const u64 va = buf + (r * 80 + p.col0) * BlockBytes, h = h1[r];
                if (const u64 age = NowNs() - t1[r]; age < SettleMs * UINT64_C(1000000)) {
                    Pump(g_od);
                    os::SleepThread(TimeSpan::FromNanoSeconds(static_cast<s64>(SettleMs * UINT64_C(1000000) - age)));
                }
                Pump(g_od);
                if (!DbgRead(g_od.h, in, va, row_bytes)) { return Look::Failed; }
                if (Hash64(in, row_bytes) != h) { p.seen[b][r] = 0; moved = true; continue; }
                /* it stood still, but in the middle of being drawn. After a
                 * second of nothing else it is taken as it is */
                if (!(p.half ? ovlhalf::Finished(in, r) : ovlhalf::PanelFinished(in, r, p.cols)) && ++p.holes[r] < 20) { p.seen[b][r] = 0; moved = true; ++p.unfinished; continue; }
                p.holes[r] = 0;
                if (shown && !fresh) {
                    /* the hidden buffer starts as a copy of what shows */
                    std::memcpy(dst, g_area + OffBig[si], p.half ? FsBuf : BigBuf);
                    std::memcpy(p.held[di], p.held[si], sizeof(p.held[di]));
                }
                fresh = true;
                if (p.half) { HalveRow(in, r, dst); }
                else {
                    static_cast<void>(Unpremultiply(in, row_bytes));
                    if (g_flip) { ovlflip::FlipBlocks(in, row_bytes); }
                    std::memcpy(dst + (g_flip ? 5 - r : r) * row_bytes, in, row_bytes);
                }
                p.held[di][r] = h;
            }
            /* a strip read before the drawing began and the next one after it:
             * the first still has to read as it did */
            for (u32 r = 0; together && !moved && r < 6; ++r) {
                if (same[r] == 0) { continue; }
                Pump(g_od);
                if (!DbgRead(g_od.h, in, buf + (r * 80 + p.col0) * BlockBytes, row_bytes)) { return Look::Failed; }
                moved = Hash64(in, row_bytes) != same[r];
            }
            if (moved) { ++p.torn; }
            if (together && moved) {
                /* not this one: the hidden buffer is copied anew the next time */
                for (u32 r = 0; r < 6; ++r) { if (h1[r] != 0) { p.seen[b][r] = 0; } }
                ++p.missed;
                return Look::Moving;
            }
            bool whole = fresh;
            for (u32 r = 0; r < 6; ++r) { whole = whole && p.held[di][r] != 0; }
            if (!whole) { return moved || fresh ? Look::Moving : Look::Same; }
            armDCacheFlush(dst, BigBuf);
            p.pub->store(di | 2u | FlipBit(), std::memory_order_release);
            if (shown && !together) { ++p.apart; }
            p.missed = 0;
            ++p.copies;
            return Look::Copied;
        }

        void PanelStep(Panel &p) {
            const u32 b = (p.turn++) & 1;
            if (PanelTry(p, b) == Look::Moving) { static_cast<void>(PanelTry(p, b ^ 1)); }
        }

        /* is the panel there? (the sample blocks of buffer turn & 1) */
        void PanelWatch(Panel &p, bool shows) {
            if (!shows) {
                if (p.active->load(std::memory_order_relaxed)) {
                    p.active->store(false, std::memory_order_relaxed);
                    p.pub->store(0, std::memory_order_relaxed);
                    LogLine("overlays: %s closed (this minute: %u pictures taken, %u looks caught it being drawn; %u strips half drawn, %u pictures strip by strip)", p.name, p.copies, p.torn, p.unfinished, p.apart);
                    p.unfinished = p.apart = 0;
                }
                return;
            }
            if (!p.active->load(std::memory_order_relaxed)) {
                PanelReset(p);
                p.active->store(true, std::memory_order_relaxed);
                g_tesla_pub.store(0, std::memory_order_relaxed);   /* it takes the big buffers */
                LogLine("overlays: %s opened", p.name);
            }
            PanelStep(p);
        }

        void StepPanels() {
            const u64 buf = g_od.base + (g_fs.turn & 1) * OdBufBytes;
            const bool fs = FullScreenShows(buf);
            PanelWatch(g_fs, fs);
            if (fs) {
                if (g_qs_active.load(std::memory_order_relaxed)) { PanelWatch(g_qs, false); }
                return;
            }
            const u64 qbuf = g_od.base + (g_qs.turn & 1) * OdBufBytes;
            /* the other buffer may still hold the power menu's last dimmed
             * picture: its right side was shown as the quick settings */
            PanelWatch(g_qs, BlockShows(qbuf, 2, 65) && !FullScreenShows(qbuf));
        }

        /* Tesla: while it presents, its last queued buffer 10 times a second */
        constinit u32 g_tesla_gen_seen = 0, g_tesla_hash = 0;
        constinit u64 g_tesla_next_ns = 0, g_tesla_busy_until = 0;
        constinit u32 g_tesla_misses = 0;
        /* geometry of Tesla's current buffers (teslageo): index into
         * kEntries, or -1 while unknown. Larger libultrahand layers stream
         * their leftmost 448x720. */
        constinit int g_tesla_geo = -1;
        constinit u32 g_tesla_empty = 0;   /* empty looks in a row while presenting */
        /* what each of our two Tesla buffers holds, strip by strip */
        constinit u32 g_tesla_held[2][6] = {};
        constinit bool g_tesla_held_valid[2] = {};
        constinit bool g_tesla_was_wide = false;   /* the last look streamed a wide band */
        constinit u32 g_tesla_rows = 0;
        void StepTesla() {
            const u64 age = AgoNs(g_tesla_present_tick.load(std::memory_order_relaxed));
            if (age > UINT64_C(2000000000)) {
                if (g_tesla.h != svc::InvalidHandle) { Detach(g_tesla, "it stopped presenting"); }
                g_tesla_pub.store(0, std::memory_order_relaxed);
                return;
            }
            if (age > TeslaHold()) { return; }
            if (g_qs_active.load(std::memory_order_relaxed) || g_fs_active.load(std::memory_order_relaxed)) { g_tesla_held_valid[0] = g_tesla_held_valid[1] = false; return; }   /* the panel has the buffers */
            const u64 now = NowNs();
            if (now < g_tesla_next_ns) { return; }
            /* 20 looks a second while the menu is moving (someone navigates
             * it, or Horizon OC's live numbers), 10 while it sits still */
            g_tesla_next_ns = now + (now < g_tesla_busy_until ? UINT64_C(50000000) : UINT64_C(100000000));
            const u32 gen = g_tesla_buffers_gen.load(std::memory_order_relaxed);
            if (g_tesla.h != svc::InvalidHandle && gen != g_tesla_gen_seen) { g_tesla.base = 0; g_tesla_geo = -1; g_tesla_empty = 0; g_tesla_held_valid[0] = g_tesla_held_valid[1] = false; g_tesla_was_wide = false; }   /* new buffers: find them again */
            g_tesla_gen_seen = gen;
            if (g_tesla.h == svc::InvalidHandle) {
                /* attach without demanding a region yet: the geometry (stock
                 * 1344 KB or a larger libultrahand layer) is discovered below */
                if (NowNs() < g_tesla.retry_at) { return; }
                g_tesla.retry_at = NowNs() + UINT64_C(5000000000);
                const u64 pid = PidOf(TeslaProgramId);
                if (pid == 0) { return; }
                svc::Handle h = svc::InvalidHandle;
                if (const Result rc = svc::DebugActiveProcess(std::addressof(h), pid); R_FAILED(rc)) {
                    LogLine("overlays: %s (pid %llu) - DebugActiveProcess rc=0x%x", g_tesla.name, static_cast<unsigned long long>(pid), rc.GetValue());
                    return;
                }
                u32 nev = 0;
                static_cast<void>(DbgResume(h, std::addressof(nev)));
                g_tesla.h = h;
                g_tesla.base = 0;
                g_tesla_geo = -1;
                LogLine("overlays: %s attached (pid %llu)", g_tesla.name, static_cast<unsigned long long>(pid));
            }
            if (g_tesla.base == 0 || g_tesla_geo < 0) {
                /* looked for again every look while it presents */
                u64 base = 0;
                const int e = FindTeslaEntry(g_tesla.h, std::addressof(base));
                if (e < 0) {
                    if (++g_tesla_misses == 10) {
                        LogLine("overlays: Tesla (no known frame-buffer region after 10 looks)");
                        static_cast<void>(FindRegion(g_tesla.h, TeslaRegion, "Tesla regions"));
                    }
                    return;
                }
                g_tesla.base = base;
                g_tesla_geo = e;
                g_tesla_empty = 0;
                const auto &ge = teslageo::kEntries[e];
                if (e == 0) {
                    LogLine("overlays: Tesla frame buffers at %010llx after %u look(s)", static_cast<unsigned long long>(g_tesla.base), g_tesla_misses);
                } else if (ge.cols >= 40 && ge.bands <= 4 && ge.cols <= TeslaWideMaxCols) {
                    LogLine("overlays: Tesla frame buffers %ux%u at %010llx - streaming their top %ux%u at full width", ge.w, ge.h, static_cast<unsigned long long>(g_tesla.base), ge.w, TeslaWideH);
                } else {
                    LogLine("overlays: Tesla frame buffers %ux%u at %010llx - streaming their leftmost 448x720 (the top band at full width when nothing is below it)", ge.w, ge.h, static_cast<unsigned long long>(g_tesla.base));
                }
                g_tesla_misses = 0;
                g_tesla_held_valid[0] = g_tesla_held_valid[1] = false;
            }
            const auto &geo = teslageo::kEntries[g_tesla_geo];
            const u64 geo_buf = teslageo::BufOf(geo);
            const u32 slot = g_tesla_slot.load(std::memory_order_relaxed) & 1;
            u8 *in = g_cached + CachedTeslaIn, *out = g_cached + CachedTeslaOut;
            /* v0.7.24 (#116, P-D-Ace): a wide, short layer (Micro: 1280x360,
             * 1920x480, 1920x240) streams its top 128-row band at full width.
             * A 1280x720 layer that draws only into that band (MangoHUD along
             * the top) does too; anything below it means the usual 448x720. */
            const bool fixed_wide = geo.cols >= 40 && geo.bands <= 4 && geo.cols <= TeslaWideMaxCols;
            const bool maybe_wide = geo.cols == 40 && geo.bands == 6;
            const size_t band_bytes = static_cast<size_t>(geo.cols) * BlockBytes;
            bool wide = false;
            if (fixed_wide || maybe_wide) {
                if (!DbgRead(g_tesla.h, in, g_tesla.base + teslageo::BandSrcOff(slot, geo_buf, geo.cols, 0), band_bytes)) { g_tesla.base = 0; g_tesla_geo = -1; return; }   /* its buffers went: find the new ones */
                wide = fixed_wide;
            }
            if (maybe_wide) {
                if (!IsAllZero(in + TeslaSrcRow, band_bytes - TeslaSrcRow)) {
                    /* something right of 448 px in the top band: wide, unless
                     * a lower band (its left 448 px) shows something too */
                    u32 first_nz = 0;
                    for (u32 r = 1; r < 6 && first_nz == 0; ++r) {
                        if (!DbgRead(g_tesla.h, out, g_tesla.base + teslageo::BandSrcOff(slot, geo_buf, geo.cols, r), teslageo::kBandBytes)) { g_tesla.base = 0; g_tesla_geo = -1; return; }
                        if (!IsAllZero(out, TeslaSrcRow)) { first_nz = r; }
                    }
                    if (first_nz == 0) {
                        wide = true;
                    } else {
                        for (u32 r = 1; r < first_nz; ++r) { std::memset(in + r * TeslaSrcRow, 0, TeslaSrcRow); }
                        std::memcpy(in + first_nz * TeslaSrcRow, out, TeslaSrcRow);
                        for (u32 r = first_nz + 1; r < 6; ++r) {
                            if (!DbgRead(g_tesla.h, in + r * TeslaSrcRow, g_tesla.base + teslageo::BandSrcOff(slot, geo_buf, geo.cols, r), teslageo::kBandBytes)) { g_tesla.base = 0; g_tesla_geo = -1; return; }
                        }
                    }
                } else {
                    /* the top band's left 448 px are already in place */
                    for (u32 r = 1; r < 6; ++r) {
                        if (!DbgRead(g_tesla.h, in + r * TeslaSrcRow, g_tesla.base + teslageo::BandSrcOff(slot, geo_buf, geo.cols, r), teslageo::kBandBytes)) { g_tesla.base = 0; g_tesla_geo = -1; return; }
                    }
                }
            } else if (!fixed_wide) {
                /* the leftmost 448 px of each 128-row band, whatever the
                 * layer's width (bands are cols*8 KB apart); bands past the
                 * layer's height read as transparent */
                for (u32 r = 0; r < 6; ++r) {
                    if (r < geo.bands) {
                        if (!DbgRead(g_tesla.h, in + r * TeslaSrcRow, g_tesla.base + teslageo::BandSrcOff(slot, geo_buf, geo.cols, r), teslageo::kBandBytes)) { g_tesla.base = 0; g_tesla_geo = -1; return; }   /* its buffers went: find the new ones */
                    } else {
                        std::memset(in + r * TeslaSrcRow, 0, TeslaSrcRow);
                    }
                }
            }
            Pump(g_tesla);
            const bool mode_changed = wide != g_tesla_was_wide;
            if (mode_changed) {
                g_tesla_was_wide = wide;
                g_tesla_held_valid[0] = g_tesla_held_valid[1] = false;
            }
            /* a hash per 128-row strip (per 14-column chunk of a wide band):
             * Horizon OC's live numbers change every frame, but only in a strip
             * or two - ovl3f converted the whole picture each time (6-8 s of
             * CPU a minute). A menu sits still most of the time: convert only
             * when the picture changed. */
            const u32 nchunks = wide ? (geo.cols + 13) / 14 : 6;
            u32 rh[6] = {}, h = 2166136261u;
            for (u32 c = 0; c < nchunks; ++c) {
                const u32 nc = wide ? (geo.cols - c * 14 < 14 ? geo.cols - c * 14 : 14) : 14;
                const u8 *src = wide ? in + c * 14 * BlockBytes : in + c * TeslaSrcRow;
                rh[c] = Fnv(src, static_cast<size_t>(nc) * BlockBytes);
                h = (h ^ rh[c]) * 16777619u;
            }
            /* wrong stride on a region-size collision reads padding: all zero
             * while Tesla presents. After ~2 s try the alternate geometry with
             * the same region size (1280x720 <-> 1920x480 Micro). */
            if (IsAllZero(in, wide ? band_bytes : TeslaSrcBuf)) {
                if (++g_tesla_empty >= 20) {
                    const int nxt = teslageo::FindNext(teslageo::RegionOf(geo), g_tesla_geo);
                    if (nxt >= 0) {
                        g_tesla_geo = nxt;
                        g_tesla_empty = 0;
                        g_tesla_held_valid[0] = g_tesla_held_valid[1] = false;
                        const auto &ng = teslageo::kEntries[nxt];
                        LogLine("overlays: Tesla reads empty - trying %ux%u instead", ng.w, ng.h);
                        return;
                    }
                }
            } else { g_tesla_empty = 0; }
            const u32 pub = g_tesla_pub.load(std::memory_order_relaxed);
            if (!mode_changed && (pub & 2) && h == g_tesla_hash) { return; }
            g_tesla_busy_until = now + UINT64_C(1000000000);
            const u32 di = (pub & 2) ? ((pub & 1) ^ 1) : 0;
            u8 *dst = g_area + OffBig[di];
            for (u32 c = 0; c < nchunks; ++c) {
                if (g_tesla_held_valid[di] && g_tesla_held[di][c] == rh[c]) { continue; }   /* that buffer has this strip already */
                if (wide) {
                    /* one band, 2 * cols RGBA8 GOB columns side by side */
                    const u32 col0 = c * 14, nc = geo.cols - col0 < 14 ? geo.cols - col0 : 14;
                    ConvertTeslaCols(in + col0 * BlockBytes, out, nc);
                    const size_t off = static_cast<size_t>(2 * col0) * BlockBytes, len = static_cast<size_t>(2 * nc) * BlockBytes;
                    if (g_flip) { ovlflip::FlipBlocks(out, len); }
                    std::memcpy(dst + off, out, len);
                    armDCacheFlush(dst + off, len);
                } else {
                    ConvertTeslaCols(in + c * TeslaSrcRow, out, 14);
                    if (g_flip) { ovlflip::FlipBlocks(out, TeslaDstRow); }
                    u8 *to = dst + (g_flip ? 5 - c : c) * TeslaDstRow;
                    std::memcpy(to, out, TeslaDstRow);
                    armDCacheFlush(to, TeslaDstRow);
                }
                g_tesla_held[di][c] = rh[c];
                ++g_tesla_rows;
            }
            /* a wide band is drawn 1280 wide at the top (a 1920 one scaled to fit) */
            g_tesla_dim[di] = wide ? TeslaDim{ geo.w, TeslaWideH, 1280, geo.w > 1280 ? TeslaWideH * 1280 / geo.w : TeslaWideH }
                                   : TeslaDim{ TeslaW, TeslaH, TeslaW, TeslaH };
            g_tesla_held_valid[di] = true;
            g_tesla_hash = h;
            g_tesla_pub.store(di | 2u | FlipBit(), std::memory_order_release);
            ++g_tesla_frames;
        }

        void OverlayThread(void *) {
            for (u32 a = 1; a < 256; ++a) { g_inv[a] = (255u << 16) / a; }
            bool tables = false;
            for (u32 y = 0; y < 8; ++y) {
                for (u32 x = 0; x < 32; ++x) { g_src_off[y][x] = static_cast<u16>(GobOffset(x * 2, y)); }
                for (u32 x = 0; x < 16; ++x) { g_dst_off[y][x] = static_cast<u16>(GobOffset(x * 4, y)); }
            }
            g_od.name = "overlayDisp";
            g_tesla.name = "Tesla";
            u64 minute = NowNs() + UINT64_C(60000000000);
            for (u32 tick = 0;; ++tick) {
                os::SleepThread(TimeSpan::FromMilliSeconds(10));
                /* answer debug events every 10 ms */
                Pump(g_od);
                Pump(g_tesla);
                {
                    std::scoped_lock lk(g_area_lock);
                    if (!g_area_up.load(std::memory_order_relaxed) || !g_calibrated.load(std::memory_order_relaxed)) {
                        if (g_od.h != svc::InvalidHandle) { Detach(g_od, "not streaming"); }
                        if (g_tesla.h != svc::InvalidHandle) { Detach(g_tesla, "not streaming"); }
                        tables = false;
                        continue;
                    }
                    if (!tables) {
                        /* c * 255 / a for 4-bit c and a (the cached memory is new with each engine setup) */
                        u16 *rg = reinterpret_cast<u16 *>(g_cached + CachedLutRg);
                        u8 *bl = g_cached + CachedLutB;
                        for (u32 a4 = 1; a4 < 16; ++a4) {
                            auto un = [a4](u32 c4) -> u32 { const u32 v = c4 * 255 / a4; return v > 255 ? 255 : v; };
                            for (u32 v = 0; v < 256; ++v) { rg[a4 * 256 + v] = static_cast<u16>(un(v & 15) | (un(v >> 4) << 8)); }
                            for (u32 v = 0; v < 16; ++v) { bl[a4 * 16 + v] = static_cast<u8>(un(v)); }
                        }
                        tables = true;
                    }
                    const u64 t0 = NowNs();
                    if (const bool want = g_flip_want.load(std::memory_order_relaxed); want != g_flip) {
                        /* the other way up from here on: nothing we hold fits */
                        g_flip = want;
                        g_bar_pub.store(0, std::memory_order_relaxed);
                        g_tesla_pub.store(0, std::memory_order_relaxed);
                        g_tesla_held_valid[0] = g_tesla_held_valid[1] = false;
                        PanelReset(g_qs);
                        PanelReset(g_fs);
                        LogLine("overlays: stored %s now, as the game presents", want ? "upside down" : "the right way up");
                    }
                    if ((tick % 10) == 0) {
                        StepBar();
                    }
                    /* the panels: 20 looks a second to notice one; open, the
                     * quick settings 50 and the power menu as many as it takes */
                    if (((tick % 5) == 0 || ((tick % 2) == 0 && g_qs_active.load(std::memory_order_relaxed)) || g_fs_active.load(std::memory_order_relaxed)) && g_od.h != svc::InvalidHandle) { StepPanels(); }
                    StepTesla();   /* it keeps its own pace */
                    g_work_ns += NowNs() - t0;
                }
                if (NowNs() >= minute) {
                    minute = NowNs() + UINT64_C(60000000000);
                    if (g_bar_copies != 0 || g_tesla_frames != 0 || g_qs.copies != 0 || g_fs.copies != 0) {
                        LogLine("overlays: last minute - volume bar copied %u times, quick settings %u (%u looks caught it being drawn), full-screen %u (%u), Tesla %u frames (%u of their 128-row strips or 14-column chunks converted), %llu ms of work",
                                g_bar_copies, g_qs.copies, g_qs.torn, g_fs.copies, g_fs.torn, g_tesla_frames, g_tesla_rows, static_cast<unsigned long long>(g_work_ns / 1000000));
                    }
                    g_bar_copies = g_tesla_frames = g_tesla_rows = 0;
                    g_qs.copies = g_qs.torn = g_fs.copies = g_fs.torn = 0;
                    g_work_ns = 0;
                }
            }
        }

    }

    void OverlayArm(bool on) {
        g_armed = on || FileThere(OverlaysFile);
        const bool probe = SFT_OVL_PROBE && FileThere(ProbeFile);
        if (g_armed || probe) { g_ovl_vi_mitm.store(true, std::memory_order_relaxed); }
        if (g_armed) {
            LogLine("overlays: on (%s) - the volume bar, quick settings, power menu and Tesla/Ultrahand in the stream; Tesla's new vi:m sessions are wrapped (never captured)", on ? "config" : "overlays.txt");
            /* v0.7.23 (#79): Tesla shows in the stream through its vi:m session,
             * and only a session opened after ours is up passes through us - one
             * from before (Ultrahand started first) stays invisible until it
             * opens a new one (another overlay, a reload) */
            if (const u64 pid = PidOf(TeslaProgramId); pid != 0) {
                LogLine("overlays: Tesla/Ultrahand (pid %llu) started before Switch Frame Tap - it shows in the stream once it opens its display again (switch to another overlay and back)",
                        static_cast<unsigned long long>(pid));
            }
            SFT_ABORT_UNLESS(os::CreateThread(std::addressof(g_ovl_thread), OverlayThread, nullptr, g_ovl_stack, sizeof(g_ovl_stack), ThreadBasePriority()));
            os::SetThreadNamePointer(std::addressof(g_ovl_thread), "applet-mitm.Overlays");
            os::StartThread(std::addressof(g_ovl_thread));
            NoteThread(std::addressof(g_ovl_thread));
        } else if (probe) {
            LogLine("ovl2: Tesla's new vi:m sessions will be wrapped (counted, never captured)");
        }
    }

    bool OverlaysArmed() { return g_armed; }

    bool OverlayMenuOpen() { return g_fs_active.load(std::memory_order_relaxed) || g_qs_active.load(std::memory_order_relaxed); }
    u64 OverlaySoundPid() { return g_armed ? PidOf(OverlayDispProgramId) : 0; }

    void OverlaySetCalibrated(bool ok) {
        g_calibrated.store(ok, std::memory_order_relaxed);
        if (!ok) { LogLine("overlays: OFF for this boot - the blend check failed"); }
    }

    void OverlayAreaUp(u8 *cpu, u32 dev, size_t size, u8 *cached, size_t cached_size) {
        if (!g_armed || cpu == nullptr || dev == 0 || size < AreaNeeded || cached == nullptr || cached_size < CachedNeeded) { return; }
        std::scoped_lock lk(g_area_lock);
        g_area = cpu;
        g_cached = cached;
        g_area_dev.store(dev, std::memory_order_relaxed);
        g_bar_pub.store(0, std::memory_order_relaxed);
        g_tesla_pub.store(0, std::memory_order_relaxed);
        g_bar_change_tick.store(0, std::memory_order_relaxed);
        g_tesla_held_valid[0] = g_tesla_held_valid[1] = false;
        g_tesla_was_wide = false;
        g_tesla_dim[0] = g_tesla_dim[1] = { TeslaW, TeslaH, TeslaW, TeslaH };
        g_qs_pub.store(0, std::memory_order_relaxed);
        g_qs_active.store(false, std::memory_order_relaxed);
        g_fs_pub.store(0, std::memory_order_relaxed);
        g_fs_active.store(false, std::memory_order_relaxed);
        g_area_up.store(true, std::memory_order_release);
    }

    void OverlayAreaDown() {
        std::scoped_lock lk(g_area_lock);
        g_area_up.store(false, std::memory_order_relaxed);
        g_area = nullptr;
        g_cached = nullptr;
        g_area_dev.store(0, std::memory_order_relaxed);
        g_bar_pub.store(0, std::memory_order_relaxed);
        g_tesla_pub.store(0, std::memory_order_relaxed);
        g_qs_pub.store(0, std::memory_order_relaxed);
        g_qs_active.store(false, std::memory_order_relaxed);
        g_fs_pub.store(0, std::memory_order_relaxed);
        g_fs_active.store(false, std::memory_order_relaxed);
    }

    u32 OverlayPlanes(OverlayPlane *out, u32 max, bool flip) {
        g_flip_want.store(flip, std::memory_order_relaxed);
        const u32 up = flip ? 6u : 2u;   /* holds pixels, this way up */
        if (!g_calibrated.load(std::memory_order_relaxed) || !g_area_up.load(std::memory_order_acquire)) { return 0; }
        const u32 dev = g_area_dev.load(std::memory_order_relaxed);
        if (dev == 0) { return 0; }
        u32 n = 0;
        const u32 fp = g_fs_pub.load(std::memory_order_acquire);
        const u32 qp = g_qs_pub.load(std::memory_order_acquire);
        const u32 tp = g_tesla_pub.load(std::memory_order_acquire);
        if (n < max && g_fs_active.load(std::memory_order_relaxed) && (fp & 6) == up) {
            out[n++] = { dev + static_cast<u32>(OffBig[fp & 1]), FsW, FsH, vic::PIXFMT_A8R8G8B8, 0, 0, 1280, 720 };
            static bool said = false;
            if (!said) { said = true; LogLine("overlays: a full-screen one (the power menu) is in the stream (first frame)"); }
        } else if (n < max && g_qs_active.load(std::memory_order_relaxed) && (qp & 6) == up) {
            out[n++] = { dev + static_cast<u32>(OffBig[qp & 1]), QsW, QsH, vic::PIXFMT_A8R8G8B8, QsX, 0, QsW, QsH };
            static bool said = false;
            if (!said) { said = true; LogLine("overlays: the quick settings are in the stream (first frame)"); }
        } else if (n < max && (tp & 6) == up && AgoNs(g_tesla_present_tick.load(std::memory_order_relaxed)) < TeslaHold()) {
            const TeslaDim &td = g_tesla_dim[tp & 1];
            out[n++] = { dev + static_cast<u32>(OffBig[tp & 1]), td.w, td.h, vic::PIXFMT_A8R8G8B8, 0, 0, td.dw, td.dh };
            static bool said = false;
            if (!said) { said = true; LogLine("overlays: Tesla is in the stream (first frame)"); }
        }
        const u32 bp = g_bar_pub.load(std::memory_order_acquire);
        if (n < max && (bp & 6) == up && AgoNs(g_bar_change_tick.load(std::memory_order_relaxed)) < BarHoldNs) {
            out[n++] = { dev + static_cast<u32>(OffBar[bp & 1]), BarW, BarH, vic::PIXFMT_A8R8G8B8, 0, 0, BarW, BarH };
            static bool said = false;
            if (!said) { said = true; LogLine("overlays: the volume bar is in the stream (first frame)"); }
        }
        return n;
    }

    void OvlNoteTeslaTransaction(u32 code, const void *in, size_t in_size) {
        g_tesla_txns.fetch_add(1, std::memory_order_relaxed);
        if (code == 7) {
            const s32 slot = ParseParcelSlot(static_cast<const u8 *>(in), in_size);
            if (slot >= 0) { g_tesla_slot.store(static_cast<u32>(slot), std::memory_order_relaxed); }
            const u64 tick = armGetSystemTick();
            const u64 prev = g_tesla_present_tick.exchange(tick, std::memory_order_relaxed);
            const u64 gap = prev == 0 ? 0 : armTicksToNs(tick - prev);
            g_tesla_hold_ns.store(std::min<u64>(gap + gap / 2, TeslaHoldMaxNs), std::memory_order_relaxed);
            g_tesla_presents.fetch_add(1, std::memory_order_relaxed);
        } else if (code == 14) {
            g_tesla_buffers_gen.fetch_add(1, std::memory_order_relaxed);
        }
        if (code < 16 && g_tesla_logged[code] < 3) {
            ++g_tesla_logged[code];
            LogLine("overlays: Tesla binder code %u, %zu B in", code, in_size);
        }
    }

}
