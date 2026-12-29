/*
 * applet-mitm - hand-rolled nvdrv access + VIC hardware blit.
 *
 * Stage 1 (M4b..M7d, verified on hardware): the sequence below hand-rolls the
 * nvdrv IPC (libnx's nvInitialize() fatals a sysmodule), imports the game's
 * swapchain nvmap, surveys engines, allocates our own linear buffer, and shows
 * the VIC channel is usable. It then RELEASES everything - holding an nvdrv
 * session wedged homebrew.
 *
 * Stage 2 (M8, this file): TryVicBlit() does the real thing. One
 * NVHOST_IOCTL_CHANNEL_SUBMIT that kicks the VIC to de-swizzle + format-convert
 * a crop of the live frame (block-linear, kind 0xFE) into a linear buffer we
 * own, then waits the syncpoint and checksums the result. No MAP_CMD_BUFFER
 * (it crashed nvservices); the reloc list lets the kernel pin per-submit.
 *
 * nvdrv IPC (libnx nx/source/services/nv.c):
 *   cmd 0 Open      : InBuffer(MapAlias) = path -> {u32 fd, u32 error}
 *   cmd 1 Ioctl     : in {u32 fd, u32 request}, out u32 error, AutoSelect in+out = argp
 *   cmd 2 Close     : in {u32 fd}, out u32 error
 *   cmd 3 Initialize: in u32 transfermem_size, handles {process, tmem}
 *
 * CHANNEL_SUBMIT arg layout (switchbrew NV_services, libnx nvchannel.c):
 *   u32 num_cmdbufs, num_relocs, num_syncpt_incrs, num_fences;
 *   cmdbuf      cmdbufs[n]      {u32 mem, offset, words}                 (12)
 *   reloc       relocs[n]       {u32 cmdbuf_mem, cmdbuf_offset, target, target_offset} (16)
 *   reloc_shift reloc_shifts[n] {u32 shift}                             (4)
 *   syncpt_incr syncpt_incrs[n] {u32 syncpt_id, syncpt_incrs, rsvd[3]}  (20)
 *   u32         fence_thresholds[n]  (out)                              (4)
 * request = _NV_IOWR(0, 0x01, sizeof) -> 0xC0??0001 with ?? = total size.
 */
#include "applet_mitm_nv.hpp"
#include "applet_mitm_am.hpp"
#include "slot_candidates.hpp"
#include "applet_mitm_sm.hpp"
#include "applet_mitm_log.hpp"
#include "applet_mitm_dmdbg.hpp"
#include "applet_mitm_uisource.hpp"
#include "vic40_config.hpp"
#include "nvenc_drv_h264.h"
#include "applet_mitm_nvjpg.hpp"
#include "nvjpg_drv.h"
#include "applet_mitm_clk.hpp"
#include "nvjpg_dec_control.h"
#include "nvenc_grc_idr.h"
#include "nvenc_grc_hdrs.h"
#include "vic_csc_bt709.h"
#include "nvenc_grc_p.h"
#include "nvenc_1080p.h"
#include "applet_mitm_dbgpump.hpp"
#include "applet_mitm_shot.hpp"
#include "applet_mitm_control.hpp"
#include "applet_mitm_donor.hpp"
#include "applet_mitm_audio.hpp"
#include "applet_mitm_uvc.hpp"
#include "applet_mitm_net.hpp"
#include "size_vote.hpp"
#include "applet_mitm_slotmatch.hpp"
#include "applet_mitm_idlework.hpp"
#include "applet_mitm_gop.hpp"
#include "applet_mitm_ovlprobe.hpp"
#include "applet_mitm_overlay.hpp"
#include "applet_mitm_ovlflip.hpp"
#include "applet_mitm_vpad.hpp"
#include <atomic>
#include <cstring>
#include <cstdio>
#include <utility>

namespace ams::mitm::applet {

    constinit GameSurface g_game_surface = {};
    constinit GameSurface g_applet_surface = {};   /* v0.7.14 */
    constinit std::atomic<u64> g_applet_target_pid{0};
    constinit std::atomic<u64> g_present_pid{0};
    constinit std::atomic<u64> g_live_pid{0};
    constinit std::atomic<u64> g_app_present_tick{0};

    namespace {
        /* v0.7.17: a web applet is open and the game has stopped drawing -
         * Super Mario 3D All-Stars' "-" menu (OfflineWeb). It grows the
         * Applet pool from there ("back to the game menu" ran it out with
         * our 41 MB in it: LibAppletOf aborted 2003-0008, the console went
         * down), so the donor's memory goes back at once and stays back
         * until the game draws again. */
        bool WebMenuUp() {
            const u64 lp = g_app_present_tick.load(std::memory_order_relaxed);
            if (lp != 0 && armTicksToNs(armGetSystemTick() - lp) < UINT64_C(500000000)) { return false; }
            return WebAppletOpen();
        }
    }
    /* the record a running session's geometry came from: a new buffer set
     * there restarts it (the game's, or v0.7.14 the Album's / hbmenu's) */
    constinit const GameSurface *g_session_surface = &g_game_surface;
    constinit bool g_vic_armed   = false;
    constinit bool g_vic_execute = false;
    constinit std::atomic<const char *> g_vic_stage{"idle"};
    constinit u64 g_game_aruid = 0;
    constinit bool g_dbg_armed = false;
    constinit u32  g_pmdmnt_rc = 0xFFFFFFFF;

    /* M59 streaming prototype. 480x270 default: the only size that fits 60 fps
     * on USB 2.0 (518,400 B/frame = 12.4 ms transfer against a 16.67 ms budget).
     * 640x360 is selectable but caps near 45 fps until NV12 or SuperSpeed. */
    constinit bool g_bench_armed   = false;
    constinit bool g_nvenc_armed   = false;
    constinit bool g_sweep_armed   = false;
    constinit bool g_stream_auto   = true;   /* pick the size from the link speed */
    constinit bool g_matrix_armed  = false;
    constinit bool g_grcscan_armed = false;
    constinit bool g_jpgdec_armed  = false;
    constinit bool g_nvgrc_armed   = false;
    constinit bool g_csc_armed     = false;
    constinit bool g_nvframe_armed = false;
    constinit u32  g_nvframe_n     = 120;
    constinit bool g_nvstream_armed = false;
    constinit u32  g_nvstream_n    = 3600;
    constinit u32  g_nvstream_qp   = 20;
    constinit u32  g_nvstream_gop  = 0;
    constinit bool g_live_armed    = false;
    /* Default on: release the debug attach when the game stops presenting so
     * HOME / Album is not fighting an active capture session. Set
     * detach_on_home=0 (arm "nodethome") to keep showing the suspended game. */
    constinit std::atomic<bool> g_detach_on_home{true};
    constinit bool g_stream_any_core = true;
    constinit bool g_stream_inplace = true;
    /* Present stall is a probe only (loads pause queueBuffer too). Confirm with
     * HOME button / Album / applet, else free after this fallback (v0.7.16: 5 s). */
    constinit u32 g_home_detach_ms   = 200;
    constinit u32 g_home_fallback_ms = 5000;
    constinit bool g_nv1080_armed  = false;
    constinit bool g_cap720_armed  = false;
    constinit std::atomic<bool> g_scale1080{false};
    constinit bool g_anyfw_armed   = false;
    constinit u32  g_nv1080_n      = 120;
    constinit bool g_nvp_armed     = false;
    constinit u32  g_nvp_n         = 30;
    constinit u32  g_matrix_mode   = 0;
    constinit bool g_stream_armed  = false;
    constinit u32  g_stream_w      = 480;
    constinit u32  g_stream_h      = 270;
    constinit u32  g_stream_frames = 600;

    namespace {

        constinit std::atomic<bool> g_blit_done{false};

        /* Static so the allocator is never in the path. v0.7.10: it must be
         * our own memory - it cannot live in the donor's (applet_mitm_donor):
         * transfer memory cannot be made from memory that is itself lent
         * (vb:2_tmem failed, test10). */
        /* v0.7.13: nvdrv's transfer memory (256 KB) comes from the donor with
         * its heap (sftap command 12) - it was .bss, in the System group */

        /* VIC buffers live on the REAL process heap, not in .bss.
         *
         * nvmap ALLOC binds the caller's pages, but a device-shared buffer also
         * has to have its CPU mapping marked uncached - libnx's nvMapCreate does
         * armDCacheFlush + svcSetMemoryAttribute(.., 8, 8) for exactly this. That
         * SVC is only permitted on MemoryState_Normal, i.e. heap; a sysmodule's
         * .bss is code-mutable and it would be rejected. Every previous run had
         * cached, non-shared .bss standing in for device memory, which is why the
         * engine reported OP_DONE and we read back nothing. */
        constexpr size_t VicCfgSize = 0x4000;    /* VicConfigStruct (1552 B) */
        constexpr size_t VicCmdSize = 0x1000;    /* host1x pushbuf           */
        /* M59: 1 MB, sized for a streamed frame rather than the 64x64 self-blit.
         * 640x360 RGBA is 921,600 B; 480x270 is 518,400. The old 0x10000 held
         * neither. */
        /* M63: 3.5 MB so a full 1920x1080 NV12 frame (3,110,400 B) fits, which
         * is both the widest useful VIC output and exactly what NVENC wants as
         * input. */
        constexpr size_t VicDstSize = 0x340000;  /* linear output            */
        constexpr size_t VicSrcSize = 0x10000;   /* a SOURCE WE OWN, for the self-blit */
        /* A fixed 8 MB request was refused with os::ResultOutOfMemory (0x1003):
         * a sysmodule's heap is capped well below that. Ask for the largest the
         * process will actually grant rather than guessing, and size the capture
         * to whatever we get. 2 MB granularity is the AllocateMemoryBlock unit. */
        constexpr size_t VicBufsEnd  = 0x360000;  /* cfg+cmd+dst+src all live below this */
        /* v0.7.10: the dmnt:cht bounce used to be 2 MB of .bss for the whole
         * boot, in the Applet pool the browser applets need nearly all of
         * (2210-1024); it now sits here, taken when a viewer first connects.
         * Not nvmap-mapped (it must not be). */
        constexpr size_t VicBounceOff = 0x400000;                   /* 2 MB: dmnt:cht read bounce */
        constexpr size_t VicBounceSize = 0x200000;
        constexpr size_t VicBounceOverlayOff = 0xC0000;            /* v0.7.14: the overlays' cached working memory from here */
        /* the heap held once streaming has started - engine buffers and the above */
        constexpr size_t VicBaseHeap = VicBounceOff + VicBounceSize;
        static_assert(VicBufsEnd <= VicBounceOff);
        /* M59 RELAYOUT - the blocker M56 predicted. Staging used to start
         * 983,040 B into the capture region, which collided with a resident
         * full frame (8,294,400 B). It now starts past a whole slot. */
        constexpr size_t FbSlotBytes     = 8847360;
        constexpr size_t FbBlockRowStage = FbSlotBytes;
        /* M62: 0x220000 so a 960x540 frame (2,073,600 B) fits. (The 16 MB
         * heap this was once sized against is gone: the capture region is the
         * donor's memory, and MinCaptureBytes below is what it must hold.) */
        constexpr size_t StreamStageSize = 0x220000;   /* per stream stage buffer */
        constinit size_t g_vic_heap_size = 0;

        /* The capture buffer stays on the HEAP, deliberately.
         *
         * Moving it to a 4 MB .bss array to dodge the 2 MB heap cap fataled a
         * different sysmodule (0100000000000023) with 0x10801 LimitReached at
         * boot: a sysmodule's static memory is drawn from the shared system
         * pool (pool_partition 2), so taking 4 MB of it starves everyone else.
         * This project already learned that once, when the early recon module
         * carried 9.3 MB of .bss.
         *
         * Heap is the safe place, so we live within the 2 MB ceiling and let
         * the resolution picker choose whatever actually fits. */
        constinit size_t g_ind_size = 0;

        constinit uintptr_t g_vic_heap    = 0;
        constinit bool g_engine_wedged = false;   /* v0.7.10: up here - CaptureRelease checks it */
        constinit u8       *g_vic_cfg_buf = nullptr;
        constinit u8       *g_vic_cmd_buf = nullptr;
        constinit u8       *g_vic_dst_buf = nullptr;
        constinit u8       *g_vic_src_buf = nullptr;
        constinit u8       *g_ind_buf     = nullptr;
        /* v0.7.13: past the stream's g_ind_size, the capture region's tail holds
         * the screenshot PNG's buffer, the audio stage and the audio ring -
         * memory from the donor while a viewer is connected, instead of 224 KB
         * of .bss in the System group the boot needs (#15) */
        constexpr size_t AudioStageSize = 32 * 1024;   /* ~170 ms - more than a frame ever carries */
        constexpr size_t CaptureTailBytes = ShotOutBufSize + AudioStageSize + AudioRingBytes;
        /* v0.7.14: what a donor's capture region must hold - a whole slot copy,
         * the stream stages CaptureAcquire points past it, and the tail. The
         * donor's smallest size (tier4/donor/source/main.c sizes_mb[], less its
         * 256 KB of nvdrv transfer memory) has to cover it with the engine
         * buffers. */
        constexpr size_t MinCaptureBytes = FbBlockRowStage + 3 * StreamStageSize + CaptureTailBytes;
        constexpr size_t SmallestDonorBytes = 22 * 1024 * 1024 - 0x40000;
        static_assert(VicBaseHeap + MinCaptureBytes <= SmallestDonorBytes,
                      "the donor's smallest size must hold the engine buffers and the capture region");
        constinit u8       *g_shot_out    = nullptr;
        constinit u8       *g_audio_stage = nullptr;
        constinit u8       *g_audio_ring  = nullptr;
        void SetCaptureTail(u8 *tail) {
            g_shot_out    = tail;
            g_audio_stage = tail != nullptr ? tail + ShotOutBufSize : nullptr;
            g_audio_ring  = tail != nullptr ? tail + ShotOutBufSize + AudioStageSize : nullptr;
        }
        /* cached heap past the nvmap'd block-row, used to stage uncached engine
         * output before it goes to the filesystem */
        constinit u8       *g_stage_buf   = nullptr;
        /* M59: two stage buffers so the USB transfer of frame N overlaps the
         * capture of frame N+1. Each holds [32-byte header][frame], posted as a
         * single URB - one transfer per frame, not two. */
        constinit u8       *g_stream_stage[2] = { nullptr, nullptr };

        /* M57: usbDs requires a 0x1000-aligned buffer, so the 32-byte frame
         * header cannot be posted from the stack. */
        alignas(0x1000) constinit u8 g_usb_hdr[0x1000] = {};
        /* v0.3: queued game audio, sent as its own packet before each frame */


        /* M54: the decisive measurement. LogMemoryPools() in applet_mitm_main.cpp
         * is in an anonymous namespace, so it cannot be reached from here - this
         * is the same survey, taken either side of the heap grab.
         *
         * pool_partition moved 2 -> 1, so the bytes must now come out of Applet
         * (511,936 KB free at boot) and NOT out of System (15,452 KB), which is
         * the pool am was starved of when M50 fataled the console. Measuring
         * both sides is the point: the kernel chain says Applet, but M49's
         * reading was reasoning that turned out to be wrong, and only the
         * before/after delta shows which pool actually drained. */
        void LogPools(const char *when) {
            static const char *const names[4] = { "Application", "Applet", "System", "SystemUnsafe" };
            for (u64 pool = 0; pool < 4; ++pool) {
                u64 tot = 0, used = 0;
                const auto r1 = ::ams::svc::GetSystemInfo(std::addressof(tot),  ::ams::svc::SystemInfoType_TotalPhysicalMemorySize, ::ams::svc::InvalidHandle, pool);
                const auto r2 = ::ams::svc::GetSystemInfo(std::addressof(used), ::ams::svc::SystemInfoType_UsedPhysicalMemorySize,  ::ams::svc::InvalidHandle, pool);
                if (R_FAILED(r1) || R_FAILED(r2)) {
                    LogLine("   [%s] pool %llu %-12s rc=%x/%x", when,
                            static_cast<unsigned long long>(pool), names[pool], r1.GetValue(), r2.GetValue());
                    continue;
                }
                LogLine("   [%s] pool %llu %-12s used=%8llu KB  free=%9lld KB", when,
                        static_cast<unsigned long long>(pool), names[pool],
                        static_cast<unsigned long long>(used / 1024),
                        static_cast<long long>((static_cast<s64>(tot) - static_cast<s64>(used)) / 1024));
            }
        }

        /* v0.7.10: the VIC heap and capture region come from the memory donor
         * (applet_mitm_donor.hpp), not our own heap */
        constinit bool g_donor_mode = false;

        void SetVicLayout(uintptr_t addr, size_t size) {
            g_vic_heap_size = size;
            g_vic_heap    = addr;
            g_vic_cfg_buf = reinterpret_cast<u8 *>(addr + 0x0000);
            g_vic_cmd_buf = reinterpret_cast<u8 *>(addr + 0x4000);
            g_vic_dst_buf = reinterpret_cast<u8 *>(addr + 0x10000);
            g_vic_src_buf = reinterpret_cast<u8 *>(addr + 0x350000);
            g_ind_buf = nullptr;
            SetCaptureTail(nullptr);
            g_ind_size = 0;
            g_stage_buf = nullptr;
            g_stream_stage[0] = g_stream_stage[1] = nullptr;
            std::memset(reinterpret_cast<void *>(addr), 0, VicBaseHeap);
        }

        bool AllocVicHeap() {
            if (g_vic_heap != 0) { return true; }

            {
                uintptr_t daddr = 0;
                size_t dsize = 0;
                if (DonorObtain(std::addressof(daddr), std::addressof(dsize))) {
                    /* v0.7.14: room for MinCaptureBytes - the gate was 6 MB,
                     * and a 12-20 MB donor (a donor before v0.7.14 descends
                     * that far when the Applet pool refuses a size) let the
                     * first frame's read run past the capture region */
                    if (dsize >= VicBaseHeap + MinCaptureBytes) {
                        g_donor_mode = true;
                        SetVicLayout(daddr, VicBaseHeap);
                        g_vic_heap_size = dsize;
                        LogLine("   VIC heap from the donor: %zu MB at 0x%lx (engine buffers %zu MB, capture region %zu MB)",
                                dsize >> 20, static_cast<unsigned long>(daddr), VicBaseHeap >> 20, (dsize - VicBaseHeap) >> 20);
                        return true;
                    }
                    LogLine("   donor gave only %zu MB (streaming needs %zu)", dsize >> 20, (VicBaseHeap + MinCaptureBytes + 0xFFFFF) >> 20);
                    DonorRelease();
                } else {
                    LogLine("   no donor");
                }
                /* v0.7.10: the module lives in the System pool, where every
                 * custom sysmodule shares a few MB - never take the streaming
                 * memory from there */
                if (g_release_mode) { LogLine("   not streaming: no memory from the donor (is atmosphere/contents/0100000000000C21 installed?)"); return false; }
            }

            size_t want = 0;
            /* measurement point 2 of 3: what the budget looks like at PROBE
             * time, with a game resident - to be compared against the boot
             * figure. 5 MB and 3 MB are dropped from the ladder: they returned
             * 0xca01 (kernel InvalidSize) because svcSetHeapSize requires 2 MB
             * granularity, so they were never valid requests and only added
             * noise. */
            {
                u64 t = 0, u = 0;
                ::ams::svc::GetInfo(std::addressof(t), ::ams::svc::InfoType_TotalMemorySize, ::ams::svc::PseudoHandle::CurrentProcess, 0);
                ::ams::svc::GetInfo(std::addressof(u), ::ams::svc::InfoType_UsedMemorySize,  ::ams::svc::PseudoHandle::CurrentProcess, 0);
                LogLine("   [probe, BEFORE heap grab] process total=%llu KB used=%llu KB free=%lld KB",
                        static_cast<unsigned long long>(t / 1024),
                        static_cast<unsigned long long>(u / 1024),
                        static_cast<long long>((static_cast<s64>(t) - static_cast<s64>(u)) / 1024));
            }
            /* M54 widens the ladder, and the precondition the M51 comment named
             * has now been met: pool_partition is 1 (Applet). Verified chain,
             * not assumed - ldr_process_creation.cpp:464 maps pool_partition 1
             * to CreateProcessFlag_PoolPartitionApplet, KProcess::Initialize
             * threads that pool into m_allocate_option
             * (kern_k_page_table_base.cpp:513), and SetHeapSize allocates
             * through exactly that option (same file, line 1930).
             *
             * This does NOT raise our ceiling: pm_spec.cpp:145 picks the
             * resource-limit group from application_type, never from
             * pool_partition, so we stay in the System group at ~14 MB. What
             * changes is whose memory we spend. 2 MB granularity is a kernel
             * requirement - 5 MB and 3 MB return 0xca01 (InvalidSize) - and the
             * ladder still descends, so a refusal costs us nothing. */
            LogPools("before heap grab");
            /* M56 actually spends it. M55 measured 411,260 KB free at probe with
             * BOTH gates on Applet (pool_partition 1, application_type 2), so
             * this is a request against a measured number rather than an
             * inferred one - the distinction M49/M54 got wrong.
             *
             * Sizes are 2 MB multiples: the kernel returns 0xca01 (InvalidSize)
             * otherwise, which is what made 5 MB and 3 MB look like refusals.
             *
             * 8 MB is deliberately NOT the top rung. VicBufsEnd is 0x30000, so
             * an 8 MB heap leaves 8,192,000 B of capture region against a
             * 8,294,400 B frame - 102 KB short. 10 MB is the first rung where a
             * full 1080p frame physically fits. The ladder descends, so a
             * refusal costs nothing and we still learn the real ceiling. */
            /* M63: reaches 24 MB. M55 measured 411,260 KB free in the Applet
             * resource-limit group at probe time, so 16 MB was never the
             * ceiling - it was simply the largest rung the ladder offered. */
            /* M85: 32 and 28 MB first. A P-frame stream needs its reference
             * pictures and ME buffers past the stream stages, which ends at
             * ~22.1 MB of capture region; 24 MB gives 21.1. The Applet group had
             * ~400 MB free at probe (M55), and a refusal just descends. */
            /* M94: 40 and 36 MB first - the 1080p pipeline adds a second 3 MB
             * picture to a 14 MB arena. */
            /* v0.7.10: only the engine buffers (cfg, cmd, guard pages, dst, our
             * own source - VicBufsEnd, 3.4 MB) are held for the boot. The
             * capture region (frame copy, encode arena, stream stages, ~36 MB)
             * is taken by CaptureAcquire when a stream starts and given back
             * by CaptureRelease when there is none: 40 MB held from the first
             * game on left the Applet pool short, and the web applet (Smash's
             * news, SooraMaru) crashed - even with streaming off. */
            want = VicBaseHeap;
            if (const auto rc = os::SetMemoryHeapSize(want); R_FAILED(rc)) {
                LogLine("   SetMemoryHeapSize(%zu MB) rc=0x%x - no heap", want / (1024 * 1024), rc.GetValue());
                return false;
            }
            uintptr_t addr = 0;
            if (const auto rc = os::AllocateMemoryBlock(std::addressof(addr), want); R_FAILED(rc)) {
                LogLine("   AllocateMemoryBlock(%zu MB) FAILED rc=0x%x", want / (1024 * 1024), rc.GetValue());
                return false;
            }
            LogPools("after heap grab");
            g_vic_heap_size = want;
            g_vic_heap    = addr;
            g_vic_cfg_buf = reinterpret_cast<u8 *>(addr + 0x0000);
            g_vic_cmd_buf = reinterpret_cast<u8 *>(addr + 0x4000);
            g_vic_dst_buf = reinterpret_cast<u8 *>(addr + 0x10000);
            g_vic_src_buf = reinterpret_cast<u8 *>(addr + 0x350000);
            g_ind_buf = nullptr;
            SetCaptureTail(nullptr);
            g_ind_size = 0;
            g_stage_buf = nullptr;
            g_stream_stage[0] = g_stream_stage[1] = nullptr;
            std::memset(reinterpret_cast<void *>(addr), 0, want);
            LogLine("   VIC heap %zu MB at 0x%lx (engine buffers only; the capture region is taken per stream): cfg=%p cmd=%p dst=%p src=%p",
                    want / (1024 * 1024), static_cast<unsigned long>(addr),
                    static_cast<void *>(g_vic_cfg_buf), static_cast<void *>(g_vic_cmd_buf),
                    static_cast<void *>(g_vic_dst_buf), static_cast<void *>(g_vic_src_buf));
            return true;
        }

        /* nvmap handles on the capture region not yet freed (NvfSession
         * creates two per session: the slot copy and the arena) - the region
         * is never given back while any is alive */
        constinit u32 g_capture_handles = 0;

        /* v0.7.10: the capture region, right after the engine buffers. The
         * ladder is the old one less the 4 MB base: 1080p pipelining wants the
         * arena up to ~31.5 MB; a refusal just descends (720p needs ~22 MB). */
        bool CaptureAcquire(const char *who) {
            if (g_ind_buf != nullptr) { return true; }
            if (g_vic_heap == 0) { return false; }
            if (g_donor_mode) {
                const size_t cap = g_vic_heap_size - VicBaseHeap - CaptureTailBytes;
                g_ind_buf  = reinterpret_cast<u8 *>(g_vic_heap + VicBaseHeap);
                g_ind_size = cap;
                SetCaptureTail(g_ind_buf + cap);
                g_stage_buf = g_ind_buf + FbBlockRowStage;
                g_stream_stage[0] = g_stage_buf + StreamStageSize;
                g_stream_stage[1] = g_stream_stage[0] + StreamStageSize;
                std::memset(g_ind_buf, 0, cap);
                LogLine("   %s: capture memory (donor): %zu MB at %p", who, cap / (1024 * 1024), static_cast<void *>(g_ind_buf));
                return true;
            }
            size_t total = 0;
            /* v0.7.10: every rung 2 MB up with the base heap, so the capture
             * region is exactly the size it was (frame rate and latency unchanged) */
            for (const size_t sz : { 42_MB, 38_MB, 34_MB, 30_MB, 26_MB, 22_MB, 18_MB, 14_MB, 12_MB }) {
                if (R_SUCCEEDED(os::SetMemoryHeapSize(sz))) { total = sz; break; }
            }
            if (total == 0) { LogLine("   %s: capture memory: no heap size accepted - the Applet pool is short (an applet open?)", who); return false; }
            const size_t block = total - VicBaseHeap;
            const size_t cap = block - CaptureTailBytes;
            uintptr_t addr = 0;
            if (const auto rc = os::AllocateMemoryBlock(std::addressof(addr), block); R_FAILED(rc)) {
                LogLine("   %s: capture memory: AllocateMemoryBlock(%zu MB) rc=0x%x", who, cap / (1024 * 1024), rc.GetValue());
                static_cast<void>(os::SetMemoryHeapSize(VicBaseHeap));
                return false;
            }
            g_ind_buf  = reinterpret_cast<u8 *>(addr);
            g_ind_size = cap;
            SetCaptureTail(g_ind_buf + cap);
            g_stage_buf = g_ind_buf + FbBlockRowStage;
            g_stream_stage[0] = g_stage_buf + StreamStageSize;
            g_stream_stage[1] = g_stream_stage[0] + StreamStageSize;
            g_vic_heap_size = total;
            std::memset(g_ind_buf, 0, cap);
            LogLine("   %s: capture memory taken: %zu MB at %p (heap %zu MB)", who, cap / (1024 * 1024), static_cast<void *>(g_ind_buf), total / (1024 * 1024));
            return true;
        }

        /* the capture region back to the system - only with no nvmap handle
         * on it and no engine job that may still write it */
        void CaptureRelease(const char *who) {
            if (g_ind_buf == nullptr) { return; }
            static bool said_kept = false;
            if (g_engine_wedged || g_capture_handles != 0) {
                if (!said_kept) {
                    LogLine("   %s: capture memory kept (%s)", who, g_engine_wedged ? "an engine job never completed" : "an nvmap handle on it is still alive");
                    said_kept = true;
                }
                return;
            }
            if (g_donor_mode) {
                /* the donor's memory stays mapped (experiment 1) */
                g_ind_buf = nullptr;
                SetCaptureTail(nullptr);
                g_ind_size = 0;
                g_stage_buf = nullptr;
                g_stream_stage[0] = g_stream_stage[1] = nullptr;
                LogLine("   %s: capture memory (donor) released", who);
                return;
            }
            os::FreeMemoryBlock(reinterpret_cast<uintptr_t>(g_ind_buf), g_ind_size + CaptureTailBytes);
            const auto rc = os::SetMemoryHeapSize(VicBaseHeap);
            LogLine("   %s: capture memory given back (%zu MB), heap back to %zu MB rc=0x%x", who, g_ind_size / (1024 * 1024), VicBaseHeap / (1024 * 1024), rc.GetValue());
            g_ind_buf = nullptr;
            SetCaptureTail(nullptr);
            g_ind_size = 0;
            g_stage_buf = nullptr;
            g_stream_stage[0] = g_stream_stage[1] = nullptr;
            g_vic_heap_size = VicBaseHeap;
        }

        /* Phase B geometry: a scale-free 64x64 crop of the frame's top-left.
         * The output STRIDE is aligned to 256 pixels, not to the width: that is
         * what libdrm's vic_image_new does for every VIC surface, pitch-linear
         * included (align = 256, stride = ALIGN(width, align)). 64 px of stride
         * would be a 256-byte pitch, well under what the engine expects. */
        constexpr u32 DstW        = 64;
        constexpr u32 DstH        = 64;
        constexpr u32 DstStridePx = 256;                 /* 1024 B pitch */
        constexpr u32 DstPitch    = DstStridePx * 4;
        constexpr u32 DstSize     = DstPitch * DstH;     /* 65536 */
        static_assert(DstSize <= VicDstSize);

        constinit ::Service        g_nv_srv  = {};
        constinit os::NativeHandle g_nv_tmem_handle = os::InvalidNativeHandle;
        constinit u64 g_nv_tmem_size = 0;

        /* Linux-style ioctl encoding: (dir<<30)|(size<<16)|(type<<8)|nr, IOWR dir=3 */
        constexpr u32 MakeIowr(u32 type, u32 nr, u32 size) {
            return (UINT32_C(3) << 30) | (size << 16) | (type << 8) | nr;
        }
        constexpr u32 MakeIow(u32 type, u32 nr, u32 size) {
            return (UINT32_C(1) << 30) | (size << 16) | (type << 8) | nr;
        }
        constexpr u32 NvmapIocCreate = MakeIowr(0x01, 0x01, 8);
        constexpr u32 NvmapIocFromId = MakeIowr(0x01, 0x03, 8);
        constexpr u32 NvmapIocAlloc  = MakeIowr(0x01, 0x04, 32);
        constexpr u32 NvmapIocGetId  = MakeIowr(0x01, 0x0E, 8);
        constexpr u32 NvmapIocFree   = MakeIowr(0x01, 0x05, 24);   /* v0.7.10: libnx nvioctlNvmap_Free */
        /* {u64 aruid; u32 handle; u8 pad[4]} - asks whether an nvmap object is
         * bound to a given AppletResourceUserId. A pure query, so it doubles as
         * a safe way to DISCOVER the game's aruid. */
        constexpr u32 NvmapIocIsOwnedByAruid = MakeIow(0x01, 0x13, 16);   /* 0x40100113 */

        constexpr u32 NvHostIocChannelGetSyncpoint  = MakeIowr(0x00, 0x02, 8);   /* {u32 module_id; u32 syncpt}   */
        constexpr u32 NvHostIocChannelSetSubmitTo   = MakeIow (0x00, 0x07, 4);   /* {u32 timeout}                 */
        constexpr u32 NvHostIocChannelSetNvmapFd    = MakeIow (0x48, 0x01, 4);   /* {u32 fd}  -> 0x40044801       */
        /* MAP_CMD_BUFFER pins nvmap handles and RETURNS their device physical
         * address. Horizon replaced Linux's per-submit pinning with this, which
         * is why a submit carrying relocs for unpinned handles answers
         * InvalidState(8). Header is 12 B (num_handles, reserved, is_compr,
         * pad[3]) + 8 B per handle -> 20 for one. */
        constexpr u32 NvHostIocChannelMapCmdBuf     = MakeIowr(0x00, 0x09, 20);  /* -> 0xC0140009 */
        constexpr u32 NvHostIocChannelUnmapCmdBuf   = MakeIowr(0x00, 0x0A, 20);
        constexpr u32 NvHostIocChannelMapCmdBufEx   = MakeIowr(0x00, 0x25, 20);   /* unpins on error */
        constexpr u32 NvHostIocCtrlSyncptRead       = MakeIowr(0x00, 0x14, 8);   /* {u32 id; u32 value}           */
        constexpr u32 NvHostIocCtrlSyncptWait       = MakeIowr(0x00, 0x16, 12);  /* {u32 id; u32 thresh; u32 to}  */
        constexpr u32 NvHostIocCtrlSyncptIncrW      = MakeIow (0x00, 0x15, 4);   /* {u32 id} - switchbrew 0x40040015 */
        constexpr u32 NvHostIocCtrlSyncptIncrWR     = MakeIowr(0x00, 0x15, 4);   /* libnx encodes this one instead   */

        struct MapCmdBufArgs {
            u32 num_handles;
            u32 reserved;
            u8  is_compr;
            u8  padding[3];
            u32 handle_id_in;
            u32 phys_addr_out;
        };
        static_assert(sizeof(MapCmdBufArgs) == 20);
        static_assert(__builtin_offsetof(MapCmdBufArgs, handle_id_in) == 12);

        /* breadcrumb + stage, so the heartbeat can name where a hang happened */
        /* M64b: LogMark does WriteWhole(applet-mitm.last) AND LogLine - two SD
         * writes per call. RunOneJob calls this on entry, so the stage
         * breadcrumb alone cost ~41 ms/job: the bench measured 0.83 ms of
         * engine time inside a 39,418 us wall clock. The atomic store is free
         * and the heartbeat still reports it, so quiet mode keeps the store and
         * drops the write. */
        /* declared here because VicStage below is the first user */
        constinit bool g_vic_quiet = false;

        void VicStage(const char *s) {
            g_vic_stage.store(s, std::memory_order_relaxed);
            if (!g_vic_quiet) { LogMark(s); }
        }

        ::Result NvIoctl(u32 fd, u32 request, void *argp, size_t argsz, u32 *out_err) {
            const struct { u32 fd; u32 request; } in = { fd, request };
            u32 error = 0;
            const ::Result rc = serviceDispatchInOut(std::addressof(g_nv_srv), 1, in, error,
                .buffer_attrs = {
                    SfBufferAttr_HipcAutoSelect | SfBufferAttr_In,
                    SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out,
                },
                .buffers = { { argp, argsz }, { argp, argsz } },
            );
            *out_err = error;
            return rc;
        }

        ::Result NvOpen(const char *path, u32 *out_fd, u32 *out_err) {
            struct { u32 fd; u32 error; } out = {};
            const ::Result rc = serviceDispatchOut(std::addressof(g_nv_srv), 0, out,
                .buffer_attrs = { SfBufferAttr_In | SfBufferAttr_HipcMapAlias },
                .buffers      = { { path, std::strlen(path) } });
            *out_fd  = out.fd;
            *out_err = out.error;
            return rc;
        }

        /* nvdrv cmd 7. Plain u64 in, u32 err out - no PID descriptor, so unlike
         * vi's OpenLayer this one is actually expressible for us. Needs
         * NvDrvPermission bit 10, which only nvdrv:t grants.
         *
         * libnx's nvInitialize does the equivalent for every normal client:
         *     u64 aruid = appletGetAppletResourceUserId();
         *     if (aruid) _nvSetClientPID(aruid);
         * Our session has never set one, so it is aruid 0 while the game's
         * buffers belong to the game's aruid. That asymmetry is the last
         * candidate explanation for the silent phys=0. */
        ::Result NvSetAruidWithoutCheck(u64 aruid, u32 *out_err) {
            u32 err = 0;
            const ::Result rc = serviceDispatchInOut(std::addressof(g_nv_srv), 7, aruid, err);
            *out_err = err;
            return rc;
        }

        bool NvIsOwnedByAruid(u32 fd, u64 aruid, u32 handle) {
            struct { u64 aruid; u32 handle; u32 pad; } a = { aruid, handle, 0 };
            u32 nverr = 0;
            const ::Result rc = NvIoctl(fd, NvmapIocIsOwnedByAruid, std::addressof(a), sizeof(a), std::addressof(nverr));
            return R_SUCCEEDED(rc) && nverr == 0;
        }

        void NvClose(u32 fd) {
            const struct { u32 fd; } in = { fd };
            u32 e = 0;
            serviceDispatchInOut(std::addressof(g_nv_srv), 2, in, e);
        }

        /* Pin one nvmap handle into the channel and get its device physical
         * address. Each call is breadcrumbed by the caller so that if this ever
         * takes nvservices down again we know exactly which handle did it. */
        ::Result NvmapOwn(u32 fd, void *cpu, u32 size, u8 kind, u32 *out_handle, u32 *out_id, bool cacheable = false);

        /* v0.7.1: device address 0 is a real address the channels hand out
         * when it is free, and to every check here 0 means "not pinned" (a zero
         * address hangs the VIC). The guard page mapped at setup only takes it
         * if it is free then; a later session found it freed and got it for its
         * slot buffer ("slot pin returned 0"). So whenever a mapping comes back
         * at 0: unmap it, map a fresh guard page from the unused gap in our
         * heap (it lands at 0 and stays there, never unmapped), map again. */
        constinit u32 g_guard_nvmap_fd = 0;
        constinit u32 g_guard_next = 0x9000;      /* 0x9000..0xF000: the gap between cmd and dst */

        bool MapCmdBuffer(u32 chan_fd, u32 handle, u32 *out_addr, const char *what, u8 is_compr = 0, u32 req = 0);

        bool AbsorbDeviceZero(u32 chan_fd, u32 req) {
            if (g_guard_nvmap_fd == 0 || g_vic_heap == 0 || g_guard_next >= 0x10000) { return false; }
            u32 gh = 0, gid = 0;
            if (R_FAILED(NvmapOwn(g_guard_nvmap_fd, reinterpret_cast<u8 *>(g_vic_heap + g_guard_next), 0x1000, 0, std::addressof(gh), std::addressof(gid), false))) { return false; }
            g_guard_next += 0x1000;
            MapCmdBufArgs a = {};
            a.num_handles  = 1;
            a.handle_id_in = gh;
            u32 nverr = 0;
            const ::Result rc = NvIoctl(chan_fd, req, std::addressof(a), sizeof(a), std::addressof(nverr));
            LogLine("   guard page mapped at 0x%x (rc=0x%x nverr=%u) - device address 0 is held from now on", a.phys_addr_out, rc, nverr);
            return R_SUCCEEDED(rc) && nverr == 0 && a.phys_addr_out == 0;
        }

        bool MapCmdBuffer(u32 chan_fd, u32 handle, u32 *out_addr, const char *what, u8 is_compr, u32 req) {
            MapCmdBufArgs a = {};
            a.num_handles  = 1;
            a.is_compr     = is_compr;
            a.handle_id_in = handle;
            u32 nverr = 0;
            if (req == 0) { req = NvHostIocChannelMapCmdBuf; }
            const ::Result rc = NvIoctl(chan_fd, req, std::addressof(a), sizeof(a), std::addressof(nverr));
            /* what nullptr: quiet (v0.7.25 test: a pin every frame) */
            if (what != nullptr || R_FAILED(rc) || nverr != 0) {
                LogLine("   MAP_CMD_BUFFER(%s handle=%u compr=%u req=0x%08x) rc=0x%x nverr=%u -> phys=0x%x",
                        what != nullptr ? what : "in place", handle, is_compr, req, rc, nverr, a.phys_addr_out);
            }
            if (R_FAILED(rc) || nverr != 0) { return false; }
            /* v0.7.27: in place, the game's object may really sit at 0 (it was
             * pinned there first - Super Mario Odyssey); the caller skips the
             * slot at 0 and keeps the others. No guard page per frame. */
            if (a.phys_addr_out == 0 && what != nullptr && AbsorbDeviceZero(chan_fd, req)) {
                /* ours was at 0: move it off */
                MapCmdBufArgs u = {};
                u.num_handles  = 1;
                u.handle_id_in = handle;
                u32 ue = 0;
                NvIoctl(chan_fd, NvHostIocChannelUnmapCmdBuf, std::addressof(u), sizeof(u), std::addressof(ue));
                a = {};
                a.num_handles  = 1;
                a.is_compr     = is_compr;
                a.handle_id_in = handle;
                nverr = 0;
                const ::Result rc2 = NvIoctl(chan_fd, req, std::addressof(a), sizeof(a), std::addressof(nverr));
                LogLine("   MAP_CMD_BUFFER(%s) again -> phys=0x%x (rc=0x%x nverr=%u)", what != nullptr ? what : "in place", a.phys_addr_out, rc2, nverr);
                if (R_FAILED(rc2) || nverr != 0) { return false; }
            }
            *out_addr = a.phys_addr_out;
            return true;
        }

        void UnmapCmdBuffer(u32 chan_fd, u32 handle) {
            MapCmdBufArgs a = {};
            a.num_handles  = 1;
            a.handle_id_in = handle;
            u32 nverr = 0;
            NvIoctl(chan_fd, NvHostIocChannelUnmapCmdBuf, std::addressof(a), sizeof(a), std::addressof(nverr));
        }

        bool NvmapFree(u32 fd, u32 handle);

        /* v0.7.13.1: before a session pins its buffers, a guard page first. A
         * hole at device address 0 opens when another process's buffers that
         * held it go away (a homebrew app closing): the guard fills it and
         * stays; with 0 held already it is not needed and goes again. Without
         * it the slot copy could land on 0, which the VIC hangs on - a black
         * picture until a reboot. (Moving our own mapping off 0 afterwards
         * does not work: an unmapped handle keeps its address until freed.) */
        void HoldDeviceZero(u32 chan_fd) {
            if (g_guard_nvmap_fd == 0 || g_vic_heap == 0 || g_guard_next >= 0x10000) { return; }
            u32 gh = 0, gid = 0;
            if (R_FAILED(NvmapOwn(g_guard_nvmap_fd, reinterpret_cast<u8 *>(g_vic_heap + g_guard_next), 0x1000, 0, std::addressof(gh), std::addressof(gid), false))) { return; }
            MapCmdBufArgs a = {};
            a.num_handles  = 1;
            a.handle_id_in = gh;
            u32 nverr = 0;
            const ::Result rc = NvIoctl(chan_fd, NvHostIocChannelMapCmdBuf, std::addressof(a), sizeof(a), std::addressof(nverr));
            if (R_SUCCEEDED(rc) && nverr == 0 && a.phys_addr_out == 0) {
                g_guard_next += 0x1000;
                LogLine("   device address 0 was free - a guard page holds it now");
                return;
            }
            if (R_SUCCEEDED(rc) && nverr == 0) { UnmapCmdBuffer(chan_fd, gh); }
            static_cast<void>(NvmapFree(g_guard_nvmap_fd, gh));
        }

        /* CREATE + ALLOC(kind, our cpu pages) + GET_ID for a buffer we own. */
        ::Result NvmapOwn(u32 fd, void *cpu, u32 size, u8 kind, u32 *out_handle, u32 *out_id, bool cacheable) {
            u32 nverr = 0;
            struct { u32 size; u32 handle; } cr = { size, 0 };
            ::Result rc = NvIoctl(fd, NvmapIocCreate, std::addressof(cr), sizeof(cr), std::addressof(nverr));
            if (R_FAILED(rc) || nverr != 0) { LogLine("   nvmapOwn CREATE fail rc=0x%x nverr=%u", rc, nverr); return rc; }

            struct {
                u32 handle; u32 heapmask; u32 flags; u32 align;
                u8 kind; u8 pad[7]; u64 addr;
            } al = {};
            al.handle = cr.handle;
            al.flags  = cacheable ? 1u : 0u;      /* bit0 = CACHEABLE */
            al.align  = 0x1000;
            al.kind   = kind;
            al.addr   = reinterpret_cast<u64>(cpu);
            rc = NvIoctl(fd, NvmapIocAlloc, std::addressof(al), sizeof(al), std::addressof(nverr));
            if (R_FAILED(rc) || nverr != 0) { LogLine("   nvmapOwn ALLOC fail rc=0x%x nverr=%u", rc, nverr); return rc; }

            /* flags bit0 is CACHEABLE (libnx passes is_cpu_cacheable?1:0), not
             * read-write as the wiki's comment suggests. For a non-cacheable
             * buffer we owe the matching CPU-side step that libnx does and we
             * never did: flush, then mark the mapping uncached. Without it the
             * CPU keeps a cached, non-coherent view.
             *
             * The capture buffer is the exception. It is written by
             * ReadDebugProcessMemory - a kernel memcpy of 983,040 B, every
             * frame - and an uncached destination would cost far more than
             * cache maintenance does. It stays CACHED, and the caller flushes
             * it before the engine reads. */
            armDCacheFlush(cpu, size);
            if (!cacheable) {
                const auto sma = svc::SetMemoryAttribute(reinterpret_cast<uintptr_t>(cpu), size,
                                                         svc::MemoryAttribute_Uncached,
                                                         svc::MemoryAttribute_Uncached);
                LogLine("   SetMemoryAttribute(%p, 0x%x, uncached) rc=0x%x", cpu, size, sma.GetValue());
            } else {
                LogLine("   nvmapOwn(%p, 0x%x) kept CACHEABLE - caller must flush before submit", cpu, size);
            }

            struct { u32 id; u32 handle; } gi = { 0, cr.handle };
            rc = NvIoctl(fd, NvmapIocGetId, std::addressof(gi), sizeof(gi), std::addressof(nverr));
            *out_handle = cr.handle;
            *out_id     = gi.id;
            LogLine("   nvmapOwn ok handle=%u id=%u kind=%u size=0x%x", cr.handle, gi.id, kind, size);
            return rc;
        }

        /* v0.7.10: free one of our nvmap handles. Until now none was ever freed
         * (two per stream session); the capture region can only go back to
         * the system once nothing references it. True when nvmap let go of the
         * memory (flags bit 0, NOT_FREED_YET, clear). */
        /* The reply (yuzu's nvmap IocFree) is the freed memory's address and
         * size, and flags bit 0 = it was mapped uncached. Address and size 0:
         * our handle is gone but another reference (an internal dup) still
         * holds the memory. v0.7.10: test12 read flags bit 0 as "still
         * referenced", so every free counted as failed and the capture region
         * (and the donor's memory) was never given back. */
        bool NvmapFree(u32 fd, u32 handle) {
            struct { u32 handle; u32 pad; u64 address; u32 size; u32 flags; } a = { handle, 0, 0, 0, 0 };
            static_assert(sizeof(a) == 24);
            u32 nverr = 0;
            const ::Result rc = NvIoctl(fd, NvmapIocFree, std::addressof(a), sizeof(a), std::addressof(nverr));
            if (R_FAILED(rc) || nverr != 0) {
                LogLine("   nvmap FREE(handle %u) rc=0x%x nverr=%u - failed", handle, rc, nverr);
                return false;
            }
            if (a.address == 0 && a.size == 0) {
                LogLine("   nvmap FREE(handle %u): our handle is gone, the memory is still referenced elsewhere", handle);
                return false;
            }
            return true;
        }

        /* v0.7.25 test: let go of our reference to a game's buffer - the game
         * still holds it, so "still referenced elsewhere" is the normal answer;
         * only a failed ioctl is worth a line (this runs every frame) */
        void NvmapDropRef(u32 fd, u32 handle) {
            struct { u32 handle; u32 pad; u64 address; u32 size; u32 flags; } a = { handle, 0, 0, 0, 0 };
            u32 nverr = 0;
            const ::Result rc = NvIoctl(fd, NvmapIocFree, std::addressof(a), sizeof(a), std::addressof(nverr));
            if (R_FAILED(rc) || nverr != 0) { LogLine("   nvmap FREE(handle %u, in place) rc=0x%x nverr=%u - failed", handle, rc, nverr); }
        }

        /* Three jobs, run back-to-back in one probe so a single reboot answers
         * everything:
         *   Fill       - no source at all. Isolates the OUTPUT path: config
         *                struct, dst address, EXECUTE, cache handling.
         *   BlitDirect - source address inlined from MAP_CMD_BUFFER.
         *   BlitReloc  - source address left to nvservices via a reloc, which
         *                knows the game buffer's address even though pinning
         *                would not tell us. */
        enum class VicJob { Fill, BlitSelf, BlitGame, BlitStrip };

        /* stride_px is what goes into SlotLumaWidth (+1). For pitch-linear that
         * is plainly the pixel stride. For BLOCK-linear nobody has told us
         * whether the field wants pixels or BYTES: libdrm only ever blits
         * pitch surfaces and marks both SlotBlkHeight and SlotCacheWidth
         * "XXX". So it is swept below rather than guessed. */
        /* w/h describe the SURFACE; rect_w/rect_h the region actually sampled.
         * They differ only for the unscaled 1:1 control. */
        /* rect_x/rect_y (v0.7.17): the sampled part's top-left - a centred crop
         * scaled by the VIC (Kingdom Hearts' zooms, for viewers without SFTC) */
        struct SrcDesc { u32 w, h, stride_px, blk_kind, blk_h_log2, pixfmt, cache_w, rect_w, rect_h; u32 rect_x = 0, rect_y = 0; bool bgra = false; };

        /* our own pitch-linear 64x64 buffer, stride 256 px like the destination */
        constexpr SrcDesc SelfSrc { DstW, DstH, DstStridePx, vic::BLK_KIND_PITCH, 0, vic::PIXFMT_A8B8G8R8, vic::CACHE_WIDTH_64Bx4, DstW, DstH };

        /* The OUTPUT format has been hardcoded A8B8G8R8 since M19 and never
         * swept. The 64x64 self-blit could not reveal an R<->B swap either: its
         * painted ramp differed in R and B only by a constant. */
        /* M82: block-linear output, for NVENC's input. NVENC reads GPU
         * block-linear only (its surface config has no pitch mode), with
         * grc's block height 2 = 32-row blocks. Pitch stays the default. */
        struct OutDesc { u32 w, h, stride_px, fmt; u32 blk_kind = vic::BLK_KIND_PITCH; u32 blk_h_log2 = 0; };

        /* the 64x64 self-blit target, unchanged: it is the byte-exact regression
         * reference and must keep producing identical output */
        constexpr OutDesc SelfOut { DstW, DstH, DstStridePx, vic::PIXFMT_A8B8G8R8 };

        /* One block-row of the GAME's surface: full 1920 px width by 128 rows,
         * block-linear, exactly what the binder parcels describe.
         *
         * NOTE the kind. SlotBlkKind is a 4-BIT field carrying the VIC's own
         * enum - 0 pitch, 1 generic 16Bx2 - not the nvmap kind 0xFE that the
         * parcels report. Writing 0xFE there truncates to 0xE and hands the
         * engine a surface layout that does not exist, and a bad layout hangs
         * the VIC, which takes the compositor and the console with it. */
        constexpr u32 StripW = 1920, StripH = 128;
        constexpr SrcDesc StripSrc { StripW, StripH, StripW,
                                     vic::BLK_KIND_GENERIC_16Bx2, 4, vic::PIXFMT_A8B8G8R8,
                                     vic::CACHE_WIDTH_64Bx4, StripW, StripH };
        static_assert(StripSrc.rect_w > 0 && StripSrc.rect_h > 0,
                      "a zero rect underflows to 0xFFFFFFFF in FillBlitConfig");
        /* set per variant before each BlitStrip submit */
        constinit SrcDesc g_strip_src = StripSrc;

        /* 4x downscale into the existing 64 KB destination. The stride is
         * aligned to 256 px the way libdrm aligns every VIC surface (M13):
         * 512 px = 2048 B, x 32 rows = 65536 B, exactly DstSize. */
        /* M41 produced a completed blit whose pixels were scrambled: the right
         * brightness structure, no coherent image. That is a source-LAYOUT
         * error, not scale or crop. Three fields could cause it and none has a
         * reference, so sweep them in one boot the way M16 settled SETCL. */
        /* M43 settled it, and it was never the layout. The engine's output came
         * back as [0xFF, G_src, B_src, A_src] - the source shifted down one lane
         * with alpha forced to max by ConstantAlpha/PlanarAlpha. Per-lane error
         * against a software de-swizzle of the same bytes:
         *
         *     aligned:  out[1]vsR 7.15   out[2]vsG 21.02   out[3]vsB 195.71
         *     shifted:  out[1]vsG 1.87   out[2]vsB  1.69   out[3]vsA   0.70
         *
         * Under 2 LSB on every lane once shifted - filter-difference magnitude.
         * So geometry, scale and block-linear addressing were all correct, and
         * the engine simply ate the source's R byte as alpha.
         *
         * The game's surface is R,G,B,A in memory, which the VIC calls
         * R8G8B8A8, not the A8B8G8R8 I declared. Sweep the three candidates
         * rather than assume, keeping the layout that already works. */
        /* M44's mapping table showed every format is a LOSSLESS permutation -
         * each output lane matched some source lane under 5 LSB, alpha included.
         * Nothing is destroyed; the channels are merely shuffled. P32_argb came
         * closest, with only R and B transposed:
         *
         *     out0(A)=srcA 1.11   out1(R)=srcB 4.12
         *     out2(G)=srcG 4.52   out3(B)=srcR 4.98
         *
         * So this sweeps SOURCE x OUTPUT format - the output side has been fixed
         * at A8B8G8R8 since M19 and never tested - and one of the four must be
         * the identity mapping.
         *
         * ONE2ONE is the separate question: the residual 4-5 LSB is either the
         * VIC's polyphase scaler differing from a box filter, or a small
         * sampling offset. An unscaled 480x32 crop cannot have a filter error,
         * so if it lands near zero the residual is filtering and harmless. */
        /* M45 settled the VIC completely. ONE2ONE - the unscaled 480x32 crop -
         * matched a software de-swizzle with err 0.00 on ALL FOUR LANES. Not
         * approximately: bit for bit. So block-linear addressing, GOB tiling,
         * stride and block height are exact, and the 2-3 LSB seen on scaled
         * variants is just the VIC's polyphase scaler differing from a box
         * filter - not an error.
         *
         * Channel order: S32O33 maps out=ABGR, a pure R<->B swap from identity.
         * Every variant is a LOSSLESS permutation, so this costs nothing to undo
         * on the PC, or by choosing NVENC's input format - which has to be
         * configured anyway. Not worth another docked run.
         *
         * Two variants kept as regression only. */
        struct StripVariant { const char *name; u32 src_fmt; u32 out_fmt; u32 rect_w, rect_h; };
        constexpr StripVariant StripVariants[] = {
            { "BEST",    vic::PIXFMT_A8R8G8B8, vic::PIXFMT_A8B8G8R8, StripW, StripH },
            { "ONE2ONE", vic::PIXFMT_A8R8G8B8, vic::PIXFMT_A8B8G8R8, 480,    32     },
        };
        constexpr u32 StripVariantCount = sizeof(StripVariants) / sizeof(StripVariants[0]);

        constexpr OutDesc StripOut { 480, 32, 512, vic::PIXFMT_A8B8G8R8 };
        constinit OutDesc g_strip_out = StripOut;   /* set per variant */
        /* v0.4.1: the present's flips, applied on the VIC's output - what the
         * compositor does for a game that renders upside down */
        constinit u32 g_strip_flip = 0;
        constexpr u32 StripOutSize = StripOut.stride_px * 4 * StripOut.h;
        static_assert(StripOutSize <= DstSize);

        void FillOutputConfig(vic::VicConfigStruct *c, const OutDesc &out) {
            c->outputConfig.TargetRectLeft   = 0;
            c->outputConfig.TargetRectTop    = 0;
            c->outputConfig.TargetRectRight  = out.w - 1;
            c->outputConfig.TargetRectBottom = out.h - 1;

            c->outputSurfaceConfig.OutPixelFormat   = out.fmt;
            c->outputSurfaceConfig.OutBlkKind       = out.blk_kind;
            c->outputSurfaceConfig.OutBlkHeight     = out.blk_h_log2;
            c->outputSurfaceConfig.OutSurfaceWidth  = out.w - 1;
            c->outputSurfaceConfig.OutSurfaceHeight = out.h - 1;
            c->outputSurfaceConfig.OutLumaWidth     = out.stride_px - 1;
            c->outputSurfaceConfig.OutLumaHeight    = out.h - 1;
            /* 16383 is the "no chroma plane" sentinel the RGBA path has always
             * used. NV12 needs real dimensions: the UV plane is half resolution
             * in both axes, interleaved, so it is stride/2 x h/2 pairs. */
            if (vic::IsNv12(out.fmt)) {
                c->outputSurfaceConfig.OutChromaWidth  = (out.stride_px / 2) - 1;
                c->outputSurfaceConfig.OutChromaHeight = (out.h / 2) - 1;

                /* ---- RGB -> YUV, the missing half of NV12 -----------------
                 * The first NV12 run produced a correct Y plane and a green
                 * image: green is what a decoder shows when U and V are both
                 * ~0, i.e. luma written and chroma left untouched. The engine
                 * will not do a colour-space conversion unless this matrix is
                 * enabled, and nothing in the project had ever set it - every
                 * prior blit was RGBA -> RGBA, where none is needed.
                 *
                 * VIC 4.0 packs the 3x4 matrix COLUMN-major: word j carries
                 * c0j, c1j, c2j, so word 3 is the offset column.
                 *   out_i = (sum_j c_ij * in_j + c_i3) >> r_shift
                 *
                 * BT.601 limited range at r_shift = 8:
                 *   Y =  ( 66R + 129G +  25B)/256 + 16
                 *   U =  (-38R -  74G + 112B)/256 + 128
                 *   V =  (112R -  94G -  18B)/256 + 128
                 * Offsets are carried at the same fixed-point scale (x256).
                 *
                 * Coefficients are 20-bit signed, so negatives are encoded two's
                 * complement in 20 bits. Getting these wrong is SAFE - it is
                 * arithmetic, not an address, so the worst case is wrong colour
                 * rather than a hung engine. */
                /* M64b: DISABLED BY DEFAULT. Enabling this matrix turned a
                 * correct luma plane (M63: recognisable image, chroma zero)
                 * into a constant 4 (M64: nothing at all). So the VIC already
                 * applies a sensible default RGB->YUV when the output format is
                 * YUV, and this override replaced it with something wrong -
                 * most likely the column-major packing or the fixed-point scale
                 * of the offset column is not what I inferred from the field
                 * names. Kept, behind "mtx" in the arm file, so the hypothesis
                 * can be retested without a rebuild. */
                auto s20 = [](int v) -> u64 { return static_cast<u64>(static_cast<u32>(v) & 0xFFFFFu); };
                auto &m = c->outColorMatrixStruct;
                /* M65b: the matrix goes on the SLOT, not the output.
                 *
                 * Evidence from the M65 dump: chroma IS written (U and V differ,
                 * correlation +0.888) but their means are 47 and 70 where
                 * neutral is 128, both spanning 0..255. That is raw channel
                 * pass-through, not a conversion - so the VIC does no implicit
                 * RGB->YUV and the matrix is mandatory.
                 *
                 * M64 enabled outColorMatrixStruct and luma collapsed to a
                 * constant 4. The VIC pipeline converts INPUT to its internal
                 * space at the slot (slotStruct[i].colorMatrixStruct) and only
                 * converts again on the way out; feeding RGB to a YUV output
                 * wants the conversion on the way IN. */
                if (!g_matrix_armed) { m.matrix_enable = 0; } else {
                m.matrix_coeff00 = s20(  66); m.matrix_coeff10 = s20( -38); m.matrix_coeff20 = s20( 112);
                m.matrix_coeff01 = s20( 129); m.matrix_coeff11 = s20( -74); m.matrix_coeff21 = s20( -94);
                m.matrix_coeff02 = s20(  25); m.matrix_coeff12 = s20( 112); m.matrix_coeff22 = s20( -18);
                m.matrix_coeff03 = s20(4096); m.matrix_coeff13 = s20(32768); m.matrix_coeff23 = s20(32768);
                m.matrix_r_shift = 8;
                m.matrix_enable  = 1;
                }
                /* the slot-side attempt, selected with mtx=2 in the arm file */
                if (g_matrix_mode == 2) {
                    m.matrix_enable = 0;              /* output matrix off */
                    auto &sm = c->slotStruct[0].colorMatrixStruct;
                    sm.matrix_coeff00 = s20(  66); sm.matrix_coeff10 = s20( -38); sm.matrix_coeff20 = s20( 112);
                    sm.matrix_coeff01 = s20( 129); sm.matrix_coeff11 = s20( -74); sm.matrix_coeff21 = s20( -94);
                    sm.matrix_coeff02 = s20(  25); sm.matrix_coeff12 = s20( 112); sm.matrix_coeff22 = s20( -18);
                    sm.matrix_coeff03 = s20(4096); sm.matrix_coeff13 = s20(32768); sm.matrix_coeff23 = s20(32768);
                    sm.matrix_r_shift = 8;
                    sm.matrix_enable  = 1;
                }
            } else {
                c->outColorMatrixStruct.matrix_enable = 0;
                c->outputSurfaceConfig.OutChromaWidth   = 16383;
                c->outputSurfaceConfig.OutChromaHeight  = 16383;
            }
        }

        /* Bytes of the luma plane, i.e. where the interleaved UV plane starts.
         * Must be 256-aligned because host1x carries addresses shifted right by
         * 8; every resolution we use satisfies that (1920x1080 = 256*8100).
         * M82: a block-linear plane occupies whole blocks, so its height
         * rounds up to 8 << blk_h_log2 rows (720 -> 736 at grc's 32). */
        constexpr u32 Nv12PlaneRows(u32 rows, const OutDesc &out) {
            const u32 bh = (out.blk_kind == vic::BLK_KIND_PITCH) ? 1u : (8u << out.blk_h_log2);
            return (rows + bh - 1) / bh * bh;
        }
        constexpr u32 Nv12LumaBytes(const OutDesc &out) { return out.stride_px * Nv12PlaneRows(out.h, out); }
        constexpr u32 Nv12ChromaBytes(const OutDesc &out) { return out.stride_px * Nv12PlaneRows(out.h / 2, out); }
        static_assert(Nv12LumaBytes(OutDesc{ 1280, 720, 1280, vic::PIXFMT_Y8_U8V8_N420, vic::BLK_KIND_GENERIC_16Bx2, 2 }) == 1280 * 736);
        static_assert(Nv12ChromaBytes(OutDesc{ 1280, 720, 1280, vic::PIXFMT_Y8_U8V8_N420, vic::BLK_KIND_GENERIC_16Bx2, 2 }) == 1280 * 384);
        static_assert(Nv12LumaBytes(OutDesc{ 640, 360, 640, vic::PIXFMT_Y8_U8V8_N420 }) == 640 * 360, "pitch output unchanged");

        /* libdrm vic40_fill / vic_clear: paint the whole target one colour with
         * no slot enabled. Anything non-zero in dst afterwards proves the whole
         * output half of the pipeline. */
        void FillClearConfig(vic::VicConfigStruct *c) {
            std::memset(c, 0, sizeof(*c));
            FillOutputConfig(c, SelfOut);
            /* Four DISTINCT levels so the output byte order can be read straight
             * off the dump: 1023->0xFF, 768->0xC0, 512->0x80, 256->0x40.
             * The previous red gave 'ff ff 00 00', which could not say which
             * byte was alpha and which was red. */
            c->outputConfig.BackgroundAlpha = 1023;   /* 0xFF */
            c->outputConfig.BackgroundR     = 768;    /* 0xC0 */
            c->outputConfig.BackgroundG     = 512;    /* 0x80 */
            c->outputConfig.BackgroundB     = 256;    /* 0x40 */
        }

        constinit std::atomic<bool> g_enlarge_2tap{true};     /* v0.7.19 (the A/B probe flips it) */
        constinit std::atomic<bool> g_enlarged_window{false};  /* this stream window enlarged */

        void FillBlitConfig(vic::VicConfigStruct *c, const SrcDesc &src, const OutDesc &out) {
            std::memset(c, 0, sizeof(*c));

            FillOutputConfig(c, out);
            c->outputConfig.BackgroundAlpha  = 1023;
            c->outputConfig.BackgroundR      = 1023;
            c->outputConfig.BackgroundG      = 1023;
            c->outputConfig.BackgroundB      = 1023;

            /* slot 0: 1:1 crop of the frame's top-left DstW x DstH */
            vic::SlotConfig *slot = std::addressof(c->slotStruct[0].slotConfig);
            slot->SlotEnable          = 1;
            slot->CurrentFieldEnable  = 1;
            slot->PlanarAlpha         = 1023;
            slot->ConstantAlpha       = 1;
            slot->SourceRectLeft      = static_cast<u64>(src.rect_x) << 16;
            slot->SourceRectRight     = static_cast<u64>(src.rect_x + src.rect_w - 1) << 16;   /* 16.16 fixed point */
            slot->SourceRectTop       = static_cast<u64>(src.rect_y) << 16;
            slot->SourceRectBottom    = static_cast<u64>(src.rect_y + src.rect_h - 1) << 16;
            slot->DestRectLeft        = 0;
            slot->DestRectRight       = out.w - 1;
            slot->DestRectTop         = 0;
            slot->DestRectBottom      = out.h - 1;
            slot->SoftClampHigh       = 1023;
            /* v0.7.19: enlarging (the HOME menu's 720p, or a handheld picture, in
             * a 1080p recording) came out blocky - the VIC's default, a 1-tap
             * filter. 2 taps, no coefficient table (5 taps without one came out
             * "very blurry", ovl4). Shrinking and 1:1 stay as they were. */
            if (out.w > src.rect_w || out.h > src.rect_h) {
                g_enlarged_window.store(true, std::memory_order_relaxed);
                const u64 taps = g_enlarge_2tap.load(std::memory_order_relaxed) ? 1 : 0;
                slot->FilterLengthX = out.w > src.rect_w ? taps : 0;
                slot->FilterLengthY = out.h > src.rect_h ? taps : 0;
                static bool said = false;
                if (!said) { said = true; LogLine("   vic: enlarging %ux%u to %ux%u - 2-tap filter", src.rect_w, src.rect_h, out.w, out.h); }
            }

            vic::SlotSurfaceConfig *s = std::addressof(c->slotStruct[0].slotSurfaceConfig);
            s->SlotPixelFormat   = src.pixfmt;
            s->SlotBlkKind       = src.blk_kind;
            s->SlotBlkHeight     = src.blk_h_log2;
            s->SlotCacheWidth    = src.cache_w;
            s->SlotSurfaceWidth  = src.w - 1;
            s->SlotSurfaceHeight = src.h - 1;
            s->SlotLumaWidth     = src.stride_px - 1;
            s->SlotLumaHeight    = src.h - 1;
            s->SlotChromaWidth   = 16383;
            s->SlotChromaHeight  = 16383;
        }

        /* v0.7.14 ovl2: a second input blended over slot 0 in the same job - an
         * overlay layer (the volume bar, Tesla). nullptr, the default: slot 0
         * alone and the job byte-for-byte as before. Only BlitStrip jobs (the
         * stream's) take it. Its address is guarded like the others in
         * RunOneJob: a zero address hangs the VIC and the console with it. */
        struct BlendSlot {
            u32 addr;                           /* device address of its surface */
            SrcDesc src;                        /* rect_w/rect_h: the part sampled */
            u32 dst_l, dst_t, dst_r, dst_b;     /* where it lands, inclusive */
            u32 k1;                             /* AlphaK1, 1023 = 1.0 */
            u8 src_c, dst_c, src_a, dst_a;      /* vic::BLEND_* selects */
            bool constant_alpha;                /* PlanarAlpha instead of the pixels' alpha */
            bool slot0_factors;                 /* also give slot 0 explicit replace factors */
        };
        /* VIC slots 1.. (bottom first); n = 0: slot 0 alone */
        constinit const BlendSlot *g_ovl_slots = nullptr;
        constinit u32 g_ovl_nslots = 0;
        constexpr u32 MaxOverlaySlots = 2;
        /* the overlays over a game that presents upside down (flip-V): only
         * once OverlayFlipCheck saw the VIC flip them as we expect */
        constinit bool g_ovl_flip_ok = false;

        void FillSlot(vic::VicConfigStruct *c, u32 idx, const BlendSlot &b) {
            vic::SlotConfig *slot = std::addressof(c->slotStruct[idx].slotConfig);
            slot->SlotEnable          = 1;
            slot->CurrentFieldEnable  = 1;
            slot->PlanarAlpha         = 1023;
            slot->ConstantAlpha       = b.constant_alpha ? 1 : 0;
            slot->SourceRectLeft      = 0;
            slot->SourceRectRight     = static_cast<u64>(b.src.rect_w - 1) << 16;
            slot->SourceRectTop       = static_cast<u64>(b.src.rect_y) << 16;
            slot->SourceRectBottom    = static_cast<u64>(b.src.rect_y + b.src.rect_h - 1) << 16;
            slot->DestRectLeft        = b.dst_l;
            slot->DestRectRight       = b.dst_r;
            slot->DestRectTop         = b.dst_t;
            slot->DestRectBottom      = b.dst_b;
            slot->SoftClampHigh       = 1023;
            /* (ovl4 set FilterLengthX/Y = 2 for a scaled overlay: "very
             * blurry", and longer filters likely read a coefficient table
             * through SET_FILTER_STRUCT_OFFSET, which is never set - left at
             * the default, as libdrm and the game's slot do) */

            vic::SlotSurfaceConfig *s = std::addressof(c->slotStruct[idx].slotSurfaceConfig);
            s->SlotPixelFormat   = b.src.pixfmt;
            s->SlotBlkKind       = b.src.blk_kind;
            s->SlotBlkHeight     = b.src.blk_h_log2;
            s->SlotCacheWidth    = b.src.cache_w;
            s->SlotSurfaceWidth  = b.src.w - 1;
            s->SlotSurfaceHeight = b.src.h - 1;
            s->SlotLumaWidth     = b.src.stride_px - 1;
            s->SlotLumaHeight    = b.src.h - 1;
            s->SlotChromaWidth   = 16383;
            s->SlotChromaHeight  = 16383;

            vic::BlendingSlotStruct *bl = std::addressof(c->slotStruct[idx].blendingSlotStruct);
            bl->AlphaK1 = b.k1;
            bl->SrcFactCMatchSelect = b.src_c;
            bl->DstFactCMatchSelect = b.dst_c;
            bl->SrcFactAMatchSelect = b.src_a;
            bl->DstFactAMatchSelect = b.dst_a;
            if (b.slot0_factors) {
                vic::BlendingSlotStruct *b0 = std::addressof(c->slotStruct[0].blendingSlotStruct);
                b0->AlphaK1 = 1023;
                b0->SrcFactCMatchSelect = vic::BLEND_SRCFACTC_K1;
                b0->DstFactCMatchSelect = vic::BLEND_DSTFACTC_ZERO;
                b0->SrcFactAMatchSelect = vic::BLEND_SRCFACTA_K1;
                b0->DstFactAMatchSelect = vic::BLEND_DSTFACTA_ZERO;
            }
        }

        /* v0.7.14: the overlays showing now as slots, placed and scaled from a
         * 1280x720 screen to this output. v0.7.24 (#106): to the part of it the
         * viewer shows (vx, vy, vw, vh) - Okami HD presents the middle 1280x720
         * of its 1920x1080 surface and the viewer shows only that; Ultrahand,
         * placed over the whole surface, came out zoomed 1.5x with its left
         * half outside the picture. */
        u32 OverlaySlotsFor(const OutDesc &out, u32 vx, u32 vy, u32 vw, u32 vh, bool flip, BlendSlot *ov) {
            if (vw == 0 || vh == 0 || vx + vw > out.w || vy + vh > out.h) { vx = vy = 0; vw = out.w; vh = out.h; }
            OverlayPlane p[MaxOverlaySlots];
            const u32 n = OverlayPlanes(p, MaxOverlaySlots, flip);
            for (u32 i = 0; i < n; ++i) {
                BlendSlot &b = ov[i];
                b = {};
                b.addr = p[i].dev;
                b.src = SrcDesc{ p[i].w, p[i].h, p[i].w, vic::BLK_KIND_GENERIC_16Bx2, 4, p[i].fmt, vic::CACHE_WIDTH_64Bx4, p[i].w, p[i].h };
                const u32 r = vx + (p[i].x + p[i].dw) * vw / 1280, bt = vy + (p[i].y + p[i].dh) * vh / 720;
                b.dst_l = vx + p[i].x * vw / 1280;
                b.dst_t = vy + p[i].y * vh / 720;
                b.dst_r = (r > vx + vw ? vx + vw : r) - 1;
                b.dst_b = (bt > vy + vh ? vy + vh : bt) - 1;
                b.k1 = 1023;
                if (flip) {
                    /* the output flip turns this round again: the surface is
                     * upside down (its padding on top), its place mirrored */
                    b.src.h      = ovlflip::PaddedRows(p[i].h);
                    b.src.rect_y = ovlflip::FirstRow(p[i].h);
                    const u32 top = b.dst_t;
                    b.dst_t = out.h - 1 - b.dst_b;
                    b.dst_b = out.h - 1 - top;
                }
            }
            return n;
        }

        /* host1x pushbuf: VIC_PUSH_METHOD / VIC_PUSH_BUFFER from libdrm vic.h.
         * Each entry: [INCR(0x10,2)] [method>>2] [value|reloc-placeholder]. */
        constexpr u32 Host1xIncr0x10x2 = (UINT32_C(1) << 28) | (0x10u << 16) | 2u;

        /* Word indices of the three address slots, for the reloc variant. */
        constexpr u32 CfgAddrWord = 8, DstAddrWord = 11, SrcAddrWord = 14;   /* + 1 if SETCL is emitted */

        u32 BuildCmdbuf(u32 *w, VicJob job, u32 cfg_addr, u32 dst_addr, u32 src_addr, bool set_class,
                        u32 chroma_addr = 0, const BlendSlot *slots = nullptr, u32 nslots = 0) {
            const bool has_src  = (job == VicJob::BlitSelf || job == VicJob::BlitGame || job == VicJob::BlitStrip);
            u32 n = 0;
            /* Point the channel at the VIC's register space before touching
             * METHOD_OFFSET/METHOD_DATA, which are per-class registers. */
            if (set_class) { w[n++] = vic::Host1xOpcodeSetClass(0, vic::HOST1X_CLASS_VIC, 0); }
            w[n++] = Host1xIncr0x10x2; w[n++] = vic::SET_APPLICATION_ID >> 2; w[n++] = 1;
            w[n++] = Host1xIncr0x10x2; w[n++] = vic::SET_CONTROL_PARAMS >> 2;
            w[n++] = (static_cast<u32>(sizeof(vic::VicConfigStruct) / 16)) << 16;
            /* MAP_CMD_BUFFER already handed back a device address for buffers we
             * own, so those go in directly and the submit needs no reloc list.
             * The BlitReloc variant instead leaves all three as placeholders and
             * lets nvservices patch them. */
            w[n++] = Host1xIncr0x10x2; w[n++] = vic::SET_CONFIG_STRUCT_OFFSET >> 2;
            w[n++] = cfg_addr >> 8;
            w[n++] = Host1xIncr0x10x2; w[n++] = vic::SET_OUTPUT_SURFACE_LUMA_OFFSET >> 2;
            w[n++] = dst_addr >> 8;
            /* NV12 writes two planes, so the engine needs the UV base too. */
            if (chroma_addr != 0) {
                w[n++] = Host1xIncr0x10x2; w[n++] = vic::SET_OUTPUT_SURFACE_CHROMA_U_OFFSET >> 2;
                w[n++] = chroma_addr >> 8;
            }
            if (has_src) {
                w[n++] = Host1xIncr0x10x2; w[n++] = vic::SET_SURFACE0_SLOT0_LUMA_OFFSET >> 2;
                w[n++] = src_addr >> 8;
            }
            /* v0.7.14: the overlays' surfaces, slots 1.. */
            for (u32 i = 0; has_src && i < nslots; ++i) {
                w[n++] = Host1xIncr0x10x2; w[n++] = vic::SlotLumaOffsetMethod(1 + i) >> 2;
                w[n++] = slots[i].addr >> 8;
            }
            w[n++] = Host1xIncr0x10x2; w[n++] = vic::EXECUTE >> 2; w[n++] = 1u << 8;
            return n;
        }

        void TryIndirectCapture();
        void TryDebugCapture(u32 vfd, u32 nvmap_fd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 dst_addr);

        /* NVENC, phase A: exactly what M11 did for the VIC before trusting it
         * with real work - open the channel, take its syncpoint, bind the nvmap
         * fd, and submit a command buffer that does nothing but increment that
         * syncpoint. No SETCL, no method writes, so the engine cannot be pointed
         * at a bad address and cannot hang. If the fence advances, the msenc
         * channel and submit ABI are usable and the encode config is the only
         * thing left unknown. */
        void TryNvencPhaseA(u32 nvmap_fd, u32 cmd_handle);
        void TryNvencProbe(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle);
        void TryNvjpgProbe(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle);
        void TryNvjpgDecodeControl(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle);
        void TryNvencGrcReplay(u32 nvmap_fd, u32 cmd_handle);
        void TryGrcScan();
        void TryCscSweep(u32 vfd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 dst_addr, u32 self_addr);
        void TryNvencRealFrames(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                                u32 cmd_handle, u32 vsyncpt, u32 cfg_addr);
        /* M86: why a stream ended - live mode decides what to wait for next */
        enum class StreamEnd { Done, GameGone, ViewerGone, EngineStall, Failed, Reconfigure, Disabled, Regrow };
        /* M99: attach, read one finished frame, write it as a PNG, detach */
        bool ShotStandalone();
        StreamEnd TryUvcRawStream(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                                  u32 cmd_handle, u32 vsyncpt, u32 cfg_addr, const GameSurface *geo);
        StreamEnd TryNvencStream(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                                 u32 cmd_handle, u32 vsyncpt, u32 cfg_addr, bool live = false,
                                 const GameSurface *geo = nullptr);
        void TryNvencPFrames(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                             u32 cmd_handle, u32 vsyncpt, u32 cfg_addr);
        void TryNvenc1080(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                          u32 cmd_handle, u32 vsyncpt, u32 cfg_addr);
        bool WriteSdVerified(const char *path, const u8 *src, size_t len, u8 *verify, u32 *out_fnv);
        bool WriteEngineOutputToSd(const char *path, const u8 *uncached_src, size_t len, u32 *out_fnv);

        /* ---- M82: the VIC colour matrix, measured rather than guessed -----
         * Three attempts to program RGB->YUV (M64 output matrix, M66 slot
         * matrix) produced a constant: the offset column landed and every
         * coefficient term came out as zero. The field layout matches the one
         * Ryujinx and our header agree on, so the unknown is the arithmetic -
         * what one unit of a coefficient is worth. A probe states a whole 3x4
         * matrix; RunOneJob applies it after the normal config fill. */
        struct CscProbe {
            char name[16];
            u32  where;         /* 0 none, 1 output matrix, 2 slot-0 matrix */
            u32  shift;         /* matrix_r_shift */
            s32  c[3][4];       /* row i: c[i][0..2] on inputs 0..2, c[i][3] the offset column */
        };
        constinit const CscProbe *g_csc_override = nullptr;

        /* M76: set when an engine job never completed and its channel was left
         * open. Every later engine probe in this boot refuses to run. */



        /* A VIC job handed in before the game's GPU has finished the picture it
         * reads (see Session::Capture). The engine runs its jobs in order, and
         * the console's own job for that picture - it scales a 1080p picture to
         * the 720p screen - is in front and waits for the same GPU work. Ours
         * is good only if it provably started after that work was done:
         * `proven` is set when the picture was seen whole while a job in front
         * of ours was still unfinished (or before ours was handed in). */
        struct VicEarly { u32 fence_n; u64 fence[4]; bool proven; };
        constinit VicEarly *g_vic_early = nullptr;
        /* polled while a stream's VIC job waits: the previous frame's encode */
        constinit EncodeIdleWork *g_vic_wait_idle = nullptr;

        u32 CtrlFd();
        /* every syncpoint of a present's fence reached; an unreadable one is not */
        bool GpuFenceReached(u32 n, const u64 fence[4]) {
            const u32 cfd = CtrlFd();
            if (n == 0 || n > 4 || cfd == 0) { return false; }
            for (u32 k = 0; k < n; ++k) {
                const u32 id = static_cast<u32>(fence[k] >> 32), want = static_cast<u32>(fence[k]);
                if (id == 0xFFFFFFFFu || id >= 192) { continue; }
                struct { u32 id; u32 value; } q = { id, 0 };
                u32 e = 0;
                if (R_FAILED(NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(q), sizeof(q), std::addressof(e))) || e != 0) { return false; }
                if (static_cast<s32>(q.value - want) < 0) { return false; }
            }
            return true;
        }

        struct JobCtx {
            u32 vfd, cmd_handle, syncpt;
            u32 cfg_addr, dst_addr, src_addr, src_off;
            u32 cfg_handle, dst_handle, src_handle;
            SrcDesc game_src;
            /* M83: false when dst_addr is NOT g_vic_dst_buf (nvframe/nvstream
             * write into their own arena). M82 Run H's "[nf:vic0] changed=0/65536
             * (untouched)" was this check reading g_vic_dst_buf while the VIC
             * wrote the arena - the output was fine. */
            bool out_is_dst_buf = true;
        };


        /* ---- M63: the VIC was never slow ---------------------------------
         * M59 measured 119,023 us per full-frame blit and concluded the VIC is
         * unusable as a per-frame stage. That conclusion was wrong, and it was
         * published to STATUS.md, the README and GBAtemp as a hardware finding.
         *
         * What was actually being timed, PER JOB:
         *   - ~7 LogLine calls, each fs::OpenFile + WriteFile(WriteOption::Flush)
         *     + CloseFile against the SD card. An SD flush is 5-20 ms.
         *   - NvOpen + NvClose of /dev/nvhost-ctrl.
         *   - a 65,536-iteration byte loop computing a checksum of the output,
         *     plus a poison memset of the same buffer.
         *
         * That is 35-140 ms of instrumentation around a 1-2 ms engine op. The
         * compositor starvation followed from the same cause: blocking SD I/O
         * in a tight loop, not from contention for the engine.
         *
         * g_vic_quiet turns all of it off for streaming. The diagnostic path is
         * unchanged when quiet is false, so the one-shot probes still produce
         * exactly the evidence they used to. */
        constinit u32  g_ctrl_fd       = 0;
        constinit u64  g_vic_ns_total  = 0;
        constinit u64  g_vic_ns_worst  = 0;
        constinit u32  g_vic_jobs      = 0;
        constinit u32  g_vic_timeouts  = 0;

        /* One open for the life of the process, instead of one per job. */
        u32 CtrlFd() {
            if (g_ctrl_fd == 0) {
                u32 fd = 0, e = 0;
                if (R_SUCCEEDED(NvOpen("/dev/nvhost-ctrl", std::addressof(fd), std::addressof(e))) && e == 0) {
                    g_ctrl_fd = fd;
                }
            }
            return g_ctrl_fd;
        }

        /* Program the syncpoint increment the submit already promised. Omitting
         * this is what froze the console: nvhost raised syncpoint 12's max to
         * the fence, nothing ever incremented it, and nvnflinger - which
         * composites every frame on that same VIC syncpoint - waited forever. */
        u32 AppendIncrSyncpt(u32 *w, u32 n, u32 syncpt, bool after_engine_op) {
            const u32 cond = after_engine_op ? vic::INCR_SYNCPT_COND_OP_DONE
                                             : vic::INCR_SYNCPT_COND_IMMEDIATE;
            w[n++] = vic::Host1xOpcodeNonIncr(vic::UCLASS_INCR_SYNCPT, 1);
            w[n++] = (cond << vic::INCR_SYNCPT_COND_SHIFT) | syncpt;
            return n;
        }

        /* One VIC job end to end: config, cmdbuf, submit, wait, rescue, read
         * back. Called once per VicJob so a single reboot answers which half of
         * the pipeline works. */
        /* Returns false if the engine did not complete, so the caller can stop.
         *
         * The guard below is the lesson from two console freezes: a VIC handed a
         * zero address does not fail politely, it HANGS, and a hung VIC takes the
         * compositor and the whole console with it. Every address the engine will
         * dereference is checked here, once, rather than trusted per call site. */
        bool RunOneJob(const char *stage, VicJob job, bool set_class, const JobCtx &c) {
            VicStage(stage);

            const bool needs_src = (job == VicJob::BlitSelf || job == VicJob::BlitGame || job == VicJob::BlitStrip);
            /* v0.7.14: and the overlay slots' */
            const u32 nslots = (job == VicJob::BlitStrip && g_ovl_slots != nullptr) ? (g_ovl_nslots < MaxOverlaySlots ? g_ovl_nslots : MaxOverlaySlots) : 0;
            u32 zero_slot = 0;
            for (u32 i = 0; i < nslots; ++i) { if (g_ovl_slots[i].addr == 0) { zero_slot = 1 + i; } }
            if (c.cfg_addr == 0 || c.dst_addr == 0 || (needs_src && c.src_addr == 0) || zero_slot != 0) {
                LogLine("   [%s] REFUSING to submit: cfg=0x%x dst=0x%x src=0x%x zero slot %u - a zero "
                        "address hangs the VIC and freezes the console",
                        stage, c.cfg_addr, c.dst_addr, c.src_addr, zero_slot);
                return false;
            }

            auto *cfg = reinterpret_cast<vic::VicConfigStruct *>(g_vic_cfg_buf);
            switch (job) {
                case VicJob::Fill:     FillClearConfig(cfg);            break;
                case VicJob::BlitSelf:  FillBlitConfig(cfg, SelfSrc,   SelfOut);  break;
                case VicJob::BlitGame:  FillBlitConfig(cfg, c.game_src, SelfOut); break;
                case VicJob::BlitStrip:
                    FillBlitConfig(cfg, g_strip_src, g_strip_out);
                    cfg->outputConfig.OutputFlipX = (g_strip_flip & 1) ? 1 : 0;
                    cfg->outputConfig.OutputFlipY = (g_strip_flip & 2) ? 1 : 0;
                    break;
            }
            if (g_csc_override != nullptr && g_csc_override->where != 0) {
                const CscProbe &p = *g_csc_override;
                auto s20 = [](s32 v) -> u64 { return static_cast<u64>(static_cast<u32>(v) & 0xFFFFFu); };
                cfg->outColorMatrixStruct.matrix_enable = 0;
                auto &m = (p.where == 2) ? cfg->slotStruct[0].colorMatrixStruct : cfg->outColorMatrixStruct;
                m.matrix_coeff00 = s20(p.c[0][0]); m.matrix_coeff01 = s20(p.c[0][1]); m.matrix_coeff02 = s20(p.c[0][2]); m.matrix_coeff03 = s20(p.c[0][3]);
                m.matrix_coeff10 = s20(p.c[1][0]); m.matrix_coeff11 = s20(p.c[1][1]); m.matrix_coeff12 = s20(p.c[1][2]); m.matrix_coeff13 = s20(p.c[1][3]);
                m.matrix_coeff20 = s20(p.c[2][0]); m.matrix_coeff21 = s20(p.c[2][1]); m.matrix_coeff22 = s20(p.c[2][2]); m.matrix_coeff23 = s20(p.c[2][3]);
                m.matrix_r_shift = p.shift;
                m.matrix_enable  = 1;
            }
            for (u32 i = 0; i < nslots; ++i) { FillSlot(cfg, 1 + i, g_ovl_slots[i]); }

            /* pick the OutDesc this job will actually use, so the chroma base
             * matches the config struct we just filled */
            const OutDesc &job_out = (job == VicJob::BlitStrip) ? g_strip_out : SelfOut;
            const u32 chroma_addr = vic::IsNv12(job_out.fmt) ? (c.dst_addr + Nv12LumaBytes(job_out)) : 0u;

            auto *w = reinterpret_cast<u32 *>(g_vic_cmd_buf);
            u32 words = BuildCmdbuf(w, job, c.cfg_addr, c.dst_addr, c.src_addr + c.src_off, set_class, chroma_addr,
                                    g_ovl_slots, nslots);
            const u32 rw = set_class ? 1u : 0u;   /* reloc word indices shift when SETCL leads */
            words = AppendIncrSyncpt(w, words, c.syncpt, true);

            /* Prefill with a poison pattern rather than zero. "All zero" cannot
             * distinguish "engine wrote zeros" from "engine never touched our
             * memory"; surviving 0xAB proves the latter outright. */
            const bool dst_used = !g_vic_quiet || c.out_is_dst_buf;   /* a stream's job writes to its own arena */
            if (!g_vic_quiet && c.out_is_dst_buf) { std::memset(g_vic_dst_buf, 0xAB, DstSize); }
            if (dst_used) { armDCacheFlush(g_vic_dst_buf, DstSize); }
            armDCacheFlush(g_vic_cfg_buf, VicCfgSize);
            armDCacheFlush(g_vic_cmd_buf, VicCmdSize);
            const u64 job_t0 = armTicksToNs(armGetSystemTick());

            const u32 nr = 0u;   /* relocs are inert on Horizon - always inline the addresses */

            alignas(8) u8 sb[16 + 12 + 3 * (16 + 4) + 20 + 4] = {};
            u32 off = 0;
            auto put = [&](u32 v) { std::memcpy(sb + off, std::addressof(v), 4); off += 4; };

            put(1); put(nr); put(1); put(1);
            put(c.cmd_handle); put(0); put(words);
            put(c.syncpt); put(1); put(0); put(0); put(0);
            const u32 fence_off = off; put(0);
            const u32 sz = off;

            const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;
            u32 nverr = 0, fence_val = 0;
            VicEarly *const ve = g_vic_quiet ? g_vic_early : nullptr;
            if (ve != nullptr && GpuFenceReached(ve->fence_n, ve->fence)) { ve->proven = true; }   /* whole before the job exists */
            ::Result rc = NvIoctl(c.vfd, req, sb, sz, std::addressof(nverr));
            std::memcpy(std::addressof(fence_val), sb + fence_off, 4);
            if (!g_vic_quiet) {
                LogLine("   [%s] setcl=%d words=%u cmd[0..3]=%08x %08x %08x %08x",
                        stage, static_cast<int>(set_class), words, w[0], w[1], w[2], w[3]);
                LogLine("   [%s] req=0x%08x sz=%u nr=%u rc=0x%x nverr=%u -> fence=%u",
                        stage, req, sz, nr, rc, nverr, fence_val);
            }
            if (R_FAILED(rc) || nverr != 0) { LogLine("   [%s] SUBMIT REJECTED", stage); return false; }

            /* Read the cmdbuf back: nvservices patches reloc targets in place,
             * so these words now hold the addresses the engine would be given. */
            armDCacheFlush(g_vic_cmd_buf, VicCmdSize);
            if (!g_vic_quiet) LogLine("   [%s] resolved addrs: cfg=0x%08x dst=0x%08x src=0x%08x (<<8: 0x%x 0x%x 0x%x)",
                    stage, w[CfgAddrWord + rw], w[DstAddrWord + rw],
                    (job == VicJob::Fill) ? 0u : w[SrcAddrWord + rw],
                    w[CfgAddrWord + rw] << 8, w[DstAddrWord + rw] << 8,
                    (job == VicJob::Fill) ? 0u : (w[SrcAddrWord + rw] << 8));

            bool completed = false;
            const u32 cfd = CtrlFd();       /* opened once, never closed per job */
            if (cfd != 0 && ve != nullptr && !ve->proven) {
                /* Polled, never the wait ioctl: each look reads the game's
                 * fence first and our syncpoint second. Whole at the first
                 * read and a job in front of ours unfinished at the second
                 * (our job's one increment makes it fence_val, so less than
                 * fence_val - 1 means one before it has not ended): ours had
                 * not started when the picture was whole. */
                struct { u32 id; u32 value; } r = { c.syncpt, 0 };
                u32 e2 = 0;
                const u64 pw0 = armTicksToNs(armGetSystemTick());
                for (;;) {
                    const bool whole = GpuFenceReached(ve->fence_n, ve->fence);
                    r.value = 0;
                    NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                    if (whole && static_cast<s32>(r.value - (fence_val - 1)) < 0) { ve->proven = true; }
                    completed = (r.value >= fence_val);
                    if (completed || ve->proven || armTicksToNs(armGetSystemTick()) - pw0 > UINT64_C(500000000)) { break; }
                    os::SleepThread(TimeSpan::FromMicroSeconds(100));
                }
            }
            if (cfd != 0) {
                struct { u32 id; u32 thresh; u32 timeout; } a = { c.syncpt, fence_val, 100 };
                nverr = 0;
                rc = NvIoctl(cfd, NvHostIocCtrlSyncptWait, std::addressof(a), sizeof(a), std::addressof(nverr));
                struct { u32 id; u32 value; } r = { c.syncpt, 0 };
                u32 e2 = 0;
                NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                completed = (r.value >= fence_val);

                /* M63b: SYNCPT_WAIT returns before the threshold is met. The
                 * loud path only ever "worked" because ~15 ms of SD-flushing log
                 * calls sat between the submit and this read, giving the engine
                 * time to finish - the bench made that obvious the moment the
                 * logging went away (warm-up OK, then 1/60 and 0/60).
                 *
                 * Poll instead. This does not depend on the wait ioctl's
                 * semantics, and the elapsed time it reports IS the engine time,
                 * which is the number M59 never actually measured. */
                if (!completed) {
                    /* v0.7.1: 300 polls (~30-60 ms) were not enough when the
                     * compositor shares the VIC - Minecraft in ReverseNX's docked
                     * mode took up to 450 ms - and a miss ended the stream.
                     * A stream waits up to ~0.5 s; the one-shot probe as before. */
                    /* v0.7.27 (#98): the one-shot probe waits as long too -
                     * Dragon Quest XI docked kept the VIC busy 45 ms past the
                     * probe's ~45 ms, the probe "rescued" syncpoint 12 and the
                     * console hung a few seconds later */
                    const u32 spins = 5000;
                    for (u32 spin = 0; spin < spins && !completed; ++spin) {
                        /* a stream's job behind the console's own can wait a whole
                         * frame: the previous frame's encode is sent meanwhile */
                        if (g_vic_quiet && g_vic_wait_idle != nullptr) { g_vic_wait_idle->Poll(); }
                        os::SleepThread(TimeSpan::FromMicroSeconds(100));
                        r.value = 0;
                        NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                        completed = (r.value >= fence_val);
                    }
                    if (!completed) { ++g_vic_timeouts; }
                }
                if (!g_vic_quiet) {
                    LogLine("   [%s] WAIT nverr=%u  syncpt=%u (want >= %u)%s",
                            stage, nverr, r.value, fence_val,
                            completed ? "  OP_DONE fired" : "  ENGINE DID NOT COMPLETE");
                }

                /* Never leave a shared syncpoint short of its declared max.
                 *
                 * M63b: NOT in quiet mode. This ran 59 times in the bench, each
                 * pushing up to 64 manual increments into syncpoint 12 - the one
                 * nvnflinger composites on. Thousands of spurious increments
                 * into the compositor's syncpoint is almost certainly what froze
                 * the game, and it is a far worse failure than leaving a fence
                 * short. A one-shot probe can still rescue; a loop must not. */
                /* v0.7.27 (#98): never - not the probe either. A job that is
                 * only late finishes and increments by itself; one that never
                 * finishes leaves the engine stuck whatever we add, and the
                 * increments end the compositor's own waits early (a console
                 * hang on Dragon Quest XI). The caller stops engine work. */
                if (!completed && !g_vic_quiet) { LogLine("   [%s] left as it is: no manual syncpoint increments (v0.7.27)", stage); }
                /* cfd is process-wide now - closing it here is what cost a
                 * device open/close on every single job */
            }
            {
                const u64 dt = armTicksToNs(armGetSystemTick()) - job_t0;
                g_vic_ns_total += dt; ++g_vic_jobs;
                if (dt > g_vic_ns_worst) { g_vic_ns_worst = dt; }
            }

            /* The VIC wrote through the device side; our cache still holds the
             * zeros we just stored. Without this invalidate the read-back is
             * guaranteed to look empty no matter what the engine did. */
            if (dst_used) { armDCacheFlush(g_vic_dst_buf, DstSize); }
            if (g_vic_quiet) { return completed; }
            if (!c.out_is_dst_buf) {
                LogLine("   [%s] output went to a caller-owned buffer at %#x - the caller checks and saves it", stage, c.dst_addr);
                return completed;
            }

            u32 sum = 0, changed = 0;
            for (u32 i = 0; i < DstSize; i++) {
                sum += g_vic_dst_buf[i];
                if (g_vic_dst_buf[i] != 0xAB) { changed++; }
            }
            char hex[3 * 32 + 1];
            int k = 0;
            for (u32 i = 0; i < 32; i++) { k += std::snprintf(hex + k, sizeof(hex) - k, "%02x ", g_vic_dst_buf[i]); }
            LogLine("   [%s] dst sum32=%u changed=%u/%u  %s", stage, sum, changed, DstSize,
                    (changed > 0) ? "*** ENGINE WROTE OUR MEMORY ***"
                                  : "(untouched - poison 0xAB intact)");
            LogLine("   [%s] dst[0..32]: %s", stage, hex);
            const u8 *mid = g_vic_dst_buf + (DstH / 2) * DstPitch;
            LogLine("   [%s] row %u: %02x %02x %02x %02x %02x %02x %02x %02x",
                    stage, DstH / 2, mid[0], mid[1], mid[2], mid[3], mid[4], mid[5], mid[6], mid[7]);
            return completed;
        }

        /* ---- M82: the colour-matrix probe sweep ---------------------------
         * Source: a 64x64 card in our own buffer, 16 flat 16x16 patches, bytes
         * R,G,B,A in memory - the game's order - declared A8R8G8B8 exactly as
         * the game path declares it, so what the fit finds applies to game
         * frames unchanged. Output: NV12, pitch. Flat patches make the chroma
         * subsampling filter irrelevant: the PC reads each patch's centre and
         * fits every plane as a*R + b*G + c*B + d over the 16 patches.
         *
         * The probes separate the unknowns one at a time:
         *   none        the known pass-through (M67: luma = B, U = R, V = G)
         *   out_k8..k19 one coefficient per row, 2^8 to 2^19-1, shift 0: which
         *               scale gives a gain of 1 is what a coefficient unit is
         *               worth, and row i -> plane / input i -> channel falls out
         *   out_k16_s8  whether matrix_r_shift divides the products too
         *   out_off     the offset column alone: its unit
         *   out_neg     a negative coefficient: is it two's complement?
         *   out_dense   all nine coefficients distinct: is every field where
         *               the struct says?
         *   slot_k16    the slot-side matrix under the same law?
         *   m64_bt601   M64's exact matrix: the harness must reproduce M64's
         *               constant output, or it is not measuring the same thing
         * Pure arithmetic in a VIC job on our own buffers: nothing here can
         * hand the engine a bad address. */
        constexpr u32 CscW = 64, CscH = 64, CscStridePx = 256;
        constexpr s32 K8 = 1 << 8, K11 = 1 << 11, K12 = 1 << 12, K16 = 1 << 16, K19 = (1 << 19) - 1;
        constexpr CscProbe CscProbes[] = {
            { "none",       0, 0, {} },
            { "out_k8",     1, 0, { { K8, 0, 0, 0 },  { 0, K8, 0, 0 },  { 0, 0, K8, 0 } } },
            { "out_k12",    1, 0, { { K12, 0, 0, 0 }, { 0, K12, 0, 0 }, { 0, 0, K12, 0 } } },
            { "out_k16",    1, 0, { { K16, 0, 0, 0 }, { 0, K16, 0, 0 }, { 0, 0, K16, 0 } } },
            { "out_k19",    1, 0, { { K19, 0, 0, 0 }, { 0, K19, 0, 0 }, { 0, 0, K19, 0 } } },
            { "out_k16_s8", 1, 8, { { K16, 0, 0, 0 }, { 0, K16, 0, 0 }, { 0, 0, K16, 0 } } },
            { "out_off",    1, 0, { { 0, 0, 0, 256 }, { 0, 0, 0, 512 }, { 0, 0, 0, 768 } } },
            { "out_neg",    1, 0, { { K16, 0, 0, 0 }, { 0, -K16, 0, 768 }, { 0, 0, K16, 0 } } },
            { "out_dense",  1, 0, { { 1 * K11, 2 * K11, 3 * K11, 0 }, { 4 * K11, 5 * K11, 6 * K11, 0 }, { 7 * K11, 8 * K11, 9 * K11, 0 } } },
            { "slot_k16",   2, 0, { { K16, 0, 0, 0 }, { 0, K16, 0, 0 }, { 0, 0, K16, 0 } } },
            { "m64_bt601",  1, 8, { { 66, 129, 25, 4096 }, { -38, -74, 112, 32768 }, { 112, -94, -18, 32768 } } },
            /* M83: the production matrix, measured on the card (tools/vic_csc.py
             * checks it against the float BT.709 conversion) */
            { "bt709",      1, vic_csc::Shift, {
                { vic_csc::Bt709[0][0], vic_csc::Bt709[0][1], vic_csc::Bt709[0][2], vic_csc::Bt709[0][3] },
                { vic_csc::Bt709[1][0], vic_csc::Bt709[1][1], vic_csc::Bt709[1][2], vic_csc::Bt709[1][3] },
                { vic_csc::Bt709[2][0], vic_csc::Bt709[2][1], vic_csc::Bt709[2][2], vic_csc::Bt709[2][3] } } },
        };
        constexpr u32 CscNumProbes = sizeof(CscProbes) / sizeof(CscProbes[0]);
        /* the 16 patch colours, R,G,B: the corners of the {40,200} cube, grey,
         * and seven mixed colours, so the per-plane fit is well conditioned */
        constexpr u8 CscPatch[16][3] = {
            {  40,  40,  40 }, { 200,  40,  40 }, {  40, 200,  40 }, {  40,  40, 200 },
            { 200, 200,  40 }, { 200,  40, 200 }, {  40, 200, 200 }, { 200, 200, 200 },
            { 120, 120, 120 }, { 200, 120,  40 }, {  40, 200, 120 }, { 120,  40, 200 },
            { 160,  80, 200 }, {  80, 160,  40 }, { 200, 200, 120 }, {  60, 100, 160 },
        };
        struct __attribute__((packed)) CscFileHdr { u32 magic, version, count, w, h, src_fmt, out_fmt, reserved; };
        struct __attribute__((packed)) CscFileRec { char name[16]; u32 where, shift; s32 c[3][4]; u32 completed; };
        static_assert(sizeof(CscFileHdr) == 32 && sizeof(CscFileRec) == 76, "must match tools/vic_csc.py");
        constexpr size_t CscRecBytes = sizeof(CscFileRec) + CscW * CscH * 3 / 2;
        constexpr size_t CscFileBytes = sizeof(CscFileHdr) + CscW * CscH * 4 + CscNumProbes * CscRecBytes;
        static_assert(CscStridePx * 4 * CscH <= VicSrcSize, "the card must fit our source buffer");
        static_assert(CscStridePx * CscH * 3 / 2 <= DstSize, "the output must fit what RunOneJob poisons and flushes");

        void TryCscSweep(u32 vfd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 dst_addr, u32 self_addr) {
            VicStage("csc:1");
            LogLine("   ---- VIC COLOUR-MATRIX PROBES (M82/M83): %u jobs on a 64x64 card we own ----", CscNumProbes);
            if (g_stage_buf == nullptr || 2 * ((CscFileBytes + 0xFFF) & ~static_cast<size_t>(0xFFF)) > StreamStageSize
                || g_ind_size < FbBlockRowStage + StreamStageSize) {
                LogLine("   csc: no stage buffer - not running");
                return;
            }
            /* the card: bytes R,G,B,A per pixel, like the game's surface */
            for (u32 y = 0; y < CscH; ++y) {
                u8 *row = g_vic_src_buf + y * CscStridePx * 4;
                for (u32 x = 0; x < CscW; ++x) {
                    const u8 *c = CscPatch[(y / 16) * 4 + (x / 16)];
                    row[x * 4 + 0] = c[0]; row[x * 4 + 1] = c[1]; row[x * 4 + 2] = c[2]; row[x * 4 + 3] = 0xFF;
                }
            }
            armDCacheFlush(g_vic_src_buf, VicSrcSize);

            u8 *const f = g_stage_buf;
            const CscFileHdr hdr = { 0x43534356u /* "VCSC" */, 1, CscNumProbes, CscW, CscH,
                                     vic::PIXFMT_A8R8G8B8, vic::PIXFMT_Y8_U8V8_N420, 0 };
            std::memcpy(f, std::addressof(hdr), sizeof(hdr));
            size_t off = sizeof(hdr);
            for (u32 y = 0; y < CscH; ++y) { std::memcpy(f + off, g_vic_src_buf + y * CscStridePx * 4, CscW * 4); off += CscW * 4; }

            const JobCtx ctx{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr, self_addr, 0, 0, 0, 0, SelfSrc };
            u32 n_ok = 0;
            for (u32 i = 0; i < CscNumProbes; ++i) {
                const CscProbe &p = CscProbes[i];
                g_strip_src = SrcDesc{ CscW, CscH, CscStridePx, vic::BLK_KIND_PITCH, 0, vic::PIXFMT_A8R8G8B8,
                                       vic::CACHE_WIDTH_64Bx4, CscW, CscH };
                g_strip_out = OutDesc{ CscW, CscH, CscStridePx, vic::PIXFMT_Y8_U8V8_N420 };
                g_csc_override = std::addressof(p);
                char stage[32];
                std::snprintf(stage, sizeof(stage), "csc:%s", p.name);
                const bool ok = RunOneJob(stage, VicJob::BlitStrip, true, ctx);
                g_csc_override = nullptr;
                if (ok) { ++n_ok; }

                CscFileRec rec = {};
                std::memcpy(rec.name, p.name, sizeof(rec.name));
                rec.where = p.where; rec.shift = p.shift; rec.completed = ok ? 1 : 0;
                std::memcpy(rec.c, p.c, sizeof(rec.c));
                std::memcpy(f + off, std::addressof(rec), sizeof(rec)); off += sizeof(rec);
                /* g_vic_dst_buf is uncached: these reads see what the engine wrote */
                const u8 *yp = g_vic_dst_buf, *uvp = g_vic_dst_buf + CscStridePx * CscH;
                for (u32 y = 0; y < CscH; ++y)     { std::memcpy(f + off, yp + y * CscStridePx, CscW); off += CscW; }
                for (u32 y = 0; y < CscH / 2; ++y) { std::memcpy(f + off, uvp + y * CscStridePx, CscW); off += CscW; }
                /* the centre of patch 7 (white-ish 200,200,200) and patch 1 (red), for the log */
                const u32 cy = 16 * 1 + 8, cx7 = 16 * 3 + 8, cx1 = 16 * 1 + 8;
                LogLine("   csc[%-10s] %s  patch(200,200,200): Y=%u U=%u V=%u  patch(200,40,40): Y=%u U=%u V=%u",
                        p.name, ok ? "done" : "DID NOT COMPLETE",
                        yp[cy * CscStridePx + cx7], uvp[(cy / 2) * CscStridePx + (cx7 & ~1u)], uvp[(cy / 2) * CscStridePx + (cx7 & ~1u) + 1],
                        yp[8 * CscStridePx + cx1], uvp[4 * CscStridePx + (cx1 & ~1u)], uvp[4 * CscStridePx + (cx1 & ~1u) + 1]);
                if (!ok) { LogLine("   csc: stopping at the first job that did not complete"); break; }
            }
            u32 fnv = 0;
            const size_t slot = (off + 0xFFF) & ~static_cast<size_t>(0xFFF);
            WriteSdVerified("sdmc:/vic-csc.bin", f, off, f + slot, std::addressof(fnv));
            LogLine("   csc: %u of %u probes completed; %zu B -> sdmc:/vic-csc.bin (decode: tools/vic_csc.py)", n_ok, CscNumProbes, off);
            VicStage("csc:done");
        }

        /* The same cards with the output flipped upside down: does the flip
         * mirror slot 1's place and picture too, and does its source rect
         * start where told? Slot 1: the 16 rows of the overlay card from row 8
         * (8 black, 8 white) at the top of the output. Flipped they must come
         * out at the bottom, black last. If not, a game that presents upside
         * down gets no overlays, as before. */
        void OverlayFlipCheck(const JobCtx &ctx, BlendSlot b) {
            constexpr u32 H = 32, Stride = 256;
            b.src.rect_y = 8;
            b.src.rect_h = 16;
            b.dst_t = 0;
            b.dst_b = 15;
            g_ovl_slots = std::addressof(b);
            g_ovl_nslots = 1;
            g_strip_flip = 2;
            std::memset(g_vic_dst_buf, 0xAB, DstSize);
            const bool done = RunOneJob("ovl:flip", VicJob::BlitStrip, true, ctx);
            g_strip_flip = 0;
            g_ovl_slots = nullptr;
            g_ovl_nslots = 0;
            /* the red byte in the middle of rows 4 (background), 12 (too), 20 (white), 28 (black) */
            u8 v[4];
            for (u32 i = 0; i < 4; ++i) { v[i] = g_vic_dst_buf[(i * (H / 4) + 4) * Stride * 4 + 32 * 4]; }
            auto near = [](u32 a, u32 want) { return (a > want ? a - want : want - a) <= 3; };
            g_ovl_flip_ok = done && near(v[0], 40) && near(v[1], 40) && near(v[2], 255) && near(v[3], 0);
            LogLine("   overlays: flip check %s - rows %02x %02x %02x %02x (want 28 28 ff 00)%s",
                    !done ? "DID NOT COMPLETE" : (g_ovl_flip_ok ? "passed" : "FAILED"), v[0], v[1], v[2], v[3],
                    g_ovl_flip_ok ? "" : " - no overlays over games that present upside down");
        }

        /* ---- v0.7.14: the overlays' blend check ----------------------------
         * Before overlays are blended into the stream, one VIC job on cards we
         * own checks what they rely on: the format the stream reads game
         * frames in (A8R8G8B8 here: memory bytes R,G,B,A) takes alpha from
         * the last byte, as the overlays store it, and slot 1 lands over
         * slot 0 with straight alpha. The blend card (ovl2,
         * logs/v0714-ovl2-run1) found the VIC blends that way whatever the
         * factor fields say, and that format 33 reads alpha from the first
         * byte. Overlay bands, 8 rows each: transparent, opaque black, opaque
         * white, half-transparent white. */
        bool OverlayBlendCheck(u32 vfd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 dst_addr, u32 self_addr) {
            constexpr u32 W = 64, H = 32, Stride = 256;
            constexpr size_t Surf = Stride * 4 * H;
            static_assert(2 * Surf <= VicSrcSize && Surf <= DstSize);
            constexpr u8 Band[4][4] = { { 0, 0, 0, 0 }, { 0, 0, 0, 255 }, { 255, 255, 255, 255 }, { 255, 255, 255, 128 } };
            constexpr u8 Bg[3] = { 40, 120, 200 };
            u8 *const s0 = g_vic_src_buf, *const s1 = g_vic_src_buf + Surf;
            std::memset(g_vic_src_buf, 0, 2 * Surf);
            for (u32 y = 0; y < H; ++y) {
                for (u32 x = 0; x < W; ++x) {
                    u8 *p = s0 + y * Stride * 4 + x * 4;
                    p[0] = Bg[0]; p[1] = Bg[1]; p[2] = Bg[2]; p[3] = 255;
                    std::memcpy(s1 + y * Stride * 4 + x * 4, Band[y / 8], 4);
                }
            }
            armDCacheFlush(g_vic_src_buf, VicSrcSize);
            const SrcDesc card{ W, H, Stride, vic::BLK_KIND_PITCH, 0, vic::PIXFMT_A8R8G8B8, vic::CACHE_WIDTH_64Bx4, W, H };
            g_strip_src = card;
            g_strip_out = OutDesc{ W, H, Stride, vic::PIXFMT_A8R8G8B8 };
            g_strip_flip = 0;
            BlendSlot b = {};
            b.addr = self_addr + static_cast<u32>(Surf);
            b.src = card;
            b.dst_r = W - 1; b.dst_b = H - 1;
            b.k1 = 1023;
            g_ovl_slots = std::addressof(b);
            g_ovl_nslots = 1;
            std::memset(g_vic_dst_buf, 0xAB, DstSize);
            const JobCtx ctx{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr, self_addr, 0, 0, 0, 0, SelfSrc };
            const bool done = RunOneJob("ovl:check", VicJob::BlitStrip, true, ctx);
            g_ovl_slots = nullptr;
            g_ovl_nslots = 0;
            const u8 *o[4];
            for (u32 band = 0; band < 4; ++band) { o[band] = g_vic_dst_buf + (band * 8 + 4) * Stride * 4 + 32 * 4; }
            auto near = [](u32 v, u32 want, u32 tol) { return (v > want ? v - want : want - v) <= tol; };
            bool ok = done;
            for (u32 c = 0; c < 3; ++c) {
                ok = ok && near(o[0][c], Bg[c], 3)                                  /* transparent: the background */
                        && near(o[1][c], 0, 3)                                      /* opaque black */
                        && near(o[2][c], 255, 3)                                    /* opaque white */
                        && near(o[3][c], (255 * 128 + Bg[c] * 127) / 255, 4);       /* half white, straight alpha */
            }
            LogLine("   overlays: blend check %s - transparent %02x%02x%02x (bg %02x%02x%02x), black %02x%02x%02x, white %02x%02x%02x, half %02x%02x%02x",
                    !done ? "DID NOT COMPLETE" : (ok ? "passed" : "FAILED"),
                    o[0][0], o[0][1], o[0][2], Bg[0], Bg[1], Bg[2], o[1][0], o[1][1], o[1][2], o[2][0], o[2][1], o[2][2], o[3][0], o[3][1], o[3][2]);
            if (ok) { OverlayFlipCheck(ctx, b); }
            return ok;
        }

#if SFT_OVL_PROBE
        /* ---- v0.7.14 ovl2: the blend card ---------------------------------
         * Does the VIC blend a second slot over the first, and with which
         * factors? Slot 0: a 64x32 background card; slot 1: an overlay card of
         * eight 4-row bands with known alphas (the decoded overlays are
         * premultiplied, logs/v0714-ovl1-run1/decoded). One job per variant,
         * output RGBA (pitch), every variant's output saved for the PC
         * (tools/vic_blend.py). All buffers are ours, every address non-zero.
         * Once a boot with config/switch-frame-tap/probe-blend.txt; a marker
         * file stops it running again after a boot it did not finish. */
        constexpr u32 BcW = 64, BcH = 32, BcStridePx = 256;
        constexpr size_t BcSurfBytes = BcStridePx * 4 * BcH;          /* 32 KB */
        static_assert(2 * BcSurfBytes <= VicSrcSize, "both cards fit our source buffer");
        static_assert(BcSurfBytes <= DstSize, "the output fits what RunOneJob flushes");
        constexpr u8 BcBand[8][4] = {
            {   0,   0,   0,   0 },   /* transparent: the background */
            { 255, 255, 255, 255 },   /* opaque white */
            { 128, 128, 128, 128 },   /* 50 % white */
            {  64,   0,   0,  64 },   /* 25 % red */
            {   0,   0,   0, 128 },   /* 50 % black: the background halved */
            { 255,   0,   0,   0 },   /* colour with alpha 0: added (premultiplied) or dropped (straight) */
            {   0,   0,   0, 255 },   /* opaque black: is alpha byte 3? */
            { 192,  96,  48, 192 },   /* 75 % orange */
        };
        struct BcVariant { char name[16]; u32 k1; u8 src_c, dst_c, src_a, dst_a; bool enable, constant_alpha, slot0_factors, scaled, block_linear; };
        constexpr BcVariant BcVariants[] = {
            { "off",        0,    0, 0, 0, 0, false, false, false, false, false },
            { "zero",       0,    0, 0, 0, 0, true,  false, false, false, false },
            { "premul",     1023, vic::BLEND_SRCFACTC_K1, vic::BLEND_DSTFACTC_NEG_K1_TIMES_SRC,
                                  vic::BLEND_SRCFACTA_K1, vic::BLEND_DSTFACTA_NEG_K1_TIMES_SRC, true, false, false, false, false },
            { "straight",   1023, vic::BLEND_SRCFACTC_K1_TIMES_SRC, vic::BLEND_DSTFACTC_NEG_K1_TIMES_SRC,
                                  vic::BLEND_SRCFACTA_K1, vic::BLEND_DSTFACTA_NEG_K1_TIMES_SRC, true, false, false, false, false },
            { "premul_s0",  1023, vic::BLEND_SRCFACTC_K1, vic::BLEND_DSTFACTC_NEG_K1_TIMES_SRC,
                                  vic::BLEND_SRCFACTA_K1, vic::BLEND_DSTFACTA_NEG_K1_TIMES_SRC, true, false, true,  false, false },
            { "constant",   1023, vic::BLEND_SRCFACTC_K1, vic::BLEND_DSTFACTC_NEG_K1_TIMES_SRC,
                                  vic::BLEND_SRCFACTA_K1, vic::BLEND_DSTFACTA_NEG_K1_TIMES_SRC, true, true,  false, false, false },
            { "premul_x1.5", 1023, vic::BLEND_SRCFACTC_K1, vic::BLEND_DSTFACTC_NEG_K1_TIMES_SRC,
                                  vic::BLEND_SRCFACTA_K1, vic::BLEND_DSTFACTA_NEG_K1_TIMES_SRC, true, false, false, true,  false },
            { "premul_bl",  1023, vic::BLEND_SRCFACTC_K1, vic::BLEND_DSTFACTC_NEG_K1_TIMES_SRC,
                                  vic::BLEND_SRCFACTA_K1, vic::BLEND_DSTFACTA_NEG_K1_TIMES_SRC, true, false, false, false, true  },
        };
        constexpr u32 BcNumVariants = sizeof(BcVariants) / sizeof(BcVariants[0]);
        struct __attribute__((packed)) BcFileHdr { u32 magic, version, count, w, h, reserved[3]; };
        struct __attribute__((packed)) BcFileRec { char name[16]; u32 completed, enable, constant_alpha, slot0_factors, scaled, block_linear; u8 k1_lo, k1_hi, src_c, dst_c, src_a, dst_a, pad[2]; };
        static_assert(sizeof(BcFileHdr) == 32 && sizeof(BcFileRec) == 48, "must match tools/vic_blend.py");
        constexpr size_t BcFileBytes = sizeof(BcFileHdr) + 2 * BcW * BcH * 4 + BcNumVariants * (sizeof(BcFileRec) + BcW * BcH * 4);
        constexpr const char *BcTrigger = "sdmc:/config/switch-frame-tap/probe-blend.txt";
        constexpr const char *BcMarker  = "sdmc:/config/switch-frame-tap/probe/blend-running.txt";

        bool FileThere(const char *path) {
            fs::DirectoryEntryType t;
            return R_SUCCEEDED(fs::GetEntryType(std::addressof(t), path));
        }

        /* the block-linear offset of byte x of row y (64-byte x 8-row GOBs,
         * 2^blk_h GOBs to a block; rows < 8 << blk_h only, one block row) */
        u32 BcBlOffset(u32 xbyte, u32 y, u32 blk_h_log2) {
            const u32 block_sz = 512u << blk_h_log2;
            const u32 gob_y = y / 8, yy = y % 8, xb = xbyte % 64;
            return (xbyte / 64) * block_sz + gob_y * 512 + (xb / 32) * 256 + (yy / 2) * 64 + ((xb % 32) / 16) * 32 + (yy % 2) * 16 + (xb % 16);
        }

        void TryBlendCard(u32 vfd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 dst_addr, u32 self_addr) {
            if (!FileThere(BcTrigger)) { return; }
            static_cast<void>(fs::CreateDirectory("sdmc:/config/switch-frame-tap/probe"));
            if (FileThere(BcMarker)) {
                LogLine("   blend card: it did not finish on an earlier boot (%s) - not running it again", BcMarker);
                return;
            }
            /* the dmnt:cht bounce: free until the stream reads through it */
            u8 *const f = g_vic_heap != 0 ? reinterpret_cast<u8 *>(g_vic_heap + VicBounceOff) : nullptr;
            if (f == nullptr || 2 * ((BcFileBytes + 0xFFF) & ~static_cast<size_t>(0xFFF)) > VicBounceSize) {
                LogLine("   blend card: no room to assemble its file - not running");
                return;
            }
            static_cast<void>(fs::CreateFile(BcMarker, 0));
            VicStage("blend:1");
            LogLine("   ---- VIC BLEND CARD (ovl2): %u jobs, slot 1 over slot 0 on %ux%u cards we own ----", BcNumVariants, BcW, BcH);

            u8 *const s0 = g_vic_src_buf, *const s1 = g_vic_src_buf + BcSurfBytes;
            const u32 s1_addr = self_addr + static_cast<u32>(BcSurfBytes);
            /* background: R rises left to right, B falls, G rises downwards */
            std::memset(g_vic_src_buf, 0, 2 * BcSurfBytes);
            for (u32 y = 0; y < BcH; ++y) {
                for (u32 x = 0; x < BcW; ++x) {
                    u8 *p = s0 + y * BcStridePx * 4 + x * 4;
                    p[0] = static_cast<u8>(x * 4); p[1] = static_cast<u8>(64 + y * 4); p[2] = static_cast<u8>(255 - x * 4); p[3] = 255;
                }
            }
            auto paint_pitch = [&]() {
                std::memset(s1, 0, BcSurfBytes);
                for (u32 y = 0; y < BcH; ++y) {
                    for (u32 x = 0; x < BcW; ++x) { std::memcpy(s1 + y * BcStridePx * 4 + x * 4, BcBand[y / 4], 4); }
                }
            };
            paint_pitch();

            const BcFileHdr hdr = { 0x434C4256u /* "VBLC" */, 1, BcNumVariants, BcW, BcH, {} };
            std::memcpy(f, std::addressof(hdr), sizeof(hdr));
            size_t off = sizeof(hdr);
            for (u32 y = 0; y < BcH; ++y) { std::memcpy(f + off, s0 + y * BcStridePx * 4, BcW * 4); off += BcW * 4; }
            for (u32 y = 0; y < BcH; ++y) { std::memcpy(f + off, s1 + y * BcStridePx * 4, BcW * 4); off += BcW * 4; }

            const JobCtx ctx{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr, self_addr, 0, 0, 0, 0, SelfSrc };
            const SrcDesc pitch_src{ BcW, BcH, BcStridePx, vic::BLK_KIND_PITCH, 0, vic::PIXFMT_A8B8G8R8, vic::CACHE_WIDTH_64Bx4, BcW, BcH };
            u32 n_ok = 0;
            for (u32 i = 0; i < BcNumVariants; ++i) {
                const BcVariant &v = BcVariants[i];
                if (v.block_linear) {
                    /* the overlay card again, block-linear with 16-GOB blocks, as
                     * the overlays' own buffers are */
                    std::memset(s1, 0, BcSurfBytes);
                    for (u32 y = 0; y < BcH; ++y) {
                        for (u32 x = 0; x < BcW; ++x) {
                            for (u32 b = 0; b < 4; ++b) { s1[BcBlOffset(x * 4 + b, y, 4)] = BcBand[y / 4][b]; }
                        }
                    }
                }
                armDCacheFlush(g_vic_src_buf, VicSrcSize);
                g_strip_src = pitch_src;
                g_strip_out = OutDesc{ BcW, BcH, BcStridePx, vic::PIXFMT_A8B8G8R8 };
                g_strip_flip = 0;
                BlendSlot b = {};
                b.addr = s1_addr;
                b.src = v.block_linear ? SrcDesc{ BcW, BcH, BcW, vic::BLK_KIND_GENERIC_16Bx2, 4, vic::PIXFMT_A8B8G8R8, vic::CACHE_WIDTH_64Bx4, BcW, BcH }
                                       : pitch_src;
                if (v.scaled) { b.src.rect_w = 32; b.src.rect_h = 16; b.dst_l = 0; b.dst_t = 0; b.dst_r = 47; b.dst_b = 23; }
                else          { b.dst_l = 0; b.dst_t = 0; b.dst_r = BcW - 1; b.dst_b = BcH - 1; }
                b.k1 = v.k1; b.src_c = v.src_c; b.dst_c = v.dst_c; b.src_a = v.src_a; b.dst_a = v.dst_a;
                b.constant_alpha = v.constant_alpha; b.slot0_factors = v.slot0_factors;
                g_ovl_slots = std::addressof(b);
                g_ovl_nslots = v.enable ? 1 : 0;
                std::memset(g_vic_dst_buf, 0xAB, DstSize);   /* poison: an untouched output stays 0xAB */
                char stage[32];
                std::snprintf(stage, sizeof(stage), "blend:%s", v.name);
                const bool ok = RunOneJob(stage, VicJob::BlitStrip, true, ctx);
                g_ovl_slots = nullptr;
                g_ovl_nslots = 0;
                if (ok) { ++n_ok; }

                BcFileRec rec = {};
                std::memcpy(rec.name, v.name, sizeof(rec.name));
                rec.completed = ok ? 1 : 0; rec.enable = v.enable; rec.constant_alpha = v.constant_alpha;
                rec.slot0_factors = v.slot0_factors; rec.scaled = v.scaled; rec.block_linear = v.block_linear;
                rec.k1_lo = static_cast<u8>(v.k1 & 0xFF); rec.k1_hi = static_cast<u8>(v.k1 >> 8);
                rec.src_c = v.src_c; rec.dst_c = v.dst_c; rec.src_a = v.src_a; rec.dst_a = v.dst_a;
                std::memcpy(f + off, std::addressof(rec), sizeof(rec)); off += sizeof(rec);
                /* g_vic_dst_buf is uncached: these reads see what the engine wrote */
                for (u32 y = 0; y < BcH; ++y) { std::memcpy(f + off, g_vic_dst_buf + y * BcStridePx * 4, BcW * 4); off += BcW * 4; }
                /* column 32 of each band's second row, for the log */
                char line[8 * 16 + 1];
                int k = 0;
                for (u32 band = 0; band < 8; ++band) {
                    const u8 *p = g_vic_dst_buf + (band * 4 + 1) * BcStridePx * 4 + 32 * 4;
                    k += std::snprintf(line + k, sizeof(line) - k, " %02x%02x%02x%02x", p[0], p[1], p[2], p[3]);
                }
                LogLine("   blend[%-11s] %s:%s", v.name, ok ? "done" : "DID NOT COMPLETE", line);
                if (!ok) { LogLine("   blend card: stopping at the first job that did not complete"); break; }
            }
            u32 fnv = 0;
            const size_t slot = (off + 0xFFF) & ~static_cast<size_t>(0xFFF);
            WriteSdVerified("sdmc:/config/switch-frame-tap/probe/vic-blend.bin", f, off, f + slot, std::addressof(fnv));
            LogLine("   blend card: %u of %u jobs completed; %zu B -> probe/vic-blend.bin (tools/vic_blend.py)", n_ok, BcNumVariants, off);
            static_cast<void>(fs::DeleteFile(BcMarker));
            VicStage("blend:done");
        }
#endif


    }

    /* the dmnt:cht read bounce (applet_mitm_dmdbg.cpp): nullptr until the VIC
     * heap exists - reads only happen while streaming, after it is taken */
    u8 *VicBounceBuffer() {
        return g_vic_heap != 0 ? reinterpret_cast<u8 *>(g_vic_heap + VicBounceOff) : nullptr;
    }
    /* v0.7.14: the lower 768 KB - the overlays work in the rest (cached
     * memory; the buffers the VIC reads are uncached, slow for the CPU) */
    size_t VicBounceBufferSize() { return VicBounceOverlayOff; }

    constinit bool g_dump_armed    = false;
    constinit u32  g_probe_delay_s = 120;

    constinit std::atomic<u32> g_queue_count{0};
    constinit std::atomic<s32> g_queue_slot{-1};
    constinit std::atomic<bool> g_album_seed_no_binder{false};
    constinit std::atomic<u64> g_queue_tick{0};
    constinit std::atomic<u32> g_queue_fence_n{0};
    constinit bool g_nvab_armed = false;
    constinit std::atomic<u32> g_early_collect{1};
    /* v0.7.21 perf: 0 = off, 1 = on, 2 = A/B in 600-frame halves (this test build's default) */
    constinit std::atomic<u32> g_mid_collect{MidCollectDefault};
    constinit std::atomic<u32> g_usb_gop{keyframe::UsbGopDefault};
    /* v0.7.14 ovl2: frames the live stream sent and their read and VIC time,
     * for research that measures its own cost per second (the overlay probe) */
    constinit std::atomic<u32> g_live_frames{0};
    constinit std::atomic<u64> g_live_read_ns{0}, g_live_vic_ns{0};
    namespace {
        inline void LiveFrameSent(u64 read_ns, u64 vic_ns) {
            g_live_frames.fetch_add(1, std::memory_order_relaxed);
            g_live_read_ns.fetch_add(read_ns, std::memory_order_relaxed);
            g_live_vic_ns.fetch_add(vic_ns, std::memory_order_relaxed);
        }
    }
    constinit std::atomic<u32> g_queue_transform{0};
    constinit std::atomic<u32> g_queue_crop_wh{0};
    constinit std::atomic<bool> g_queue_crop_origin0{true};
    constinit std::atomic<u32> g_queue_crop_c{0};
    constinit std::atomic<u32> g_queue_crop_o{0};
    constinit std::atomic<u32> g_queue_crop_ow{0};
    constinit std::atomic<bool> g_viewer_key_request{false};
    constinit std::atomic<bool> g_viewer_can_ask{false};
    constinit std::atomic<bool> g_viewer_crop{false};
    /* v0.7.18: close the engines and set up again on the full donor (DonorCanGrow) */
    constinit std::atomic<bool> g_donor_regrow{false};
    constinit std::atomic<u32> g_size_lock{0};
    /* v0.7.24 (#114, #98): the last session ended for a new picture size in
     * the same buffers (the size check) - the buffer generation it saw, ~0u
     * none. The next one starts without waiting for buffers to settle. */
    constinit u32 g_size_restart_gen = ~0u;
    void ViewerLockSize(bool lock) {
        if (!lock) { g_size_lock.store(0, std::memory_order_relaxed); return; }
        if (g_size_lock.load(std::memory_order_relaxed) != 0) { return; }   /* already: a repeated request */
        const u32 w = g_live_w.load(std::memory_order_relaxed), h = g_live_h.load(std::memory_order_relaxed);
        g_size_lock.store(g_streaming_now.load(std::memory_order_relaxed) && w != 0 ? (w << 16 | h) : ~0u, std::memory_order_relaxed);
    }
    constinit std::atomic<u64> g_queue_fence[4] = {};
    constinit std::atomic<u32> g_queue_seq{0};
    constinit PresentRec g_present_ring[PresentRingSize] = {};
    constinit std::atomic<bool> g_stream_enabled{true};
    constinit std::atomic<bool> g_reconfig_request{false};
    constinit std::atomic<u64>  g_app_tid{0};
    constinit std::atomic<u64>  g_vim_program{0};
    constinit std::atomic<bool> g_app_excluded{false};
    constinit std::atomic<u32>  g_live_state{LiveState_Starting};
    constinit std::atomic<bool> g_streaming_now{false};
    constinit std::atomic<u32>  g_viewer_left{0};
    constinit std::atomic<u32>  g_live_w{0}, g_live_h{0}, g_live_fps_x10{0}, g_live_game_fps_x10{0}, g_live_sessions{0};

    namespace {
    void CaptureInto(GameSurface &surf, const char *who, const NvGraphicBufferRaw *gb, s32 slot_arg) {
        if (gb == nullptr || gb->num_planes == 0) { return; }
        const NvSurfaceRaw *p0 = std::addressof(gb->planes[0]);

        /* M87: a new buffer object is a new game (or a new swapchain): forget
         * the old slots. Before M87 the slot was a running count of these
         * calls, so a relaunched game's buffers landed at slots 6 and 7. */
        /* v0.7.1: slot 0 starts a set. A different nvmap id alone no longer
         * does - Minecraft registers each slot from its own buffer object, and
         * the old rule restarted the set at every slot. */
        if (slot_arg == 0 || (slot_arg < 0 && static_cast<u32>(gb->nvmap_id) != surf.nvmap_id)) {
            for (auto &o : surf.slot_offset) { o = 0; }
            for (auto &o : surf.slot_nvmap) { o = 0; }
            surf.num_slots = 0;
            ++surf.generation;
        }
        const u32 slot = (slot_arg >= 0 && slot_arg < 8) ? static_cast<u32>(slot_arg) : surf.num_slots;
        if (slot < 8) {
            surf.slot_offset[slot] = p0->offset;
            surf.slot_nvmap[slot]  = static_cast<u32>(gb->nvmap_id);
            if (slot + 1 > surf.num_slots) { surf.num_slots = slot + 1; }
        }
        surf.buf_size     = gb->total_size;
        surf.color_format = p0->color_format;
        surf.layout       = p0->layout;
        surf.nvmap_id     = static_cast<u32>(gb->nvmap_id);
        surf.width        = p0->width;
        surf.height       = p0->height;
        /* v0.7.17: a 16-bit RGB565 surface (libnx's framebuffer: DBI, #42) has
         * 2 bytes a pixel - its stride was taken as half its width */
        const bool rgb565 = p0->color_format == 0x010A881210ULL;
        surf.stride_px    = p0->pitch / (rgb565 ? 2 : 4);
        surf.block_h_log2 = p0->block_height_log2;
        /* NvColorFormat -> VIC pixel format. A8B8G8R8 is the swapchain default. */
        surf.pix_format   = rgb565 ? vic::PIXFMT_B5G6R5
                          : (p0->color_format == 0x0100D12120ULL) ? vic::PIXFMT_A8R8G8B8 : vic::PIXFMT_A8B8G8R8;
        surf.armed        = true;

        LogLine("   captured %s slot %u: nvmap=%u %ux%u stride_px=%u blk_h_log2=%u off=0x%x pixfmt=%u (slots=%u)",
                who, slot, surf.nvmap_id, surf.width, surf.height,
                surf.stride_px, surf.block_h_log2, p0->offset,
                surf.pix_format, surf.num_slots);
    }
    }

    void CaptureGameSurface(const NvGraphicBufferRaw *gb, s32 slot_arg) { CaptureInto(g_game_surface, "game", gb, slot_arg); }
    void CaptureAppletSurface(const NvGraphicBufferRaw *gb, s32 slot_arg) {
        CaptureInto(g_applet_surface, "applet", gb, slot_arg);
        /* Real binder geometry + upcoming queueBuffers - stop seed content-sync */
        g_album_seed_no_binder.store(false, std::memory_order_relaxed);
    }

    namespace {

        constinit std::atomic<s32> g_vic_pending{-1};
        /* v0.7.10: RunVicBlit gave the donor's memory back - run it again (it
         * waits for the next viewer) */
        constinit std::atomic<bool> g_rearm{false};
        /* v0.7.14: the engine setup failed - wait before the worker re-arms,
         * so a lasting refusal does not launch and end the donor in a loop */
        constinit bool g_setup_failed = false;
        /* test: sdmc:/config/switch-frame-tap/fault-nv.txt fails the first
         * engine setup of the boot at the nvdrv transfer memory, to check the
         * recovery (the stream should start again ~5 s later) */
        bool FaultInjectNvTmemOnce() {
            static bool done = false;
            if (done) { return false; }
            done = true;
            fs::DirectoryEntryType t;
            if (R_FAILED(fs::GetEntryType(std::addressof(t), "sdmc:/config/switch-frame-tap/fault-nv.txt"))) { return false; }
            LogLine("   test: fault-nv.txt - failing this engine setup once");
            return true;
        }
        constinit s32 g_last_slot = 0;
        alignas(os::ThreadStackAlignment) constinit u8 g_vic_stack[24_KB];   /* v0.7.13: 32, 10 used streaming with screenshots */
        constinit os::ThreadType g_vic_thread;

    void RunVicBlit(s32 slot) {
        /* v0.7.14: with home_menu on, no game is needed (the HOME menu streams) */
        if (!g_vic_armed || (!g_game_surface.armed && !g_ui_stream_armed)) { return; }
        bool expected = false;
        if (!g_blit_done.compare_exchange_strong(expected, true)) { return; }

        const u32 sidx = (slot >= 0 && static_cast<u32>(slot) < g_game_surface.num_slots)
                       ? static_cast<u32>(slot) : 0;
        const u32 src_off = g_game_surface.slot_offset[sidx];

        /* declared before the first goto: a jump may not bypass an initialised
         * declaration, and close_vic reads these to decide what to unpin. */
        u32 cfg_addr = 0, dst_addr = 0, src_addr = 0, self_addr = 0;

        /* v0.7.10 measurement: in live mode, set up nothing - no heap, no
         * nvdrv, no channels - until a viewer reads. With no viewer the module
         * then holds only its image and static buffers in the Applet group,
         * and the web applet test shows whether that alone fits. */
        for (u32 heap_fails = 0;; ++heap_fails) {
        if (g_live_armed && g_release_mode) {
            if (heap_fails == 0) { LogLine("   engines: set up when a viewer connects (until then: no heap, no channels)"); }
            VicStage("vb:wait_viewer");
            /* a screenshot needs the engines too, viewer or not; neither while
             * an applet such as the browser holds the Applet pool - the donor
             * would take its memory and the applet abort (2210-1024) */
            for (bool said_busy = false;;) {
                /* a viewer, and (v0.7.11) a game that draws - not the HOME menu */
                for (;;) {
                    UsbFollowStreamSwitch();
                    if (ShotRequestPending()) { break; }
                    if (UsbViewerPresent(300)) {
                        /* v0.7.14: the HOME menu streams too (home_menu = 1) */
                        /* v0.7.17: not while a web applet's menu is over the game (WebMenuUp) */
                        if (WebMenuUp()) {
                            SetViewerReason(ViewerReason_AppletOpen);
                            /* v0.7.16 review: once - every 100 ms it wrote the log and last.txt (41 lines with the eShop open 6 s) */
                            static const char *const WebMenuStage = "vb:web_menu";
                            if (g_vic_stage.load(std::memory_order_relaxed) != WebMenuStage) { VicStage(WebMenuStage); }
                            os::SleepThread(TimeSpan::FromMilliSeconds(100));
                            continue;
                        }
                        if (g_ui_stream_armed) { break; }
                        const u32 q0 = g_queue_count.load(std::memory_order_relaxed);
                        os::SleepThread(TimeSpan::FromMilliSeconds(250));
                        if (g_queue_count.load(std::memory_order_relaxed) != q0) { break; }
                        ::ams::os::ProcessId app{};
                        const bool have_app = g_pmdmnt_rc == 0 && R_SUCCEEDED(::ams::pm::dmnt::GetApplicationProcessId(std::addressof(app)));
                        SetViewerReason(have_app ? ViewerReason_GameHidden : ViewerReason_NoGame);
                        VicStage("vb:wait_game");
                    }
                    os::SleepThread(TimeSpan::FromMilliSeconds(500));
                }
                u64 mb = 0;
                const bool hold = AppletHoldActive();
                if (!hold && !AppletBusy(std::addressof(mb))) { break; }
                /* home_menu + 100D (SwitchU / Album): THEY fill the Applet pool.
                 * Ask briefly for headroom; if the pool stays full, HeadroomClear
                 * at once - leaving NeedHeadroom set makes SwitchU reclaim every
                 * 100 ms (grid icons flash) while we never reach DonorObtain. */
                if (!hold && g_ui_stream_armed && SwitchUOpen()) {
                    static u64 s_headroom_ask_ns = 0;
                    const u64 now_ask = armTicksToNs(armGetSystemTick());
                    /* At most every 30 s - SoftLand refill needs quiet time */
                    if (s_headroom_ask_ns == 0 || now_ask - s_headroom_ask_ns >= UINT64_C(30000000000)) {
                        s_headroom_ask_ns = now_ask;
                        if (!said_busy) {
                            LogLine("   engines: Album/SwitchU holds the Applet pool (%llu MB) - asking NeedHeadroom for the donor",
                                    static_cast<unsigned long long>(mb));
                            said_busy = true;
                        } else {
                            LogLine("   engines: retry NeedHeadroom (Applet pool still %llu MB used)",
                                    static_cast<unsigned long long>(mb));
                        }
                        HeadroomAskAndWait(42, 2500);
                        if (!AppletBusy(std::addressof(mb))) { break; }
                        HeadroomClear();
                        LogLine("   engines: SwitchU ACK but Applet pool still tight (%llu MB used, need ~42 MB free) - not holding NeedHeadroom (avoids icon thrash)",
                                static_cast<unsigned long long>(mb));
                    }
                    VicStage("vb:applet_busy");
                    SetViewerReason(ViewerReason_NoMemory);
                    os::SleepThread(TimeSpan::FromMilliSeconds(500));
                    continue;
                }
                if (TakeShotRequest()) {
                    LogLine("shot: an applet holds the Applet pool (%llu MB) - no screenshot now", static_cast<unsigned long long>(mb));
                    NotifyShot(KeyboardHoldsStream() ? "No screenshot while the keyboard is open" : "No screenshot while a manual, the eShop or another applet is open");
                }
                if (!said_busy) { LogLine("   engines: %s - waiting for it to close", hold ? "an applet is starting" : "an applet holds the Applet pool"); said_busy = true; }
                VicStage("vb:applet_busy");
                SetViewerReason(KeyboardHoldsStream() ? ViewerReason_Keyboard : ViewerReason_AppletOpen);
                os::SleepThread(TimeSpan::FromMilliSeconds(250));   /* v0.7.16: was 2 s - up to 2 s more before the picture after every applet */
            }
            g_applet_needs_memory.store(false, std::memory_order_relaxed);
            SetViewerReason(ViewerReason_Starting);
            LogLine("   engines: %s - setting up", ShotRequestPending() ? "a screenshot was asked for" : "a viewer is reading");
        }
        VicStage("vb:0_heap");
        if (AllocVicHeap()) { break; }
        VicStage("vb:0_FAILED");
        /* v0.7.10: no memory from the donor (an applet just closed, or the
         * donor is not installed): wait and try again, not give up for the boot */
        if (!(g_live_armed && g_release_mode)) { return; }
        if (TakeShotRequest()) { NotifyShot("Screenshot failed: not enough memory free"); }
        if (heap_fails % 12 == 0) { LogLine("   engines: no streaming memory - trying again in 5 s"); }
        SetViewerReason(ViewerReason_NoMemory);
        os::SleepThread(TimeSpan::FromSeconds(5));
        }
        /* the test paths (no live mode, or the colour sweep) use the capture
         * region from here on, for the whole boot, as before v0.7.10 */
        if ((!g_live_armed || g_csc_armed) && !CaptureAcquire("tests")) { VicStage("vb:0_FAILED"); return; }

        VicStage("vb:1_smGetService");
        /* Service name decides the NvDrvPermission mask, and phys=0 on the
         * game's handle is a permissions story, not a bug:
         *   nvdrv:s (sysmodules) 0x439E  - no bit 10 (SetAruidWithoutCheck),
         *                                  no bit 12 (import EXPORTED handles),
         *                                  no bit 15 (full VA range - and indeed
         *                                  our IOVAs sit in the restricted
         *                                  0xE0000000+ window)
         *   nvdrv:t (factory)    0xFFFFFFFF - everything
         * nvmap objects are bound to an AppletResourceUserId, so importing
         * another process's buffer plausibly needs the aruid bits we lack. */
        ::Result rc = 0;
        const char *nv_svc = "nvdrv:t";
        /* v0.7.14: up here so the failures below can jump to close_sess */
        u64 &nv_tmem_size = g_nv_tmem_size;
        {
            SmUse sm_nv;   /* v0.7.10: sm only for this (the live loop never returns) */
            rc = smGetService(std::addressof(g_nv_srv), "nvdrv:t");
            if (R_FAILED(rc)) {
                LogLine("   nvdrv:t unavailable rc=0x%x - falling back", rc);
                rc = smGetService(std::addressof(g_nv_srv), "nvdrv:s");
                nv_svc = "nvdrv:s";
            }
        }
        LogLine("   using %s rc=0x%x", nv_svc, rc);
        /* v0.7.14: a failed setup goes through close_sess like the later
         * ones - a bare return kept g_blit_done set and the donor's memory
         * held, so nothing streamed (and the browser applets had no memory)
         * until a reboot. close_sess frees the donor and re-arms the worker. */
        if (R_FAILED(rc)) { VicStage("vb:1_FAILED"); g_setup_failed = true; goto close_sess; }

        VicStage("vb:2_tmem");
        if (FaultInjectNvTmemOnce() || !DonorTakeNvTmem(std::addressof(g_nv_tmem_handle), std::addressof(nv_tmem_size))) {
            LogLine("   nvdrv transfer memory: none came with the donor's memory - no engines");
            VicStage("vb:2_FAILED"); g_setup_failed = true; goto close_sess;
        }

        VicStage("vb:3_Initialize");
        {
            const u32 tmem_size = static_cast<u32>(nv_tmem_size);
            rc = serviceDispatchIn(std::addressof(g_nv_srv), 3, tmem_size,
                .in_num_handles = 2,
                .in_handles     = { CUR_PROCESS_HANDLE, g_nv_tmem_handle });
            LogLine("   Initialize rc=0x%x", rc);
            if (R_FAILED(rc)) { VicStage("vb:3_FAILED"); goto close_sess; }
        }

        u32 nvmap_fd, nverr;

        /* --- aruid discovery on a THROWAWAY fd ----------------------------
         * M21 found the owner (aruid 142) and adopted it successfully, yet the
         * pin still returned 0 - because we adopted it *after* opening
         * /dev/nvmap. libnx sets the aruid during Initialize, before opening
         * any device node, so an fd evidently captures the client identity at
         * open time. Discover on a scratch fd, close it, adopt, and only then
         * open the fd we actually use.
         *
         * M86b: NOT in live mode. Adopting the game's aruid makes every
         * channel and buffer this session opens count as the GAME's with
         * nvservices; Run L's relaunch hung after the game exited while they
         * were all still open. Live mode touches only our own buffers, which
         * never needed the aruid (the VIC worked on them from M16, before
         * M21 adopted it). */
        if (g_live_armed) {
            LogLine("   live mode: our own nvdrv identity (no game aruid, no FROM_ID)");
        } else {
            VicStage("vb:4a_discover_aruid");
            u32 tfd = 0, terr = 0;
            if (R_SUCCEEDED(NvOpen("/dev/nvmap", std::addressof(tfd), std::addressof(terr))) && terr == 0) {
                struct { u32 id; u32 handle; } a = { g_game_surface.nvmap_id, 0 };
                u32 e = 0;
                if (R_SUCCEEDED(NvIoctl(tfd, NvmapIocFromId, std::addressof(a), sizeof(a), std::addressof(e))) && e == 0) {
                    for (u64 v = 1; v <= 256 && g_game_aruid == 0; v++) {
                        if (NvIsOwnedByAruid(tfd, v, a.handle)) { g_game_aruid = v; }
                    }
                }
                NvClose(tfd);
            }
            LogLine("   discovered game aruid = %llu (on a throwaway fd, now closed)",
                    static_cast<unsigned long long>(g_game_aruid));

            if (g_game_aruid != 0) {
                u32 aerr = 0;
                const ::Result ar = NvSetAruidWithoutCheck(g_game_aruid, std::addressof(aerr));
                LogLine("   SetAruidWithoutCheck(%llu) BEFORE any real Open: rc=0x%x err=%u",
                        static_cast<unsigned long long>(g_game_aruid), ar, aerr);
            }
        }

        VicStage("vb:4_open_nvmap");
        rc = NvOpen("/dev/nvmap", std::addressof(nvmap_fd), std::addressof(nverr));
        LogLine("   /dev/nvmap rc=0x%x fd=%u nverr=%u", rc, nvmap_fd, nverr);
        if (R_FAILED(rc) || nverr != 0) { VicStage("vb:4_FAILED"); goto close_sess; }

        {
            u32 gfd = 0, gerr = 0;
            const ::Result gr = NvOpen("/dev/nvhost-gpu", std::addressof(gfd), std::addressof(gerr));
            LogLine("   perm probe: /dev/nvhost-gpu rc=0x%x nverr=%u -> %s",
                    gr, gerr, (R_SUCCEEDED(gr) && gerr == 0) ? "OPEN (bit0 set: full mask)"
                                                             : "denied (restricted mask)");
            if (R_SUCCEEDED(gr) && gerr == 0) { NvClose(gfd); }
        }

        u32 src_handle;
        src_handle = 0;   /* M86b: stays 0 in live mode (no FROM_ID); assigned, not initialised - gotos above jump past */
        /* --- what did the full mask actually open? -------------------------
         * Reading another process's swapchain is structurally out (nvservices
         * maps client memory through the process handle we gave it at
         * Initialize, and the game's pages are not in our process). So survey
         * the nodes the full mask now reaches - particularly the DISPLAY group,
         * bit 8 - because a post-composition source needs no foreign handle at
         * all, and would capture the home menu and overlays too. */
        {
            VicStage("vb:4b_node_survey");
            static const char *const nodes[] = {
                "/dev/nvhost-display", "/dev/nvdisp-ctrl", "/dev/nvdisp-disp0",
                "/dev/nvdisp-disp1",   "/dev/nvdcutil-disp0", "/dev/nvcec-ctrl",
                "/dev/nvhost-as-gpu",  "/dev/nvhost-ctrl-gpu", "/dev/nvhost-msenc",
                "/dev/nvhost-nvdec",   "/dev/nvhost-tsec",     "/dev/nvhost-nvjpg",
            };
            for (const char *n : nodes) {
                u32 fd = 0, e = 0;
                const ::Result r = NvOpen(n, std::addressof(fd), std::addressof(e));
                const bool ok = R_SUCCEEDED(r) && e == 0;
                LogLine("   node %-22s %s (rc=0x%x nverr=%u)", n, ok ? "OPEN" : "denied", r, e);
                if (ok) { NvClose(fd); }   /* channels are exclusive - never leak one */
            }
        }

        VicStage("vb:5_FROM_ID");
        /* M86b: NOT in live mode. FROM_ID takes a reference on the game's
         * swapchain nvmap object, whose memory is the game's own (its
         * transfer memory to nvservices). Run L held it past the game's exit
         * - the one-shot path releases it at vb:released, live never gets
         * there - and the relaunched game hung on a black screen, needing a
         * forced power-off. Live mode reads frames with the debug SVCs and
         * never needs this handle. */
        if (!g_live_armed) {
            struct { u32 id; u32 handle; } a = { g_game_surface.nvmap_id, 0 };
            rc = NvIoctl(nvmap_fd, NvmapIocFromId, std::addressof(a), sizeof(a), std::addressof(nverr));
            LogLine("   FROM_ID(%u) under aruid %llu rc=0x%x nverr=%u -> handle=%u",
                    g_game_surface.nvmap_id, static_cast<unsigned long long>(g_game_aruid),
                    rc, nverr, a.handle);
            if (R_FAILED(rc) || nverr != 0) { VicStage("vb:5_FAILED"); goto close_sess; }
            src_handle = a.handle;
        }

        u32 cfg_handle, cfg_id, cmd_handle, cmd_id, dst_handle, dst_id, self_handle, self_id;
        VicStage("vb:6_alloc_bufs");
        rc = NvmapOwn(nvmap_fd, g_vic_cfg_buf, VicCfgSize, 0, std::addressof(cfg_handle), std::addressof(cfg_id));
        if (R_FAILED(rc)) { VicStage("vb:6_cfg_FAILED"); goto close_sess; }
        rc = NvmapOwn(nvmap_fd, g_vic_cmd_buf, VicCmdSize, 0, std::addressof(cmd_handle), std::addressof(cmd_id));
        if (R_FAILED(rc)) { VicStage("vb:6_cmd_FAILED"); goto close_sess; }
        rc = NvmapOwn(nvmap_fd, g_vic_dst_buf, VicDstSize, 0, std::addressof(dst_handle), std::addressof(dst_id));
        if (R_FAILED(rc)) { VicStage("vb:6_dst_FAILED"); goto close_sess; }
        rc = NvmapOwn(nvmap_fd, g_vic_src_buf, VicSrcSize, 0, std::addressof(self_handle), std::addressof(self_id));
        if (R_FAILED(rc)) { VicStage("vb:6_self_FAILED"); goto close_sess; }
        AMS_UNUSED(cfg_id, cmd_id, dst_id, self_id);
        AMS_UNUSED(cfg_handle, dst_handle, src_handle, src_off);   /* Phase A: relocs disabled */

        u32 vfd, syncpt;
        VicStage("vb:7_open_vic");
        rc = NvOpen("/dev/nvhost-vic", std::addressof(vfd), std::addressof(nverr));
        LogLine("   /dev/nvhost-vic rc=0x%x fd=%u nverr=%u", rc, vfd, nverr);
        if (R_FAILED(rc) || nverr != 0) { VicStage("vb:7_FAILED"); goto close_sess; }
        {
            struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
            rc = NvIoctl(vfd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
            LogLine("   GET_SYNCPOINT rc=0x%x nverr=%u -> syncpt=%u", rc, nverr, gs.syncpt);
            if (R_FAILED(rc) || nverr != 0) { VicStage("vb:7_syncpt_FAILED"); goto close_vic; }
            syncpt = gs.syncpt;
        }

        VicStage("vb:8_set_nvmap_fd");
        {
            struct { u32 fd; } a = { nvmap_fd };
            rc = NvIoctl(vfd, NvHostIocChannelSetNvmapFd, std::addressof(a), sizeof(a), std::addressof(nverr));
            LogLine("   SET_NVMAP_FD(%u) rc=0x%x nverr=%u", nvmap_fd, rc, nverr);
        }
        {
            struct { u32 timeout; } a = { 1000 };
            rc = NvIoctl(vfd, NvHostIocChannelSetSubmitTo, std::addressof(a), sizeof(a), std::addressof(nverr));
            LogLine("   SET_SUBMIT_TIMEOUT rc=0x%x nverr=%u", rc, nverr);
        }

        if (g_vic_execute) {
            /* v0.7.1: device address 0 is a real address the channel hands out
             * when it is free - and to every check here it means "not pinned"
             * (a zero address hangs the VIC). One boot gave it to cfg, and every
             * job of that boot was refused: no stream at all. A page of our own,
             * mapped first and never unmapped, takes it instead. It sits in the
             * unused gap between the command buffer and dst. */
            {
                VicStage("vb:8_guard");
                g_guard_nvmap_fd = nvmap_fd;
                u32 gh = 0, gid = 0, gaddr = 0;
                if (R_SUCCEEDED(NvmapOwn(nvmap_fd, reinterpret_cast<u8 *>(g_vic_heap + 0x8000), 0x1000, 0, std::addressof(gh), std::addressof(gid)))) {
                    MapCmdBuffer(vfd, gh, std::addressof(gaddr), "guard (holds device address 0)");
                }
            }
            VicStage("vb:8a_map_cfg");
            if (!MapCmdBuffer(vfd, cfg_handle, std::addressof(cfg_addr), "cfg")) { VicStage("vb:8a_FAILED"); goto close_vic; }
            VicStage("vb:8b_map_dst");
            if (!MapCmdBuffer(vfd, dst_handle, std::addressof(dst_addr), "dst")) { VicStage("vb:8b_FAILED"); goto close_vic; }
            /* The game's imported handle pins with nverr=0 but phys=0. Try every
             * variant before giving up; none of these submit anything.
             * M86b: never in live mode - there is no imported handle. */
            VicStage("vb:8c_map_src");
            if (src_handle != 0) {
                MapCmdBuffer(vfd, src_handle, std::addressof(src_addr), "src(game)", 0);
                if (src_addr == 0) { MapCmdBuffer(vfd, src_handle, std::addressof(src_addr), "src(game)", 1); }
                if (src_addr == 0) { MapCmdBuffer(vfd, src_handle, std::addressof(src_addr), "src(game)", 0, NvHostIocChannelMapCmdBufEx); }
            }
            VicStage("vb:8d_map_self");
            MapCmdBuffer(vfd, self_handle, std::addressof(self_addr), "src(ours)", 0);
            LogLine("   pinned: cfg=0x%x dst=0x%x self=0x%x game_src=0x%x (+slot off 0x%x)",
                    cfg_addr, dst_addr, self_addr, src_addr, src_off);
            /* v0.7.17: one of ours at device address 0 - the hole opened after
             * the guard was mapped (Super Mario 3D All-Stars: Galaxy quit to
             * the title list between the two). Every job of the setup is
             * refused then ("cfg 0 - not running"), until a reboot. Close it
             * all and set up again at once: the address is ours to free, and
             * the next guard takes it. */
            if (cfg_addr == 0 || dst_addr == 0 || self_addr == 0) {
                LogLine("   engines: a buffer of ours got device address 0 (cfg=0x%x dst=0x%x self=0x%x) - setting up again", cfg_addr, dst_addr, self_addr);
                VicStage("vb:8_zero_retry");
                goto close_vic;
            }

            /* Paint a recognisable pattern into the source we own, so a correct
             * blit is provable byte-for-byte rather than just "non-zero". */
            for (u32 y = 0; y < DstH; y++) {
                u8 *row = g_vic_src_buf + y * DstPitch;
                for (u32 x = 0; x < DstW; x++) {
                    row[x * 4 + 0] = 0xFF;                      /* A */
                    row[x * 4 + 1] = static_cast<u8>(x * 4);    /* R ramps across */
                    row[x * 4 + 2] = static_cast<u8>(y * 4);    /* G ramps down   */
                    row[x * 4 + 3] = 0x11;                      /* B constant     */
                }
            }
            armDCacheFlush(g_vic_src_buf, VicSrcSize);
            LogLine("   self-src pattern: row0[0..8]=%02x %02x %02x %02x %02x %02x %02x %02x",
                    g_vic_src_buf[0], g_vic_src_buf[1], g_vic_src_buf[2], g_vic_src_buf[3],
                    g_vic_src_buf[4], g_vic_src_buf[5], g_vic_src_buf[6], g_vic_src_buf[7]);
        }

        {
            const SrcDesc game_src{ g_game_surface.width, g_game_surface.height,
                                    g_game_surface.stride_px, vic::BLK_KIND_GENERIC_16Bx2,
                                    g_game_surface.block_h_log2, g_game_surface.pix_format,
                                    vic::CACHE_WIDTH_64Bx4,
                                    g_game_surface.width, g_game_surface.height };
            const JobCtx ctx{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr,
                              (self_addr != 0) ? self_addr : src_addr, 0,
                              cfg_handle, dst_handle, src_handle, game_src };
            /* Once the VIC stops completing it is wedged; further submits achieve
             * nothing and keep the compositor starved. Stop at the first failure. */

            /* 1. Control: known good since M16. */
            if (!RunOneJob("vb:job_fill", VicJob::Fill, true, ctx)) {
                LogLine("   fill did not complete - engine wedged, skipping the rest");
                VicStage("vb:ABORTED_after_fill");
            } else if (self_addr == 0) {
                LogLine("   no address for our own source buffer; nothing further to try");
                VicStage("vb:no_self_addr");
            } else {
                /* 2. A genuine blit from a buffer WE own, so every address the
                 *    engine touches is one MAP_CMD_BUFFER actually gave us. */
                RunOneJob("vb:job_blit_self", VicJob::BlitSelf, true, ctx);
            }

            /* The game's buffer stays out of reach: its handle pins to phys=0
             * three different ways, and RunOneJob now refuses zero addresses. */
            if (src_addr == 0) {
                LogLine("   game blit still not possible: handle pins to phys=0");
                VicStage("vb:game_blit_SKIPPED");
            }
        }
        VicStage("vb:ALL_JOBS_DONE");

#if SFT_OVL_PROBE
        /* v0.7.14 ovl2: the blend card, at the first setup of the boot (it
         * returns at once without probe-blend.txt) */
        {
            static bool s_blend_tried = false;
            if (!s_blend_tried && self_addr != 0 && cfg_addr != 0 && dst_addr != 0 && !g_engine_wedged) {
                s_blend_tried = true;
                TryBlendCard(vfd, cmd_handle, syncpt, cfg_addr, dst_addr, self_addr);
            }
        }
#endif

        /* v0.7.14: the overlays' blend check, at the first setup of the boot */
        if (OverlaysArmed()) {
            static bool s_checked = false;
            if (!s_checked && self_addr != 0 && cfg_addr != 0 && dst_addr != 0 && !g_engine_wedged) {
                s_checked = true;
                OverlaySetCalibrated(OverlayBlendCheck(vfd, cmd_handle, syncpt, cfg_addr, dst_addr, self_addr));
            }
        }

        /* M82: VIC arithmetic on our own buffers, before anything touches the
         * game or another engine */
        if (g_csc_armed && self_addr != 0 && cfg_addr != 0 && dst_addr != 0 && !g_engine_wedged) {
            TryCscSweep(vfd, cmd_handle, syncpt, cfg_addr, dst_addr, self_addr);
        }

        /* M86b: the vi:m indirect-layer probe is a closed route (M47) and
         * touches the display service; live mode skips it */
        if (!g_live_armed) { TryIndirectCapture(); }
        /* v0.7.14: the overlays' buffers live past the self-tests' 64 KB of our
         * output buffer, which streaming does not use */
        if (dst_addr != 0) {
            OverlayAreaUp(g_vic_dst_buf + DstSize, dst_addr + static_cast<u32>(DstSize), VicDstSize - DstSize,
                          reinterpret_cast<u8 *>(g_vic_heap + VicBounceOff + VicBounceOverlayOff), VicBounceSize - VicBounceOverlayOff);
        }
        TryDebugCapture(vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr, dst_addr);
        /* M75: gated. This has completed cleanly in every run (its cmdbuf is an
         * IMMEDIATE increment with no engine op), but the point of an observer
         * run is to touch no engine channel at all. */
        /* M81: the observer goes first. It touches no engine, and this way it
         * reads grc's status blocks before any job of ours has shared NVENC
         * with grc. */
        if (g_grcscan_armed) { TryGrcScan(); }
        /* M76: the positive control goes first among the engine jobs. If it
         * wedges the engine, nothing after it would be informative anyway. */
        if (g_jpgdec_armed) { TryNvjpgDecodeControl(nvmap_fd, cmd_handle, dst_handle); }
        if (g_nvgrc_armed)  { TryNvencGrcReplay(nvmap_fd, cmd_handle); }
        if (g_nvenc_armed) { TryNvencPhaseA(nvmap_fd, cmd_handle); }
        if (g_nvenc_armed) { TryNvencProbe(nvmap_fd, cmd_handle, dst_handle); }
        if (g_nvjpg_armed) { TryNvjpgProbe(nvmap_fd, cmd_handle, dst_handle); }

    close_vic:
        OverlayAreaDown();   /* waits for the overlays' thread to leave the buffer */
        if (cfg_addr != 0) { UnmapCmdBuffer(vfd, cfg_handle); }
        if (dst_addr != 0) { UnmapCmdBuffer(vfd, dst_handle); }
        if (src_addr != 0)  { UnmapCmdBuffer(vfd, src_handle); }
        if (self_addr != 0) { UnmapCmdBuffer(vfd, self_handle); }
        NvClose(vfd);
    close_sess:
        serviceClose(std::addressof(g_nv_srv));
        /* back with the donor's memory: closed when the donor goes, or used
         * again if that memory is kept for the next stream (an unmap refused) */
        if (g_nv_tmem_handle != os::InvalidNativeHandle) { DonorAcceptNv(g_nv_tmem_size, g_nv_tmem_handle); g_nv_tmem_handle = os::InvalidNativeHandle; }
        VicStage("vb:released");
        /* v0.7.10: closing the nvdrv session freed every fd and nvmap handle
         * on the donor's memory; unmap it, end the donor, and let the worker
         * set up again for the next viewer */
        if (g_donor_mode) {
            DonorRelease();
            g_donor_mode = false;
            g_vic_heap = 0;
            g_vic_heap_size = 0;
            g_vic_cfg_buf = g_vic_cmd_buf = g_vic_dst_buf = g_vic_src_buf = nullptr;
            g_ind_buf = nullptr;
            SetCaptureTail(nullptr);
            g_ind_size = 0;
            g_stage_buf = nullptr;
            g_stream_stage[0] = g_stream_stage[1] = nullptr;
            g_ctrl_fd = 0;
            g_guard_nvmap_fd = 0;
            g_guard_next = 0x9000;
            g_blit_done.store(false);
            g_rearm.store(true);
            LogLine("   engines closed, the donor's memory given back - set up again when a viewer connects");
            /* 5 s, doubling to a minute while it keeps failing: each try
             * starts the donor and takes its memory */
            static u32 retry_s = 5;
            if (g_setup_failed) {
                LogLine("   engines: the setup failed - trying again in %u s", retry_s);
                os::SleepThread(TimeSpan::FromSeconds(retry_s));
                retry_s = retry_s >= 30 ? 60 : retry_s * 2;
            } else {
                retry_s = 5;
            }
        }
        g_setup_failed = false;
    }

        /* ---- vi indirect-layer capture ------------------------------------
         * The only mechanism that can satisfy our constraint: 2450 writes the
         * layer image into a type-0x46 buffer, i.e. memory WE supply. Exact
         * marshalling taken from libnx viGetIndirectLayerImageMap, and our 2460
         * call already matched libnx byte-for-byte and returned rc=0.
         *
         * 102 was denied earlier only because the game's session is vi:u with
         * mode 0. Per switchbrew, "passing 1 to vi:s/vi:m results in the
         * IApplicationDisplayService having greater privileges" - so we open
         * vi:m ourselves and ask for mode 1. */
        void TryIndirectCapture() {
            /* GetDisplayService's COMMAND ID is the service type, not 0.
             * libnx: _viCmdGetSession(root, out, inval, g_viServiceType) - the
             * service type is passed as the cmd_id, so vi:u=0, vi:s=1, vi:m=2,
             * with inval 1 for system/manager. Sending cmd 0 to
             * IManagerRootService is an unknown command, which is why vi closed
             * the session on us (0xF601 SessionClosed). A closed session cannot
             * be reused, so each attempt re-opens the root service. */
            VicStage("ind:1_open_vi_root");
            ::Service vi_root = {};
            ::Service disp    = {};
            bool got_disp = false;
            for (const auto &v : { std::tuple<const char *, u32, u32>{ "vi:m", 2, 1 },
                                   std::tuple<const char *, u32, u32>{ "vi:s", 1, 1 } }) {
                const char *name = std::get<0>(v);
                const u32 cmd = std::get<1>(v), mode = std::get<2>(v);

                SmUse sm_vi;
                ::Result r = smGetService(std::addressof(vi_root), name);
                if (R_FAILED(r)) { LogLine("   smGetService(%s) rc=0x%x", name, r); continue; }

                r = serviceDispatchIn(std::addressof(vi_root), cmd, mode,
                    .out_num_objects = 1, .out_objects = std::addressof(disp));
                LogLine("   %s GetDisplayService cmd=%u mode=%u rc=0x%x", name, cmd, mode, r);
                if (R_SUCCEEDED(r)) { got_disp = true; break; }
                serviceClose(std::addressof(vi_root));
            }
            if (!got_disp) { VicStage("ind:2_FAILED"); return; }
            ::Result rc = 0;
            AMS_UNUSED(rc);

            /* what does the privileged session unlock? */
            ::Service mgr_keep = {};
            for (const auto &p : { std::pair<u32, const char *>{ 101, "GetSystemDisplayService" },
                                   std::pair<u32, const char *>{ 102, "GetManagerDisplayService" } }) {
                ::Service sub = {};
                const ::Result r = serviceDispatch(std::addressof(disp), p.first,
                    .out_num_objects = 1, .out_objects = std::addressof(sub));
                LogLine("   %u %-26s rc=0x%x %s", p.first, p.second, r,
                        R_SUCCEEDED(r) ? "GOT IT" : "denied");
                if (R_SUCCEEDED(r)) { serviceClose(std::addressof(sub)); }
            }

            VicStage("ind:3_required_memory");
            for (const auto &d : { std::pair<s32, s32>{ 1280, 720 }, std::pair<s32, s32>{ 1920, 1080 } }) {
                const struct { s64 w; s64 h; } in = { d.first, d.second };
                struct { s64 size; s64 align; } out = {};
                const ::Result r = serviceDispatchInOut(std::addressof(disp), 2460, in, out);
                LogLine("   2460(%dx%d) rc=0x%x -> size=%lld align=%lld",
                        d.first, d.second, r,
                        static_cast<long long>(out.size), static_cast<long long>(out.align));
            }

            /* Open a display on OUR privileged session, then make a real
             * indirect layer. 0x60A is ams::sf::PreconditionViolation - the
             * marshalling was accepted and only the consumer handle was bogus,
             * so a genuine handle is the whole remaining gap.
             *
             * 2050 CreateIndirectLayer is undocumented, but its sibling
             * viCreateManagedLayer(2010) is { u32 flags; u32 pad; u64 display_id;
             * u64 aruid; } -> u64. Probing shapes is safe: a wrong raw size
             * answers InvalidCmifHeaderSize(0x1940A) and a missing command
             * answers UnknownMethodId(0x1BA0A), so the errors discriminate. */
            u64 display_id = 0;
            {
                struct { char data[0x40]; } name = {};
                std::strncpy(name.data, "Default", sizeof(name.data) - 1);
                const ::Result r = serviceDispatchInOut(std::addressof(disp), 1010, name, display_id);
                LogLine("   1010 OpenDisplay(\"Default\") rc=0x%x -> display_id=%llu",
                        r, static_cast<unsigned long long>(display_id));
            }

            u64 consumer = 0;
            if (R_SUCCEEDED(serviceDispatch(std::addressof(disp), 102,
                                            .out_num_objects = 1, .out_objects = std::addressof(mgr_keep)))) {
                VicStage("ind:3b_create_indirect_layer");
                /* shape A: { u64 display_id; u64 aruid } -> u64 */
                {
                    const struct { u64 display_id; u64 aruid; } in = { display_id, g_game_aruid };
                    u64 out = 0;
                    const ::Result r = serviceDispatchInOut(std::addressof(mgr_keep), 2050, in, out);
                    LogLine("   2050 shapeA{disp,aruid} rc=0x%x -> handle=%llu", r,
                            static_cast<unsigned long long>(out));
                    if (R_SUCCEEDED(r)) { consumer = out; }
                }
                /* shape B: { u32 flags; u32 pad; u64 display_id; u64 aruid } -> u64 */
                if (consumer == 0) {
                    const struct { u32 flags; u32 pad; u64 display_id; u64 aruid; } in =
                        { 0, 0, display_id, g_game_aruid };
                    u64 out = 0;
                    const ::Result r = serviceDispatchInOut(std::addressof(mgr_keep), 2050, in, out);
                    LogLine("   2050 shapeB{flags,disp,aruid} rc=0x%x -> handle=%llu", r,
                            static_cast<unsigned long long>(out));
                    if (R_SUCCEEDED(r)) { consumer = out; }
                }
                /* shape C: { u64 aruid } -> u64 */
                if (consumer == 0) {
                    const u64 in = g_game_aruid;
                    u64 out = 0;
                    const ::Result r = serviceDispatchInOut(std::addressof(mgr_keep), 2050, in, out);
                    LogLine("   2050 shapeC{aruid} rc=0x%x -> handle=%llu", r,
                            static_cast<unsigned long long>(out));
                    if (R_SUCCEEDED(r)) { consumer = out; }
                }
                LogLine("   consumer handle = %llu", static_cast<unsigned long long>(consumer));

                /* A bare indirect layer has no producer, so there is no image to
                 * return - hence the same PreconditionViolation. The command
                 * names spell out the intended sequence: layer, then a producer
                 * endpoint, then a consumer endpoint. 2050's ABI was guessable
                 * from its documented sibling, so try the same shape here. */
                if (consumer != 0) {
                    VicStage("ind:3c_endpoints");
                    for (const auto &e : { std::pair<u32, const char *>{ 2052, "CreateIndirectProducerEndPoint" },
                                           std::pair<u32, const char *>{ 2054, "CreateIndirectConsumerEndPoint" } }) {
                        {   /* shape {u64 handle; u64 aruid} */
                            const struct { u64 h; u64 aruid; } in = { consumer, g_game_aruid };
                            u64 out = 0;
                            const ::Result r = serviceDispatchInOut(std::addressof(mgr_keep), e.first, in, out);
                            LogLine("   %u %-32s {h,aruid} rc=0x%x -> %llu", e.first, e.second, r,
                                    static_cast<unsigned long long>(out));
                            if (R_SUCCEEDED(r)) { continue; }
                        }
                        {   /* shape {u64 handle} */
                            const u64 in = consumer;
                            u64 out = 0;
                            const ::Result r = serviceDispatchInOut(std::addressof(mgr_keep), e.first, in, out);
                            LogLine("   %u %-32s {h}       rc=0x%x -> %llu", e.first, e.second, r,
                                    static_cast<unsigned long long>(out));
                        }
                    }
                }
            }

            /* 2450 itself. 0x60A on every made-up handle told us the request
             * shape is right and only the handle was wrong, so try the real one
             * first and keep the guesses as a fallback. Each call only writes
             * into our own buffer, so a rejection costs nothing. */
            VicStage("ind:4_image_map");
            /* Pick the largest resolution whose required size fits the heap we
             * were actually granted, rather than assuming 720p fits. */
            s32 cw = 0, ch = 0;
            for (const auto &d : { std::pair<s32, s32>{ 1920, 1080 }, std::pair<s32, s32>{ 1280, 720 },
                                   std::pair<s32, s32>{ 960, 540 },  std::pair<s32, s32>{ 640, 360 } }) {
                const struct { s64 w; s64 h; } q = { d.first, d.second };
                struct { s64 size; s64 align; } a = {};
                if (R_SUCCEEDED(serviceDispatchInOut(std::addressof(disp), 2460, q, a)) &&
                    a.size > 0 && static_cast<size_t>(a.size) <= g_ind_size) {
                    cw = d.first; ch = d.second;
                    LogLine("   capture size %dx%d needs %lld B, buffer is %zu B - OK",
                            cw, ch, static_cast<long long>(a.size), g_ind_size);
                    break;
                }
            }
            if (cw == 0) { LogLine("   no resolution fits the %zu B buffer", g_ind_size); }

            std::memset(g_ind_buf, 0xAB, 0x1000);
            armDCacheFlush(g_ind_buf, g_ind_size);
            const u64 handles[] = { consumer, 0, 1, 2, g_game_aruid };
            for (u64 h : handles) {
                if (cw == 0) { break; }
                const struct { s64 w; s64 h; u64 handle; u64 aruid; } in =
                    { cw, ch, h, g_game_aruid };
                struct { s64 size; s64 stride; } out = {};
                const ::Result r = serviceDispatchInOut(std::addressof(disp), 2450, in, out,
                    .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcMapAlias |
                                      SfBufferAttr_HipcMapTransferAllowsNonSecure },
                    .buffers      = { { g_ind_buf, g_ind_size } },
                    .in_send_pid  = true);
                LogLine("   2450(%dx%d, handle=%llu, aruid=%llu) rc=0x%x -> size=%lld stride=%lld", cw, ch,
                        static_cast<unsigned long long>(h),
                        static_cast<unsigned long long>(g_game_aruid), r,
                        static_cast<long long>(out.size), static_cast<long long>(out.stride));
                if (R_SUCCEEDED(r)) {
                    armDCacheFlush(g_ind_buf, g_ind_size);
                    u32 changed = 0;
                    for (u32 i = 0; i < 0x1000; i++) { if (g_ind_buf[i] != 0xAB) { changed++; } }
                    LogLine("   *** 2450 SUCCEEDED *** changed=%u/4096  first16: "
                            "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                            changed, g_ind_buf[0], g_ind_buf[1], g_ind_buf[2], g_ind_buf[3],
                            g_ind_buf[4], g_ind_buf[5], g_ind_buf[6], g_ind_buf[7],
                            g_ind_buf[8], g_ind_buf[9], g_ind_buf[10], g_ind_buf[11],
                            g_ind_buf[12], g_ind_buf[13], g_ind_buf[14], g_ind_buf[15]);
                    VicStage("ind:CAPTURED");
                    break;
                }
            }

            if (serviceIsActive(std::addressof(mgr_keep))) { serviceClose(std::addressof(mgr_keep)); }
            serviceClose(std::addressof(disp));
            serviceClose(std::addressof(vi_root));
            VicStage("ind:done");
        }

        /* ---- the debugger route -------------------------------------------
         * nvservices will not map another process's pages for us, and vi will
         * not populate an indirect layer without AM. But the kernel has one
         * mechanism designed for exactly this, and Atmosphere's own cheat
         * engine dmnt uses it against running games at 60 Hz:
         *
         *     svcDebugActiveProcess -> svcQueryDebugProcessMemory
         *                           -> svcReadDebugProcessMemory
         *
         * DebugActiveProcess STOPS the target. Our logger does an SD write per
         * line, which would freeze the game for hundreds of ms, so everything
         * is collected silently while attached and logged only after detaching.
         * Closing the debug handle resumes the process. Read-only: the NPDM
         * deliberately omits WriteDebugProcessMemory and TerminateDebugProcess.
         *
         * The three kernel gates, read straight out of mesosphere (M34):
         *
         *   kern_svc_debug.cpp:28   DebugActiveProcess needs
         *                             IsDebugMode() || CanForceDebugProd()
         *   kern_svc_debug.cpp:38   ...and
         *                             target->IsPermittedDebug()
         *                             || CanForceDebug() || CanForceDebugProd()
         *   kern_svc_debug.cpp:232/276  Query/ReadDebugProcessMemory need
         *                             IsDebugMode() || CanForceDebugProd()
         *
         * M33 declared none of those NPDM debug flags, so its attach could only
         * ever have worked if the game itself were marked permitted-debug.
         * M34 adds "force_debug": true - the same flag creport and dmnt.gen2
         * declare - which satisfies the second gate unconditionally.
         *
         * And the read itself is NOT blocked by the framebuffer's attributes:
         * kern_k_page_table_base.cpp:2743 checks state/permission with an
         * attribute mask of None, so MemoryAttribute_DeviceShared - which every
         * nvmap-pinned page carries - does not disqualify the range. That is the
         * whole reason this route can work where nvmap FROM_ID could not.
         *
         * Not done here, deliberately: after attaching, draining GetDebugEvent
         * and calling ContinueDebugEvent(ExceptionHandled | ContinueAll) would
         * let the game keep running while we stay attached - which is how dmnt
         * reads cheat addresses at 60 Hz, and is what a streaming capture would
         * need. Both SVCs are already in our NPDM. This one-shot probe keeps the
         * game stopped instead, because a frozen frame is the cleaner sample. */
        struct RegionHit { u64 base; u64 size; u32 state; u32 perm; u32 attr; u32 devices; };

        /* The swapchain is ONE nvmap object: three slots of 8,847,360 B, laid out
         * contiguously at the offsets the binder parcels already handed us. */
        constexpr u64 FbSlotSize   = 8847360ull;
        constexpr u64 FbSwapSize   = 3ull * FbSlotSize;               /* 26,542,080 */
        constexpr u64 FbSlotOff[3] = { 0ull, 0x870000ull, 0x10E0000ull };

        struct FbCandidate { u64 addr; u64 region_base; u32 lane; u32 varied; u8 head[3][16]; };

        /* One block-row: 120 blocks x 8192 B, covering the full 1920 px width by
         * 128 rows, contiguous. Nine of them are exactly one 8,847,360 B slot. */
        constexpr u64 FbBlockRow = 983040ull;

        /* M35 found it. Region base 0x10851e6000, size EXACTLY 26,542,080 - three
         * slots, and the same size nvmap PARAM reported for handle 1268 - with the
         * opaque-pixel signature at all three slot offsets:
         *
         *   slot0 ff fb ff ff | slot1 ff f7 ff ff | slot2 ff f4 ff ff
         *
         * Same lane constant, the varying lane differing per slot: three
         * successive frames of a near-white top-left corner. That is the
         * swapchain. Exactly one candidate survived ~24,000 probed offsets.
         *
         * Two things M35 got wrong, fixed here:
         *   - it reported the offset against big[0] rather than the region the
         *     candidate was actually found in (cosmetic, but it read as 0x11d79000
         *     when the true answer is offset 0 of an exactly-sized region);
         *   - it scanned 24,000 offsets and burned its whole read budget when an
         *     exactly-26,542,080-byte region is a dead giveaway. Check those
         *     first: the freeze drops from ~340 ms to ~1 ms.
         *
         * ADDRESSES ARE NOT STABLE. The same region was at 0x14f5e6d000 one boot
         * and 0x107346d000 the next. It must be located at runtime, every time. */
        /* M36 matched on an all-0xFF corner, so every lane looked "opaque" and
         * lane 0 won by being first. The real alpha lane is 3: the captured
         * strip reads aa aa af ff / ab ab af ff, i.e. A8B8G8R8 stored
         * little-endian as R,G,B,A. Hence "opaque pixels 0/245760" - the stat
         * counted lane 0, which is red. Two fixes: the fallback scan now really
         * does reject a uniform block (M36 computed `varied` and never acted on
         * it), and the alpha lane is measured from the strip rather than trusted
         * from 16 bytes of white. */
        s32 FbPixelLane(const u8 *p, u32 *out_varied) {
            for (u32 lane = 0; lane < 4; ++lane) {
                bool opaque = true;
                for (u32 i = 0; i < 16; ++i) {
                    if (p[i * 4 + lane] != 0xFF) { opaque = false; break; }
                }
                if (!opaque) { continue; }

                u32 varied = 0;
                for (u32 o = 0; o < 4; ++o) {
                    if (o == lane) { continue; }
                    for (u32 i = 1; i < 16; ++i) {
                        if (p[i * 4 + o] != p[o]) { ++varied; break; }
                    }
                }
                if (varied == 0) { continue; }          /* uniform block - not a frame */
                if (out_varied != nullptr) { *out_varied = varied; }
                return static_cast<s32>(lane);
            }
            return -1;
        }

        /* Stream one whole slot out to the SD card, 64 KB at a time, while the
         * game runs. 8,847,360 B = 120 blocks x 8192 B x 9 block-rows = a
         * 1920x1152 block-linear surface, of which the top 1080 rows are the
         * frame. De-swizzling happens on the PC (tools/deswizzle.py). */
        constexpr const char *FrameBinPath = "sdmc:/applet-mitm-frame.bin";
        constexpr const char *FrameTxtPath = "sdmc:/applet-mitm-frame.txt";

        bool WriteBufToSd(const char *path, const void *buf, size_t len) {
            fs::DeleteFile(path);
            if (R_FAILED(fs::CreateFile(path, static_cast<s64>(len)))) { return false; }
            fs::FileHandle f;
            if (R_FAILED(fs::OpenFile(std::addressof(f), path, fs::OpenMode_Write))) { return false; }
            const auto wrc = fs::WriteFile(f, 0, buf, len, fs::WriteOption::Flush);
            fs::CloseFile(f);
            if (R_FAILED(wrc)) { LogLine("   WriteBufToSd(%s) rc=0x%x", path, wrc.GetValue()); }
            return R_SUCCEEDED(wrc);
        }

        /* ---- M78: SD writes that can be trusted ---------------------------
         *
         * M77 Run C decoded correctly on the console, and the nvjpg-dec.rgba it
         * left on the card held recycled FAT clusters - a fragment of this
         * run's own log, Mario Kart asset names - instead of the output. The
         * write handed fs::WriteFile the UNCACHED engine buffer, and
         * mesosphere refuses any IPC buffer with the Uncached attribute
         * (kern_k_page_table_base.cpp, SetupForIpcClient's test_attr_mask
         * for Ipc, NonSecureIpc and NonDeviceIpc alike). CreateFile had
         * already allocated the clusters, so a file of the right size existed
         * and nothing said the write had failed, because its Result was
         * discarded. M41/M42 hit exactly this and left the lesson in the
         * strip-dump comment below; M76 repeated it anyway.
         *
         * So: the source must be cached memory, every fs Result is checked and
         * logged, the file is read back and compared byte for byte, and the
         * FNV-1a of what was written goes in the log, where the PC can compare
         * it with the file it copied off the card. */
        constexpr u32 Fnv1a32(const u8 *p, size_t n) {
            u32 h = 0x811C9DC5u;
            for (size_t i = 0; i < n; ++i) { h = (h ^ p[i]) * 0x01000193u; }
            return h;
        }

        /* `src` must be normal cached memory; `verify` is scratch of at least
         * `len` bytes, also cached. One retry on any failure. */
        bool WriteSdVerified(const char *path, const u8 *src, size_t len, u8 *verify, u32 *out_fnv) {
            const u32 fnv = Fnv1a32(src, len);
            if (out_fnv != nullptr) { *out_fnv = fnv; }
            for (u32 attempt = 1; attempt <= 2; ++attempt) {
                static_cast<void>(fs::DeleteFile(path));   /* absent is fine */
                Result rc = fs::CreateFile(path, static_cast<s64>(len));
                if (R_FAILED(rc)) { LogLine("   sd(%s) #%u CreateFile rc=0x%x", path, attempt, rc.GetValue()); continue; }
                fs::FileHandle f;
                rc = fs::OpenFile(std::addressof(f), path, fs::OpenMode_Write);
                if (R_FAILED(rc)) { LogLine("   sd(%s) #%u OpenFile(write) rc=0x%x", path, attempt, rc.GetValue()); continue; }
                rc = fs::WriteFile(f, 0, src, len, fs::WriteOption::Flush);
                fs::CloseFile(f);
                if (R_FAILED(rc)) { LogLine("   sd(%s) #%u WriteFile(%zu B) rc=0x%x", path, attempt, len, rc.GetValue()); continue; }

                rc = fs::OpenFile(std::addressof(f), path, fs::OpenMode_Read);
                if (R_FAILED(rc)) { LogLine("   sd(%s) #%u OpenFile(read-back) rc=0x%x", path, attempt, rc.GetValue()); continue; }
                size_t got = 0;
                rc = fs::ReadFile(std::addressof(got), f, 0, verify, len);
                fs::CloseFile(f);
                if (R_FAILED(rc) || got != len) {
                    LogLine("   sd(%s) #%u read-back rc=0x%x got %zu of %zu B", path, attempt, rc.GetValue(), got, len);
                    continue;
                }
                size_t bad = 0;
                while (bad < len && verify[bad] == src[bad]) { ++bad; }
                if (bad != len) {
                    LogLine("   sd(%s) #%u read-back DIFFERS at byte %zu (wrote %02x, read %02x)", path, attempt, bad, src[bad], verify[bad]);
                    continue;
                }
                LogLine("   sd(%s): %zu B written, read back identical, fnv1a32=%08x", path, len, fnv);
                return true;
            }
            LogLine("   sd(%s): FAILED after 2 attempts - the file on the card is NOT this data (fnv1a32 would be %08x)", path, fnv);
            return false;
        }

        /* For engine output: copy out of the uncached nvmap buffer into the
         * cached stage buffer first, then write. */
        bool WriteEngineOutputToSd(const char *path, const u8 *uncached_src, size_t len, u32 *out_fnv) {
            const size_t slot = (len + 0xFFF) & ~static_cast<size_t>(0xFFF);
            if (g_stage_buf == nullptr || 2 * slot > StreamStageSize || g_ind_size < FbBlockRowStage + 2 * slot) {
                LogLine("   sd(%s): no cached stage buffer for %zu B - not writing", path, len);
                return false;
            }
            std::memcpy(g_stage_buf, uncached_src, len);
            return WriteSdVerified(path, g_stage_buf, len, g_stage_buf + slot, out_fnv);
        }

        constexpr const char *StripBinPath = "sdmc:/applet-mitm-strip.bin";
        constexpr const char *VicBinPath   = "sdmc:/applet-mitm-vic.bin";

        bool DumpSlotToSd(::ams::svc::Handle dbg, u64 src, u64 *out_ns, u32 *out_chunks) {
            fs::DeleteFile(FrameBinPath);
            if (R_FAILED(fs::CreateFile(FrameBinPath, static_cast<s64>(FbSlotSize)))) { return false; }
            fs::FileHandle f;
            if (R_FAILED(fs::OpenFile(std::addressof(f), FrameBinPath, fs::OpenMode_Write))) { return false; }

            const u64 t0 = armTicksToNs(armGetSystemTick());
            u32 chunks = 0;
            bool ok = true;
            for (u64 done = 0; done < FbSlotSize; done += 0x10000) {
                const u64 n = (FbSlotSize - done < 0x10000) ? (FbSlotSize - done) : 0x10000;
                if (!DbgRead(dbg, g_ind_buf, src + done, n)) { ok = false; break; }
                const auto opt = (done + n >= FbSlotSize) ? fs::WriteOption::Flush : fs::WriteOption::None;
                if (R_FAILED(fs::WriteFile(f, static_cast<s64>(done), g_ind_buf, n, opt))) { ok = false; break; }
                ++chunks;
            }
            *out_ns     = armTicksToNs(armGetSystemTick()) - t0;
            *out_chunks = chunks;
            fs::CloseFile(f);
            return ok;
        }

        /* ---- M59: the streaming prototype --------------------------------
         * A composition of proven pieces, not new engine work: the debug-SVC
         * slot read (5.6 ms at 1571 MB/s, M56), the VIC scaled blit (the BEST
         * variant already does a uniform 4x downscale, M43), and the USB bulk
         * transport (M57, byte-exact).
         *
         * LATENCY is the design goal, so the loop never queues. Each iteration
         * takes the slot the game has JUST presented and discards whatever
         * arrived while we were busy - a backlog would only add delay, and a
         * dropped frame is cheaper than a late one.
         *
         * THROUGHPUT comes from overlap. The post is asynchronous, so frame N's
         * transfer runs concurrently with frame N+1's capture. Serially 480x270
         * costs 5.6 + vic + copy + 12.4 ms and caps near 43 fps; overlapped the
         * transfer alone is the bottleneck and 60 fps fits.
         *
         * g_vic_dst_buf is UNCACHED nvmap memory - handing that to any I/O path
         * is what made every VIC dump fail in M41/M42 - so each frame is staged
         * into cached memory that already carries its header, giving one URB
         * per frame rather than two. */
        struct __attribute__((packed)) SftHdrWire {
            u32 magic; u16 version; u16 flags;
            u32 width, height, stride, length, block_h_log2, kind;
        };
        static_assert(sizeof(SftHdrWire) == 32, "must match sft_hdr_t in tools/raw-recv/raw-recv.c");

        /* ---- M60: CPU point-sample downscale, no VIC ---------------------
         * M59c measured the VIC at 119,023 us per full-frame blit - 7x the
         * whole 60 fps budget - and that is the lesser problem. nvnflinger
         * composites on the SAME engine and the SAME syncpoint 12 we submit to,
         * so a tight blit loop starved the compositor: the game fell to 3.8 fps
         * during the run and never recovered. The VIC is fine for a one-shot
         * blit and unusable as a per-frame stage.
         *
         * Reading straight out of the block-linear capture costs no engine time
         * and cannot contend with the compositor. At an exact 4x reduction the
         * arithmetic is unusually kind: output pixel x lands on byte 16*x, which
         * is always a 16-byte group boundary, so each output pixel is one
         * aligned 4-byte read. No filtering - this is a point sample, so it
         * aliases; correctness and frame rate first. */
        inline u32 BlockLinearOffset(u32 byte_x, u32 y) {
            const u32 block_y  = y / 128;          /* block = 16 gobs x 8 rows */
            const u32 y_in_blk = y % 128;
            const u32 gob_y    = y_in_blk / 8;
            const u32 yy       = y_in_blk % 8;
            const u32 block_x  = byte_x / 64;      /* gob is 64 B wide         */
            const u32 xg       = byte_x % 64;
            const u32 base     = (block_y * 120u + block_x) * 8192u;   /* 120 blocks/row */
            const u32 in_gob   = ((xg / 32u) * 256u) + ((yy / 2u) * 64u)
                               + (((xg % 32u) / 16u) * 32u) + ((yy % 2u) * 16u);
            return base + gob_y * 512u + in_gob;
        }

        /* Retained as a fallback: it needs no engine, no pin and no syncpoint,
         * so it still works if the VIC is ever unavailable. M67 streams through
         * the VIC instead - 1.5 bytes/pixel against this one's 4, and 0.8 ms of
         * engine time against ~4.3 ms of CPU. */
        [[maybe_unused]] void DownscalePoint(const u8 *src, u8 *dst, u32 out_w, u32 out_h, u32 step) {
            for (u32 oy = 0; oy < out_h; ++oy) {
                const u32 sy = oy * step;
                u8 *drow = dst + static_cast<size_t>(oy) * out_w * 4;
                for (u32 ox = 0; ox < out_w; ++ox) {
                    std::memcpy(drow + ox * 4, src + BlockLinearOffset(ox * step * 4u, sy), 4);
                }
            }
        }

        void StreamFrames(::ams::svc::Handle dbg, u64 slot_base,
                          u32 vfd, u32 cmd_handle, u32 syncpt,
                          u32 cfg_addr, u32 dst_addr, u32 src_pin,
                          u32 wantW = 0, u32 wantH = 0, u32 wantFrames = 0) {
            const u32 W = (wantW != 0) ? wantW : g_stream_w;
            const u32 H = (wantH != 0) ? wantH : g_stream_h;
            const u32 nframes = (wantFrames != 0) ? wantFrames : g_stream_frames;
            /* M67: 1.5 bytes/pixel. The VIC writes the NV12 plane layout but
             * performs no colour conversion - it packs raw channels (luma
             * plane = B, chroma even = R, chroma odd = G), i.e. 4:2:0
             * subsampled RGB. The host undoes the permutation for free, so we
             * get the 2.67x reduction without the colour matrix that three
             * hardware runs failed to program. */
            const size_t out_bytes  = static_cast<size_t>(W) * static_cast<size_t>(H) * 3 / 2;
            const size_t wire_bytes = sizeof(SftHdrWire) + out_bytes;

            if (out_bytes > StreamStageSize) {
                LogLine("   stream: %ux%u needs %zu B but a stage buffer is %zu - refusing",
                        W, H, out_bytes, StreamStageSize);
                return;
            }
            if (g_stream_stage[0] == nullptr || g_stream_stage[1] == nullptr) {
                LogLine("   stream: stage buffers absent - heap too small"); return;
            }
            /* The VIC scales to arbitrary sizes; only the retired CPU
             * point-sampler needed exact uniform divisors. Even dimensions are
             * still required because chroma is half-resolution in both axes. */
            if (W == 0 || H == 0 || (W & 1) != 0 || (H & 1) != 0) {
                LogLine("   stream: %ux%u must have even dimensions (4:2:0 chroma)", W, H);
                return;
            }
            if (src_pin == 0 || cfg_addr == 0 || dst_addr == 0) {
                LogLine("   stream: engine resources missing (pin=%x cfg=%x dst=%x)", src_pin, cfg_addr, dst_addr);
                return;
            }
            if (!UsbReady()) {
                LogLine("   stream: USB not Configured - nothing to stream to"); return;
            }

            g_vic_quiet = true;
            LogLine("   ---- STREAMING %ux%u packed-420 via VIC, up to %u frames (%zu B/frame) ----",
                    W, H, nframes, wire_bytes);

            /* the header never changes, so write it into both stages once */
            SftHdrWire h = {};
            h.magic  = 0x52544653u;          /* "SFTR" */
            h.version = 1;
            h.width  = W;  h.height = H;  h.stride = W * 4;
            h.length = static_cast<u32>(out_bytes);
            h.block_h_log2 = 0;              /* the VIC output is LINEAR */
            h.kind         = 0;
            h.flags        = 1;              /* 1 = 4:2:0 packed RGB (B / R / G) */
            h.stride       = W;              /* luma-plane pitch in bytes */
            std::memcpy(g_usb_hdr, std::addressof(h), sizeof(h));

            /* source: the captured slot, exactly as the binder parcels describe it */

            /* source: the captured slot, exactly as the binder parcels
             * describe it - block-linear, kind 0xFE, block_height_log2 4 */
            const SrcDesc stream_src{ 1920, 1080, 1920,
                                      vic::BLK_KIND_GENERIC_16Bx2, 4,
                                      vic::PIXFMT_A8R8G8B8, vic::CACHE_WIDTH_64Bx4,
                                      1920, 1080 };

            u32 seen   = g_queue_count.load(std::memory_order_relaxed);
            const u32 q_at_start = seen;
            u32 parity = 0, urb = 0, sent = 0, dropped = 0;
            u32 stale_run = 0, stale_total = 0;
            bool pending = false;
            u64 t_read = 0, t_vic = 0, t_copy = 0, t_wait = 0;
            u64 worst = 0, best = ~UINT64_C(0);
            u32 timed = 0;
            const u64 loop_t0 = armTicksToNs(armGetSystemTick());

            for (u32 i = 0; i < nframes; ++i) {
                /* M59b: capture is NOT gated on the counter any more.
                 * Both M59 runs bailed here with "game stopped presenting"
                 * while the heartbeat showed the game emitting ~109 binder
                 * txns/s across the same window - so g_queue_count was not
                 * reporting what I assumed, and the run died on a diagnostic
                 * rather than on a real failure. Wait briefly for a fresh
                 * frame, then capture regardless: a duplicate frame costs one
                 * transfer and is visible in the output, whereas bailing costs
                 * the entire run. The counter is now only used to pick the slot
                 * and to account for drops. */
                u32 spins = 0;
                while (g_queue_count.load(std::memory_order_relaxed) == seen && spins < 20) {
                    os::SleepThread(TimeSpan::FromMilliSeconds(1));
                    ++spins;
                }
                const u32 now = g_queue_count.load(std::memory_order_relaxed);
                if (now != seen) {
                    dropped += (now - seen) - 1;    /* presented while we were busy */
                    stale_run = 0;
                } else {
                    ++stale_run; ++stale_total;
                    /* M67b: 240 (~5 s) ended a run on a MK8 loading screen,
                     * where the game legitimately presents almost nothing - the
                     * queue counter moved 14 frames in 7.6 s. A loading screen
                     * is not a dead game, so tolerate far more of it. */
                    if (stale_run >= 1200) {        /* ~25 s of genuinely nothing */
                        LogLine("   stream: no new frame for %u iterations - stopping at frame %u", stale_run, i);
                        break;
                    }
                }
                seen = now;

                const s32 slot = g_queue_slot.load(std::memory_order_relaxed);
                const u64 off  = (slot >= 0 && slot < 3) ? FbSlotOff[slot] : 0;

                const u64 f0 = armTicksToNs(armGetSystemTick());
                if (!DbgRead(dbg, g_ind_buf, slot_base + off, FbSlotSize)) {
                    LogLine("   stream: slot read failed at frame %u", i); break;
                }
                /* M60b: NO cache flush. It existed so the VIC could see our
                 * writes through the SMMU; the CPU point-sampler reads its own
                 * cached writes coherently. Flushing 8.8 MB per frame was
                 * 138,240 cache-line ops 60x a second, for nothing. */
                const u64 f1 = armTicksToNs(armGetSystemTick());

                /* The VIC reads our capture through the SMMU, so the cached
                 * writes ReadDebugProcessMemory just made must reach memory
                 * first. M60b dropped this flush because the CPU sampler read
                 * its own cache coherently; the engine does not. */
                armDCacheFlush(g_ind_buf, FbSlotSize);

                g_strip_src = stream_src;
                g_strip_out = OutDesc{ W, H, W, vic::PIXFMT_Y8_U8V8_N420 };
                const JobCtx vc{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr, src_pin, 0, 0, 0, 0, SelfSrc };
                if (!RunOneJob("st:vic", VicJob::BlitStrip, true, vc)) {
                    LogLine("   stream: VIC job failed at frame %u", i); break;
                }
                const u64 f2 = armTicksToNs(armGetSystemTick());

                /* g_vic_dst_buf is UNCACHED nvmap; stage through cached memory
                 * before it goes anywhere (the M41/M42 lesson). */
                std::memcpy(g_stream_stage[parity], g_vic_dst_buf, out_bytes);
                const u64 f3 = armTicksToNs(armGetSystemTick());

                /* the previous transfer has had the whole capture above to
                 * finish in; only now is it allowed to cost us anything */
                if (pending) {
                    size_t got = 0;
                    if (!UsbWaitAsync(urb, std::addressof(got))) {
                        LogLine("   stream: transfer stalled at frame %u", i); pending = false; break;
                    }
                    ++sent;
                }
                const u64 f4 = armTicksToNs(armGetSystemTick());

                size_t hsent = 0;
                if (!UsbSendBuffer(g_usb_hdr, sizeof(SftHdrWire), std::addressof(hsent))) {
                    LogLine("   stream: header send failed at frame %u", i); pending = false; break;
                }
                if (!UsbPostAsync(g_stream_stage[parity], out_bytes, std::addressof(urb))) {
                    LogLine("   stream: post failed at frame %u", i); pending = false; break;
                }
                pending = true;
                parity ^= 1;

                /* M60b: hand the core back. Every thread in this process is
                 * pinned to core 3 (kernel_flags lowest/highest_cpu_id 3),
                 * INCLUDING the mitm IPC thread that answers the game's vi:u
                 * calls. M60's first long run burned ~10 ms of solid CPU per
                 * iteration and starved it: the game stopped presenting for the
                 * entire 8.3 s stream (txn frozen at 3511) and resumed the
                 * instant we stopped. Sleeping is not politeness here, it is
                 * what keeps the game alive. */
                os::SleepThread(TimeSpan::FromMilliSeconds(2));

                t_read += f1 - f0; t_vic += f2 - f1; t_copy += f3 - f2; t_wait += f4 - f3;
                const u64 dt = f4 - f0;
                if (dt > worst) { worst = dt; }
                if (dt < best)  { best  = dt; }
                ++timed;
            }

            if (pending) {
                size_t got = 0;
                if (UsbWaitAsync(urb, std::addressof(got))) { ++sent; }
            }
            g_vic_quiet = false;

            const u64 loop_ns = armTicksToNs(armGetSystemTick()) - loop_t0;
            const u32 n = (timed > 0) ? timed : 1;
            const u64 fps_x10 = (loop_ns > 0) ? (UINT64_C(10000000000) * sent / loop_ns) : 0;
            LogLine("   stream: %u frames sent in %llu ms -> %llu.%llu fps  (%u presented frames dropped)",
                    sent, static_cast<unsigned long long>(loop_ns / 1000000),
                    static_cast<unsigned long long>(fps_x10 / 10),
                    static_cast<unsigned long long>(fps_x10 % 10), dropped);
            LogLine("   stream: avg per frame - read %llu us, vic %llu us, copy %llu us, usb wait %llu us",
                    static_cast<unsigned long long>(t_read / 1000 / n),
                    static_cast<unsigned long long>(t_vic  / 1000 / n),
                    static_cast<unsigned long long>(t_copy / 1000 / n),
                    static_cast<unsigned long long>(t_wait / 1000 / n));
            LogLine("   stream: queue counter %u -> %u over the run; %u stale iterations",
                    q_at_start, g_queue_count.load(std::memory_order_relaxed), stale_total);
            LogLine("   stream: frame time best %llu us, worst %llu us  (60 fps budget = 16667 us)",
                    static_cast<unsigned long long>((best == ~UINT64_C(0)) ? 0 : best / 1000),
                    static_cast<unsigned long long>(worst / 1000));
        }

        /* ---- M86: live mode ---------------------------------------------------
         *
         * The runs so far were one-shot probes: at wait=N seconds attach once,
         * stream a fixed number of frames, detach. "live" turns that into a
         * service that runs for the rest of the boot:
         *
         *   wait for a viewer (UsbViewerPresent: someone is reading the
         *   endpoint) and a game (pm:dmnt has an application, and it is
         *   presenting) -> attach -> find the swapchain -> drain + continue ->
         *   pump -> stream until the viewer or the game goes -> pump off,
         *   detach -> wait again.
         *
         * Closing the viewer, closing the game, or starting another game each
         * end one session and the next one starts on its own. Only an NVENC
         * stall ends it for good (the channel is left open, M74), and so does
         * a swapchain that is never found for the same game (no retry storm:
         * the next game gets a fresh try). The swapchain finder here is the
         * exact-size one - three 1920x1080 A8B8G8R8 slots, what MK8 uses; a
         * game with another layout is reported and skipped. */
        bool FindSwapchainBySize(::ams::svc::Handle dbg, u64 want, u64 *out) {
            u64 addr = 0, best = 0, best_size = ~UINT64_C(0);
            /* Prefer the exact-size region the display also maps (device_count
             * >= 2) when several match - a boot seed of SwitchU once took the
             * first 7.8 MB device block and tore without binder fences. */
            u64 exact = 0;
            u32 exact_devc = 0, exact_n = 0;
            /* v0.7.14: runs of adjacent device-mapped regions. Pokemon Violet
             * keeps its buffers in one 280 MB object; after the stream dropped
             * on a loading screen the re-attach found no region that size or
             * larger (#20, "swapchain (280363008 B) NOT FOUND") - the game had
             * changed part of the mapping, splitting the region's entry in two
             * or more that still sit end to end. */
            u64 run_base = 0, run_size = 0, run_exact = 0, run_best = 0, run_best_size = ~UINT64_C(0);
            u32 run_parts = 0, exact_parts = 0;
            auto end_run = [&]() {
                if (run_parts > 1 && run_size == want && run_exact == 0) { run_exact = run_base; exact_parts = run_parts; }
                if (run_parts > 1 && run_size > want && run_size < run_best_size) { run_best = run_base; run_best_size = run_size; }
                run_size = 0; run_parts = 0;
            };
            for (u32 steps = 0; steps < 16384; ++steps) {
                ::ams::svc::MemoryInfo mi = {};
                ::ams::svc::PageInfo   pi = {};
                if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { break; }
                const u32  attr = static_cast<u32>(mi.attribute);
                const bool dev  = (attr & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count > 0;
                if (dev && mi.size == want) {
                    ++exact_n;
                    if (exact == 0 || mi.device_count > exact_devc) {
                        exact = mi.base_address;
                        exact_devc = mi.device_count;
                    }
                }
                /* v0.1.1b: some homebrew keeps its framebuffers inside a larger
                 * device-mapped block (Run AE: two 1280x720 slots at +0xF0000
                 * and +0x4B0000 of one allocation) - the smallest such block
                 * that can hold them, if no region is exactly their size */
                if (dev && mi.size > want && mi.size < best_size) { best = mi.base_address; best_size = mi.size; }
                if (dev) {
                    if (run_parts == 0 || run_base + run_size != mi.base_address) { end_run(); run_base = mi.base_address; }
                    run_size += mi.size; ++run_parts;
                } else {
                    end_run();
                }
                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { break; }
                addr = next;
            }
            end_run();
            if (exact != 0) {
                if (exact_n > 1) {
                    LogLine("   swapchain: %u regions of exactly %llu B - using 0x%010llx (device mappings %u)",
                            exact_n, static_cast<unsigned long long>(want),
                            static_cast<unsigned long long>(exact), exact_devc);
                }
                *out = exact;
                return true;
            }
            if (run_exact != 0) {
                LogLine("   swapchain: %llu B in %u adjacent device-mapped regions at 0x%010llx", static_cast<unsigned long long>(want), exact_parts,
                        static_cast<unsigned long long>(run_exact));
                *out = run_exact;
                return true;
            }
            if (best_size != ~UINT64_C(0)) {
                LogLine("   swapchain: no region of exactly %llu B; using the smallest device-mapped one that holds it (%llu B)",
                        static_cast<unsigned long long>(want), static_cast<unsigned long long>(best_size));
                *out = best;
                return true;
            }
            if (run_best_size != ~UINT64_C(0)) {
                LogLine("   swapchain: no region holds %llu B; using the smallest run of adjacent device-mapped ones that does (%llu B at 0x%010llx)",
                        static_cast<unsigned long long>(want), static_cast<unsigned long long>(run_best_size), static_cast<unsigned long long>(run_best));
                *out = run_best;
                return true;
            }
            return false;
        }

        /* Where each slot's buffer may be, when no region is exactly the
         * swapchain (FindSwapchainBySize fell back to "the smallest region
         * that holds it", which in a homebrew app is as likely its texture
         * memory - Moonlight streamed its box art). Which candidate is which
         * slot is worked out while streaming (NvfSession::Calibrate).
         *
         * One nvmap object per slot (GameSurface::separate - Smash Ultimate,
         * Moonlight): every device-mapped region that is a whole number of
         * buffers, each rounded up to a power-of-two alignment (Moonlight
         * keeps a 3.75 MB 720p buffer in a 4 MB block), gives one candidate
         * per buffer - adjacent buffers can share one memory block.
         * One object for every slot (DuckStation: two slots at 0 and
         * 0x3C0000): every device-mapped region that holds the whole set
         * gives one candidate per slot, its base plus that slot's offset. */
        u32 FindSlotCandidates(::ams::svc::Handle dbg, u64 buf, const u32 *slot_off, u32 nslots, bool separate, u64 *out, u32 max, u32 *devc = nullptr) {
            if (buf == 0 || nslots == 0) { return 0; }
            static constexpr u64 Aligns[] = { 0x1000, 0x10000, 0x20000, 0x40000, 0x100000, 0x200000, 0x400000 };
            u64 span = buf;
            for (u32 k = 0; k < nslots; ++k) { if (slot_off[k] + buf > span) { span = slot_off[k] + buf; } }
            u64 addr = 0;
            u32 n = 0;
            for (u32 steps = 0; steps < 16384 && n < max; ++steps) {
                ::ams::svc::MemoryInfo mi = {};
                ::ams::svc::PageInfo   pi = {};
                if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { break; }
                const u32  attr = static_cast<u32>(mi.attribute);
                const bool dev  = (attr & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count > 0;
                if (dev && separate) {
                    for (const u64 a : Aligns) {
                        const u64 step = (buf + a - 1) & ~(a - 1);
                        if (mi.size % step == 0 && mi.size / step <= 8) {
                            for (u64 o = 0; o < mi.size && n < max; o += step) { if (devc) { devc[n] = mi.device_count; } out[n++] = mi.base_address + o; }
                            break;
                        }
                    }
                } else if (dev && mi.size >= span) {
                    /* v0.7.3: what kind of region - Sonic Frontiers has two 640 MB
                     * pools laid out alike, and the matcher once took the wrong one */
                    LogLine("     region 0x%010llx, %llu MB: state 0x%x attr 0x%x perm 0x%x, device mappings %u, ipc %u",
                            static_cast<unsigned long long>(mi.base_address), static_cast<unsigned long long>(mi.size >> 20),
                            static_cast<u32>(mi.state), attr, static_cast<u32>(mi.permission), mi.device_count, mi.ipc_count);
                    for (u32 k = 0; k < nslots && n < max; ++k) { if (devc) { devc[n] = mi.device_count; } out[n++] = mi.base_address + slot_off[k]; }
                }
                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { break; }
                addr = next;
            }
            /* Device mappings can split a buffer or merge its allocation
             * with neighbouring resources. Divisibility alone then omits the
             * real slot (observed in The Witcher 3). Keep the old candidates
             * first; also sample the boundaries of contiguous mapped runs.
             * The temporal matcher still has to identify each slot. */
            if (separate) {
                u32 added = 0, maps = 0;
                auto add = [&](u64 base) {
                    for (u32 k = 0; k < n; ++k) {
                        if (sft::slots::OverlappingBuffers(out[k], base, buf)) { return; }
                    }
                    if (n < max) { out[n] = base; if (devc) { devc[n] = 1; } ++n; ++added; }
                };
                u64 run_base = 0, run_end = 0;
                auto finish = [&]() {
                    if (run_end - run_base >= buf) {
                        add(run_base);
                        add(run_end - buf);
                    }
                    run_base = run_end = 0;
                };
                addr = 0;
                for (u32 steps = 0; steps < 16384 && n < max; ++steps) {
                    ::ams::svc::MemoryInfo mi = {};
                    ::ams::svc::PageInfo pi = {};
                    if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { break; }
                    const bool dev = (static_cast<u32>(mi.attribute) & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count > 0;
                    if (dev) {
                        if (run_end != mi.base_address) { finish(); run_base = mi.base_address; }
                        run_end = mi.base_address + mi.size;
                        if (mi.size >= buf) { add(mi.base_address); add(mi.base_address + mi.size - buf); }
                        ++maps;
                    } else { finish(); }
                    const u64 next = mi.base_address + mi.size;
                    if (next <= addr) { break; }
                    addr = next;
                }
                finish();
                /* one line, not one per mapping: this runs at every stream start */
                if (added != 0) { LogLine("   slot candidates: %u more from the edges of %u device mappings", added, maps); }
                for (u32 i = 1; i < n; ++i) {
                    for (u32 j = i; j > 0 && out[j - 1] > out[j]; --j) {
                        std::swap(out[j - 1], out[j]);
                        if (devc) { std::swap(devc[j - 1], devc[j]); }
                    }
                }
            }
            return n;
        }

        /* the region the swapchain is in: exactly the set's size (MK8, Smash's
         * first slot), or the smallest that holds it. When that is not the
         * whole story (one object per slot, homebrew in larger blocks) the
         * stream's NvfSession::PrepareSlots finds the slot buffers and matches
         * them while streaming (v0.7.3, from WillMidia's PR #4 - it replaces
         * v0.7.1's calibration before the stream, which held the picture back
         * 2-6 s and never started on a still screen). */
        bool LocateSwapchain(::ams::svc::Handle dbg, GameSurface &geo, u64 *base, const char *who) {
            AMS_UNUSED(who);
            u64 want = FbSwapSize;
            if (geo.num_slots != 0 && geo.buf_size != 0) {
                u32 top = 0;
                for (u32 k = 0; k < geo.num_slots && k < 8; ++k) { if (geo.slot_offset[k] > top) { top = geo.slot_offset[k]; } }
                want = static_cast<u64>(top) + geo.buf_size;
            }
            /* v0.7.14: the same buffer set as the last session (a re-attach
             * after a drop): where it was, if that is still device-mapped */
            static u64 s_base = 0, s_want = 0;
            static u32 s_gen = 0;
            if (FindSwapchainBySize(dbg, want, base)) { s_base = *base; s_want = want; s_gen = geo.generation; return true; }
            if (s_base != 0 && s_want == want && s_gen == geo.generation) {
                ::ams::svc::MemoryInfo mi = {};
                ::ams::svc::PageInfo   pi = {};
                if (DbgQuery(dbg, std::addressof(mi), std::addressof(pi), s_base) &&
                    ((static_cast<u32>(mi.attribute) & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count > 0)) {
                    LogLine("   swapchain: not found by size - using the last session's address 0x%010llx (the same buffers)", static_cast<unsigned long long>(s_base));
                    *base = s_base;
                    return true;
                }
            }
            /* Split large pools (e.g. Pokemon Scarlet/Violet's 280 MB object with holes):
             * fall back to locating a single slot buffer size so PrepareSlots can match
             * the per-slot buffers individually. */
            if (geo.num_slots > 0 && geo.buf_size > 0 && want > geo.buf_size &&
                FindSwapchainBySize(dbg, geo.buf_size, base)) {
                LogLine("   %s: swapchain (%llu B) split/not contiguous; falling back to per-slot search (%u B) at 0x%010llx",
                        who, static_cast<unsigned long long>(want), geo.buf_size, static_cast<unsigned long long>(*base));
                return true;
            }
            return false;
        }

        /* Fill GameSurface for an already-running Album / SwitchU (100D) when
         * binder setPreallocatedBuffer was missed (process started before vi:m). */
        bool DiscoverAlbumSurface(::ams::svc::Handle dbg, GameSurface *out) {
            /* Soak sizes: SwitchU 1280x720 × 2 slots ≈ 3932160 B each (7864320 total).
             * Also try stock-ish 720p/1080p contiguous layouts. */
            static constexpr u64 Wants[] = {
                7864320ull,                 /* 2 × 3932160 (SwitchU) */
                2ull * 8847360ull,          /* 2 × 1080p slot */
                3ull * 8847360ull,          /* 3 × 1080p (FbSwapSize) */
                3ull * 3932160ull,
            };
            u64 base = 0, want = 0;
            for (const u64 w : Wants) {
                if (FindSwapchainBySize(dbg, w, std::addressof(base))) { want = w; break; }
            }
            if (want == 0) { return false; }
            GameSurface g = {};
            if (want == 7864320ull || want == 3ull * 3932160ull) {
                g.width = 1280; g.height = 720; g.stride_px = 1280;
                g.buf_size = 3932160u;
                g.num_slots = (want == 7864320ull) ? 2u : 3u;
            } else {
                g.width = 1920; g.height = 1080; g.stride_px = 1920;
                g.buf_size = 8847360u;
                g.num_slots = static_cast<u32>(want / 8847360ull);
            }
            g.block_h_log2 = 4;
            g.color_format = 0x100532120ull;   /* A8B8G8R8 - matches SwitchU soak */
            g.layout = 3;
            g.pix_format = vic::PIXFMT_A8B8G8R8;
            for (u32 k = 0; k < g.num_slots && k < 8; ++k) {
                g.slot_offset[k] = k * g.buf_size;
                g.slot_nvmap[k] = 1;
            }
            g.generation = g_applet_surface.generation + 1;
            g.armed = true;
            *out = g;
            LogLine("   live-ui: discovered Album/SwitchU swapchain %llu B (%ux%u, %u slot(s)) at 0x%010llx",
                    static_cast<unsigned long long>(want), g.width, g.height, g.num_slots,
                    static_cast<unsigned long long>(base));
            return true;
        }

        /* 100D already up before our vi:m mitm - seed target pid + surface so
         * the live loop can attach like post-HOME Album/hbmenu (no stock vi
         * shared buffer; UiSourceFind fails). */
        bool SeedRunningAlbumSurface() {
            static bool s_tried = false;
            static bool s_ok = false;
            if (s_ok && g_applet_surface.armed && g_applet_target_pid.load(std::memory_order_relaxed) != 0) { return true; }
            if (s_tried && !s_ok) { return false; }   /* one failed probe per boot until a binder fills it */
            os::ProcessId ap{};
            if (R_FAILED(::ams::pm::dmnt::GetProcessId(std::addressof(ap), ncm::ProgramId{UINT64_C(0x010000000000100D)})) || ap.value == 0) {
                return false;
            }
            /* Binder already taught us the geometry - just remember the pid */
            if (g_applet_surface.armed) {
                g_applet_target_pid.store(ap.value, std::memory_order_relaxed);
                s_ok = true;
                return true;
            }
            s_tried = true;
            ::ams::svc::Handle dbg = ::ams::svc::InvalidHandle;
            if (!DmAttach(ap.value, std::addressof(dbg))) {
                LogLine("   live-ui: 100D pid %llu up but attach failed - cannot seed Album surface",
                        static_cast<unsigned long long>(ap.value));
                return false;
            }
            u32 nev = 0;
            static_cast<void>(DbgResume(dbg, std::addressof(nev)));
            GameSurface geo = {};
            const bool found = DiscoverAlbumSurface(dbg, std::addressof(geo));
            DbgDetach(dbg);
            if (!found) {
                LogLine("   live-ui: 100D pid %llu up but no Album/SwitchU swapchain found yet",
                        static_cast<unsigned long long>(ap.value));
                s_tried = false;   /* allow retry - buffers may appear shortly after boot */
                return false;
            }
            g_applet_surface = geo;
            g_applet_target_pid.store(ap.value, std::memory_order_relaxed);
            g_present_pid.store(ap.value, std::memory_order_relaxed);
            g_album_seed_no_binder.store(true, std::memory_order_relaxed);
            s_ok = true;
            LogLine("   live-ui: seeded Album/SwitchU from already-running 100D (pid %llu) - boot capture without binder history (content-sync slots)",
                    static_cast<unsigned long long>(ap.value));
            return true;
        }

        /* v0.7.14: the HOME menu or an applet, read out of vi (applet_mitm_uisource.hpp).
         * false: nothing was streamed (no shared buffer, no memory, no attach) */
        bool RunUiSession(u32 vfd, u32 nvmap_fd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 &sessions) {
            /* v0.7.16: not while a web applet is open - Super Mario 3D
             * All-Stars runs its games with OfflineWeb open; pressing "-"
             * moved its menu onto a layer of its own, this session followed
             * it (upside down) and the console went down a second later */
            /* nor the HOME menu over such a game: it came up fine, but closing
             * the game from there lets OfflineWeb grow to ~490 of the 500 MB
             * within one look at the pool, and with our 42 MB still in it the
             * console went down (LibAppletOf 2003-0008) */
            if (WebAppletOpen()) {
                static bool said = false;
                if (!said) { LogLine("   live-ui: a web applet is open - the HOME menu is not streamed meanwhile"); said = true; }
                return false;
            }
            u64 vpid = 0, base = 0;
            GameSurface ug = {};
            if (!UiSourceFind(std::addressof(vpid), std::addressof(base), std::addressof(ug))) {
                /* SwitchU replaces HOME: no stock vi shared buffer. Give cold-boot
                 * SwitchU ~3.5s to remount through vi:m (binders) before seeding
                 * content-sync slots — binders → fence path (~60fps); seed → ~14fps.
                 * Only with SwitchU: without it this is v0.7.20's "not found". */
                const bool swu = SwitchUOpen();
                if (swu && !g_applet_surface.armed) {
                    static bool said_wait = false;
                    if (!said_wait) {
                        LogLine("   live-ui: waiting up to 3.5s for 100D binders (SwitchU remount)");
                        said_wait = true;
                    }
                    /* Ask SwitchU to remount (fresh managed layer → binder handshake). */
                    constexpr const char NeedRemount[] = "sdmc:/config/switch-frame-tap/need_capture_remount";
                    static_cast<void>(fs::CreateDirectory("sdmc:/config/switch-frame-tap"));
                    static_cast<void>(fs::DeleteFile(NeedRemount));
                    static_cast<void>(fs::CreateFile(NeedRemount, 0));
                    for (u32 w = 0; w < 70 && !g_applet_surface.armed; ++w) {
                        os::SleepThread(TimeSpan::FromMilliSeconds(50));
                    }
                    static_cast<void>(fs::DeleteFile(NeedRemount));
                }
                if (swu && g_applet_surface.armed) {
                    static bool said_binder = false;
                    if (!said_binder) {
                        LogLine("   live-ui: vi shared buffer absent (SwitchU/Album) - using binder-taught 100D surface");
                        said_binder = true;
                    }
                    return false;
                }
                /* SwitchU replaces HOME: no stock vi shared buffer. Seed 100D so
                 * the live loop attaches via Album/hbmenu instead of live:no_game. */
                if (swu && SeedRunningAlbumSurface()) {
                    static bool said_seed = false;
                    if (!said_seed) {
                        LogLine("   live-ui: vi shared buffer absent (SwitchU/Album) - using seeded 100D surface");
                        said_seed = true;
                    }
                    return false;   /* not a vi UI session; applet_target path runs next */
                }
                static bool said = false;
                if (!said) { LogLine("   live-ui: vi's shared buffer not found - the HOME menu is not streamed"); said = true; }
                return false;
            }
            if (!CaptureAcquire("live-ui")) {
                VicStage("live-ui:no_memory");
                SetViewerReason(ViewerReason_NoMemory);
                os::SleepThread(TimeSpan::FromSeconds(2));
                return false;
            }
            SetViewerReason(ViewerReason_Starting);
            ::ams::svc::Handle dbg = ::ams::svc::InvalidHandle;
            const u64 f0 = armTicksToNs(armGetSystemTick());
            if (const Result ra = ::ams::svc::DebugActiveProcess(std::addressof(dbg), vpid); R_FAILED(ra)) {
                LogLine("   live-ui: attach to vi rc=0x%x", ra.GetValue());
                os::SleepThread(TimeSpan::FromSeconds(5));
                return false;
            }
            u32 nev = 0;
            const Result rr = DbgResume(dbg, std::addressof(nev));
            const u64 held_us = (armTicksToNs(armGetSystemTick()) - f0) / 1000;
            if (R_FAILED(rr)) { DbgDetach(dbg); os::SleepThread(TimeSpan::FromSeconds(2)); return false; }
            DebugPumpStart(dbg);
            ++sessions;
            g_live_sessions.store(sessions, std::memory_order_relaxed);
            LogLine("   live[%u]: the HOME menu / applets - attached to vi (pid %llu), held %llu us, %u attach events", sessions,
                    static_cast<unsigned long long>(vpid), static_cast<unsigned long long>(held_us), nev);
            g_game_presented_in_ui.store(false, std::memory_order_relaxed);
            g_session_surface = std::addressof(g_game_surface);   /* ug's generation is the game's */
            g_ui_session_active.store(true, std::memory_order_relaxed);
            StreamEnd end = StreamEnd::Failed;
            const bool ui_started = UiSourceStart(dbg, vpid, base);
            if (!ui_started && UiSourceIdle()) {
                /* v0.7.16: nothing drawing (a game's loading pause) - let go of
                 * vi at once and wait for the game, no 5 s pause */
                g_ui_session_active.store(false, std::memory_order_relaxed);
                DebugPumpStop();
                DbgDetach(dbg);
                return false;
            }
            if (ui_started) {
                g_reconfig_request.store(false, std::memory_order_relaxed);
                end = g_uvc_raw ? TryUvcRawStream(dbg, base, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr, std::addressof(ug))
                                : TryNvencStream(dbg, base, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr, true, std::addressof(ug));
            }
            UiSourceStop();
            g_ui_session_active.store(false, std::memory_order_relaxed);
            DebugPumpStop();
            DbgDetach(dbg);
            UiSourceLogStats("live-ui");
            g_live_fps_x10.store(0, std::memory_order_relaxed);
            g_live_game_fps_x10.store(0, std::memory_order_relaxed);
            static const char *const names[] = { "done", "a game is on screen", "the viewer went away", "NVENC stalled", "failed",
                                                 "restarting (new settings or a game's new buffers)", "turned off, or an applet needs the memory",
                                                 "a 1080p picture - setting up again on the full memory loan" };
            LogLine("   live[%u]: HOME-menu session ended - %s; detached from vi", sessions, names[static_cast<int>(end)]);
            if (end == StreamEnd::ViewerGone) { g_viewer_left.fetch_add(1, std::memory_order_relaxed); }
            if (end == StreamEnd::Failed) { os::SleepThread(TimeSpan::FromSeconds(5)); }
            return true;
        }

        /* v0.7.16: a game rebuilding its graphics (Kingdom Hearts II's
         * native build, switched docked/handheld from an overlay: four new
         * buffer sets in 30 s, then it was gone and the screen black) is not
         * attached to again in the middle of it - every attach stops the game
         * for a moment, and while it rebuilds it starts and ends threads, each
         * one an event it waits on us for (33 in one session, up to 7.8 ms).
         * Wait until its buffers stay the same and it presents again: 1 s,
         * or 3 s when it rebuilt three times within 20 s; at most 8 s. */
        void SettleAfterRebuild() {
            static constinit u64 s_rebuild_ns[3] = {};
            static constinit u32 s_rebuild_i = 0;
            const u64 now = armTicksToNs(armGetSystemTick());
            s_rebuild_ns[s_rebuild_i++ % 3] = now;
            const u64 oldest = s_rebuild_ns[s_rebuild_i % 3];
            const bool churning = s_rebuild_i >= 3 && now - oldest < UINT64_C(20000000000);
            const u64 quiet_ns = churning ? UINT64_C(3000000000) : UINT64_C(1000000000);
            const u64 pid = g_app_pid.load(std::memory_order_relaxed);
            u32 gen = g_game_surface.generation;
            u64 t_gen = now;
            for (;;) {
                os::SleepThread(TimeSpan::FromMilliSeconds(100));
                ViewerKeepAlive();   /* v0.7.17: the viewer hears from us meanwhile */
                const u64 t = armTicksToNs(armGetSystemTick());
                if (g_app_pid.load(std::memory_order_relaxed) != pid) { return; }   /* the game went away */
                if (g_game_surface.generation != gen) { gen = g_game_surface.generation; t_gen = t; }
                const u64 last_present = armTicksToNs(g_app_present_tick.load(std::memory_order_relaxed));
                const bool presenting = last_present != 0 && t > last_present && t - last_present < UINT64_C(200000000);
                if (presenting && t - t_gen >= quiet_ns) { break; }
                if (t - now >= UINT64_C(8000000000)) { break; }
            }
            const u64 waited = armTicksToNs(armGetSystemTick()) - now;
            if (churning || waited > UINT64_C(1500000000)) {
                LogLine("   live: the game %s its frame buffers - waited %llu ms for it to settle before attaching again",
                        churning ? "keeps rebuilding" : "rebuilt", static_cast<unsigned long long>(waited / 1000000));
            }
        }

        /* v0.7.19: an app that closes itself within a few seconds of the stream
         * attaching - TiCo's protected builds do (anti-debug, #31: its 33
         * threads gone 2.6 s after the attach, no fault) - goes on the
         * never-attach list, as "Stream this app" off in the overlay does, so
         * its next start runs untouched. Not the Homebrew Menu over a game
         * (hbl runs under the game's program id, which would then be skipped)
         * nor the Album's homebrew.
         * Only the first attach in the app's life counts, and only the second
         * start in a row that ends so: Kingdom Hearts, attached to again after
         * a look at the HOME menu and closed by the player 2.5 s later, was
         * skipped nine minutes into the game. */
        constexpr u64 AutoSkipNs = UINT64_C(6000000000);
        struct AttachRecord { u64 tid; u64 ns; bool candidate; };

        AttachRecord NoteAttach(u64 pid, bool applet_target) {
            AttachRecord r = { g_app_tid.load(std::memory_order_relaxed), armTicksToNs(armGetSystemTick()), false };
            static constinit u64 s_attached_pid = 0;
            if (applet_target) { return r; }
            const bool again = s_attached_pid == pid;
            s_attached_pid = pid;
            if (again || r.tid == 0 || g_pmdmnt_rc != 0) { return r; }
            os::NativeHandle h = os::InvalidNativeHandle;
            ncm::ProgramLocation loc = {};
            cfg::OverrideStatus st = {};
            if (R_SUCCEEDED(::ams::pm::dmnt::AtmosphereGetProcessInfo(std::addressof(h), std::addressof(loc), std::addressof(st), os::ProcessId{pid}))) {
                os::CloseNativeHandle(h);
                r.candidate = !st.IsHbl() && loc.program_id.value == r.tid;
            }
            return r;
        }

        void AutoSkipIfClosedAtOnce(const AttachRecord &a) {
            const u64 ms = (armTicksToNs(armGetSystemTick()) - a.ns) / UINT64_C(1000000);
            static constinit u64 s_once_tid = 0;
            if (!a.candidate) { return; }
            if (ms * UINT64_C(1000000) > AutoSkipNs) { if (s_once_tid == a.tid) { s_once_tid = 0; } return; }
            if (s_once_tid != a.tid) {
                s_once_tid = a.tid;
                LogLine("   live: %016llx closed itself %llu ms after the stream attached - skipped if its next start ends so too",
                        static_cast<unsigned long long>(a.tid), static_cast<unsigned long long>(ms));
                return;
            }
            SetExcluded(a.tid, true);
            LogLine("   live: %016llx closed itself %llu ms after the stream attached (anti-debug, as TiCo) - skipped from now on; \"Stream this app\" in the overlay brings it back",
                    static_cast<unsigned long long>(a.tid), static_cast<unsigned long long>(ms));
            NotifyShot("This app closed when streamed - it is skipped from now on");
        }

        void RunLive(u32 vfd, u32 nvmap_fd, u32 cmd_handle, u32 syncpt, u32 cfg_addr) {
            LogLine("   ==== LIVE MODE (M86): streaming whenever a viewer is reading and a game is running ====");
            /* M98: a release install captures only on the firmware it was
             * tested on (22.x; v0.7.8: 21.x too, a user's 21.0.1; v0.7.11:
             * 23.x, a user's 23.0.0); the debug reads and engine jobs assume it.
             * v0.7.23: and only on a firmware the Atmosphere it was built with
             * knows (a newer one used to abort it at boot, #83) */
            {
                const u32 v = hosversionGet();
                if (g_release_mode && !g_anyfw_armed && (HOSVER_MAJOR(v) < 21 || HOSVER_MAJOR(v) > 23 || hos::g_sft_firmware_newer_than_build)) {
                    g_live_state.store(LiveState_Unsupported, std::memory_order_relaxed);
                    LogLine("   live: firmware %u.%u.%u is untested (this build: 21.x-23.x) - not streaming. allow_untested_firmware = 1 in config.ini overrides.",
                            HOSVER_MAJOR(v), HOSVER_MINOR(v), HOSVER_MICRO(v));
                    VicStage("live:untested_fw");
                    SetViewerReason(ViewerReason_Unsupported);
                    for (;;) { static_cast<void>(UsbViewerPresent(300)); os::SleepThread(TimeSpan::FromSeconds(2)); }
                }
            }
            u64 skip_pid = 0;          /* a game whose swapchain was not found: wait for another */
            bool skip_big = false;     /* v0.7.19: ...or that draws above 1080p (#48) */
            u32 skip_gen = 0;          /* v0.7.17: ...or for its next buffer set (PokeMMO: a splash first, its game buffers 7 s later) */
            bool said_wait_viewer = false, said_wait_game = false;
            u64 hidden_since_ns = 0;   /* app alive but not presenting - load vs HOME */
            u64 covered_ns = 0;        /* when a game's session ended because the system said something is in front of it */
            u64 covered_pid = 0;       /* ...and that game */
            bool said_hidden_wait = false;
            u32 sessions = 0;
            bool said_off = false;
            /* v0.7.10: with no viewer for this long, close the engines and give
             * the donor's memory back (RunVicBlit tears down and sets up again
             * for the next viewer) - the browser applets need that pool */
            constexpr u64 IdleTeardownNs = 15'000'000'000ull;
            u64 idle_since = 0;
            auto idle_long = [&]() -> bool {
                const u64 now = armTicksToNs(armGetSystemTick());
                if (idle_since == 0) { idle_since = now; }
                return g_donor_mode && now - idle_since >= IdleTeardownNs && g_ind_buf == nullptr && g_capture_handles == 0;
            };
            for (;;) {
                if (g_engine_wedged) {
                    g_live_state.store(LiveState_Wedged, std::memory_order_relaxed);
                    VicStage("live:engine_wedged");
                    LogLine("   live: the engine is wedged - no more streaming this boot");
                    SetViewerReason(ViewerReason_Wedged);
                    for (;;) { static_cast<void>(UsbViewerPresent(300)); os::SleepThread(TimeSpan::FromSeconds(2)); }
                }
                /* v0.7.10: an applet is starting - give the donor's memory back now */
                if (g_applet_needs_memory.load(std::memory_order_relaxed) && g_donor_mode) {
                    CaptureRelease("live");
                    if (g_ind_buf == nullptr && g_capture_handles == 0) { LogLine("   live: an applet needs the memory - closing the engines now"); return; }
                }
                /* v0.7.18: the full donor for a 1080p picture (DonorCanGrow) */
                if (g_donor_regrow.load(std::memory_order_relaxed) && g_donor_mode) {
                    CaptureRelease("live");
                    if (g_ind_buf == nullptr && g_capture_handles == 0) {
                        g_donor_regrow.store(false, std::memory_order_relaxed);
                        LogLine("   live: setting up again on the full memory loan - closing the engines now");
                        return;
                    }
                }
                UsbFollowStreamSwitch();
                /* M99: a screenshot while not streaming: attach just for it */
                if (TakeShotRequest()) { static_cast<void>(ShotStandalone()); }
                /* M97: switched off from the overlay - not even a USB probe */
                if (!g_stream_enabled.load(std::memory_order_relaxed)) {
                    g_live_state.store(LiveState_Off, std::memory_order_relaxed);
                    if (!said_off) { LogLine("   live: turned off (overlay)"); VicStage("live:off"); said_off = true; }
                    SetViewerReason(ViewerReason_Off);
                    CaptureRelease("live");
                    if (idle_long()) { LogLine("   live: off for 15 s - closing the engines, memory back to the system"); return; }
                    os::SleepThread(TimeSpan::FromMilliSeconds(250));
                    continue;
                }
                if (said_off) { LogLine("   live: turned on (overlay)"); said_off = false; said_wait_viewer = said_wait_game = false; }
                if (!UsbViewerPresent(300)) {
                    g_live_state.store(LiveState_WaitViewer, std::memory_order_relaxed);
                    if (!said_wait_viewer) { LogLine("   live: waiting for a viewer (raw-view) to read the stream"); VicStage("live:no_viewer"); said_wait_viewer = true; }
                    CaptureRelease("live");
                    if (idle_long()) { LogLine("   live: no viewer for 15 s - closing the engines, memory back to the system"); return; }
                    os::SleepThread(TimeSpan::FromMilliSeconds(700));
                    continue;
                }
                said_wait_viewer = false;
                idle_since = 0;

                ::ams::os::ProcessId pid{};
                const u32 q_before = g_queue_count.load(std::memory_order_relaxed);
                const bool have_app = g_pmdmnt_rc == 0 && R_SUCCEEDED(::ams::pm::dmnt::GetApplicationProcessId(std::addressof(pid)));
                /* v0.7.27 (#142): the menu the boot seed found has closed (a game
                 * started). The stream kept attaching to its dead pid every 5 s.
                 * The menu that opens next is wrapped from its start: its
                 * presents say its pid, its parcels its buffers. The surface
                 * stays as it is - the binder thread may be filling it now. */
                if (g_album_seed_no_binder.load(std::memory_order_relaxed)) {
                    u64 seeded = g_applet_target_pid.load(std::memory_order_relaxed);
                    ::ams::os::ProcessId menu{};
                    const bool up = R_SUCCEEDED(::ams::pm::dmnt::GetProcessId(std::addressof(menu), ncm::ProgramId{UINT64_C(0x010000000000100D)}));
                    bool was = true;
                    if (seeded != 0 && (!up || menu.value != seeded) && g_album_seed_no_binder.compare_exchange_strong(was, false)) {
                        g_applet_target_pid.compare_exchange_strong(seeded, 0);
                        LogLine("   live-ui: the menu found at boot (pid %llu) has closed - the next one is followed by its presents", static_cast<unsigned long long>(seeded));
                    }
                }
                /* Boot SwitchU: 100D was presenting before vi:m existed - prefer
                 * binder remount over seed content-sync (wait briefly first). */
                if (g_ui_stream_armed && SwitchUOpen() && (g_applet_target_pid.load(std::memory_order_relaxed) == 0 || !g_applet_surface.armed)) {
                    if (!g_applet_surface.armed) {
                        constexpr const char NeedRemount[] = "sdmc:/config/switch-frame-tap/need_capture_remount";
                        static_cast<void>(fs::CreateDirectory("sdmc:/config/switch-frame-tap"));
                        static_cast<void>(fs::DeleteFile(NeedRemount));
                        static_cast<void>(fs::CreateFile(NeedRemount, 0));
                        LogLine("   live: waiting up to 3.5s for 100D binders (SwitchU remount)");
                        for (u32 w = 0; w < 70 && !g_applet_surface.armed; ++w) {
                            os::SleepThread(TimeSpan::FromMilliSeconds(50));
                        }
                        static_cast<void>(fs::DeleteFile(NeedRemount));
                    }
                    if (!g_applet_surface.armed) {
                        static_cast<void>(SeedRunningAlbumSurface());
                    } else if (g_applet_target_pid.load(std::memory_order_relaxed) == 0) {
                        static_cast<void>(SeedRunningAlbumSurface()); /* pid only; surface armed */
                    }
                }
                /* v0.7.14: the Album / hbmenu draws with buffers of its own, like a game */
                const u64 applet_pid = g_ui_stream_armed ? g_applet_target_pid.load(std::memory_order_relaxed) : 0;
                if (skip_pid != 0 && have_app && pid.value == skip_pid && g_game_surface.generation != skip_gen) {
                    LogLine("   live: the game made new frame buffers - looking for its swapchain again");
                    skip_pid = 0;
                    said_wait_game = false;
                }
                if (applet_pid != 0) {
                    os::SleepThread(TimeSpan::FromMilliSeconds(200));
                } else if (have_app && pid.value != skip_pid) {
                    /* presenting? a suspended or loading-from-boot game is not.
                     * Up to 200 ms, but no longer than the answer takes: these
                     * waits were most of the ~0.8 s a window opened over a game
                     * (controller settings) took to show. A game not streamed
                     * yet gets all of them: its buffers may still be coming. */
                    const bool known = pid.value == covered_pid;
                    /* just left with the HOME button (am does not always say so): a short look will do */
                    const bool left = known && HomeButtonRecent(3000) && armTicksToNs(armGetSystemTick()) - covered_ns < UINT64_C(3000000000);
                    for (u32 w = 0; w < (left ? 8u : 40u) && !GameIsBackground(pid.value) && !(known && g_queue_count.load(std::memory_order_relaxed) != q_before); ++w) {
                        os::SleepThread(TimeSpan::FromMilliSeconds(5));
                    }
                }
                bool presenting = g_queue_count.load(std::memory_order_relaxed) != q_before;
                if (have_app && GameIsBackground(pid.value)) { presenting = false; }
                /* v0.7.14: whose frames they were - the Album in front of a
                 * suspended game presents, the game does not */
                bool applet_target = false;
                if (presenting && applet_pid != 0) {
                    const u64 presenter = g_present_pid.load(std::memory_order_relaxed);
                    if (presenter == applet_pid && (!have_app || presenter != pid.value)) {
                        pid.value = applet_pid;
                        applet_target = true;
                    } else if (!have_app || presenter != pid.value) {
                        presenting = false;
                    }
                } else if (!presenting && applet_pid != 0 && g_applet_surface.armed && !have_app && g_album_seed_no_binder.load(std::memory_order_relaxed)) {
                    /* Seeded 100D at boot: no binder queueBuffer through our mitm yet */
                    presenting = true;
                    applet_target = true;
                    pid.value = applet_pid;
                }
                const bool have_target = have_app || applet_target;
                /* v0.1.1b: an app on the never-attach list (anti-debug builds
                 * such as TiCo refuse to run under a debugger) */
                if (have_app && !applet_target && g_app_excluded.load(std::memory_order_relaxed)) {
                    g_live_state.store(LiveState_Excluded, std::memory_order_relaxed);
                    SetViewerReason(ViewerReason_Excluded);
                    if (!said_wait_game) { LogLine("   live: %016llx is excluded - not attaching", static_cast<unsigned long long>(g_app_tid.load())); VicStage("live:excluded"); said_wait_game = true; }
                    CaptureRelease("live");
                    os::SleepThread(TimeSpan::FromMilliSeconds(500));
                    continue;
                }
                if (!have_target || pid.value == skip_pid || !presenting) {
                    /* v0.7.14: the HOME menu or an applet instead (home_menu = 1) */
                    /* v0.7.17: a game that is loading - vi was just looked at and
                     * nothing of the HOME menu drew: not again for a second */
                    static u64 s_ui_look_ns = 0;
                    const u64 look_now = armTicksToNs(armGetSystemTick());
                    /* just after HOME the menu does not draw yet: looked at again
                     * at once, and nothing is given back meanwhile - closing the
                     * engines and setting them up again took 4.5 s */
                    const auto home_soon = [&] {
                        /* the same for a window over the game: it draws a moment after the game is told */
                        const bool covered = covered_ns != 0 && armTicksToNs(armGetSystemTick()) - covered_ns < UINT64_C(3000000000) &&
                                             have_app && GameIsBackground(pid.value) && !WebAppletOpen();
                        return (HomeButtonRecent(3000) || covered) && UiSourceIdle() && !SwitchUOpen() && !AppletHoldActive() &&
                               !g_applet_needs_memory.load(std::memory_order_relaxed) && applet_pid == 0;
                    };
                    const bool look = !have_app || !UiSourceIdle() || look_now - s_ui_look_ns >= UINT64_C(1000000000) || home_soon();
                    if (g_ui_stream_armed && look) {
                        s_ui_look_ns = look_now;
                        if (RunUiSession(vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr, sessions)) {
                            said_wait_game = false;
                            continue;
                        }
                        if (home_soon()) { os::SleepThread(TimeSpan::FromMilliSeconds(10)); continue; }
                        /* home_menu on but UI could not start: free now on confirm
                         * so SwitchU / Album is not racing a mapped donor. */
                        if (g_donor_mode && g_detach_on_home) {
                            const char *ui_why = nullptr;
                            if (HomeDetachShouldFire(50, g_home_detach_ms, g_home_fallback_ms, std::addressof(ui_why))) {
                                PrepareForHomeMenu();
                                CaptureRelease("live");
                                if (g_ind_buf == nullptr && g_capture_handles == 0) {
                                    LogLine("   live: home_menu UI unavailable (%s) - closing the engines, memory back for HOME/Album",
                                            ui_why != nullptr ? ui_why : "?");
                                    return;
                                }
                            }
                        }
                    }
                    g_live_state.store(LiveState_WaitGame, std::memory_order_relaxed);
                    SetViewerReason(!have_app ? ViewerReason_NoGame : (pid.value == skip_pid ? (skip_big ? ViewerReason_TooBig : ViewerReason_NotFound) : ViewerReason_GameHidden));
                    /* App alive but not presenting: often a load screen, not HOME.
                     * Tear the donor down when HomeDetachShouldFire confirms
                     * (HOME button / Album / applet) or the fallback stall elapses.
                     * No game / web menu over the game still frees immediately.
                     * v0.7.17: loading with home_menu idle keeps engines through
                     * title-list handoffs (Duke Nukem, Super Mario 3D All-Stars). */
                    const bool web_menu = have_app && WebMenuUp();
                    /* SwitchU: no vi shared buffer says the HOME menu is idle -
                     * its menu not running says the same, the game is in front
                     * and loading. The 5 s fallback tore the setup down while
                     * Mario Kart loaded, and it streamed 1.5 s after its first
                     * frame (logs/v0721-beta5-test1). HOME brings the menu up,
                     * which ends this; an applet that starts takes the memory
                     * back through the pool watch, as always. */
                    const bool loading = have_app && g_ui_stream_armed && (UiSourceIdle() || SwitchUMenuClosed());
                    const bool app_hidden = have_app && pid.value != skip_pid && !presenting;
                    if (g_donor_mode && g_detach_on_home && app_hidden && !loading) {
                        const u64 now_ns = armTicksToNs(armGetSystemTick());
                        if (hidden_since_ns == 0) { hidden_since_ns = now_ns; said_hidden_wait = false; }
                        const u64 age_ms = (now_ns - hidden_since_ns) / UINT64_C(1000000);
                        const char *home_why = nullptr;
                        if (HomeDetachShouldFire(age_ms, g_home_detach_ms, g_home_fallback_ms, std::addressof(home_why))) {
                            PrepareForHomeMenu();
                            CaptureRelease("live");
                            if (g_ind_buf == nullptr && g_capture_handles == 0) {
                                LogLine("   live: home confirmed (%s) after %llu ms not presenting - closing the engines, memory back to the system",
                                        home_why != nullptr ? home_why : "?", static_cast<unsigned long long>(age_ms));
                                return;
                            }
                        } else {
                            if (!said_hidden_wait) {
                                LogLine("   live: game not presenting (%llu ms) - holding capture through load gaps (detach needs HOME button / Album / applet or %u ms fallback)",
                                        static_cast<unsigned long long>(age_ms), g_home_fallback_ms);
                                VicStage("live:no_game");
                                said_hidden_wait = true;
                                said_wait_game = true;
                            }
                            os::SleepThread(TimeSpan::FromMilliSeconds(200));
                            continue;
                        }
                    }
                    if (g_donor_mode && g_detach_on_home && pid.value != skip_pid && (!have_app || web_menu)) {
                        CaptureRelease("live");
                        if (g_ind_buf == nullptr && g_capture_handles == 0) {
                            LogLine("   live: %s - closing the engines, memory back to the system",
                                    !have_app ? "no game" : "a web applet's menu is over the game");
                            return;
                        }
                    }
                    hidden_since_ns = 0;
                    said_hidden_wait = false;
                    if (!said_wait_game) {
                        LogLine("   live: viewer present; waiting for a game (%s)",
                                !have_app ? "no application" : (pid.value == skip_pid ? (skip_big ? "this game draws above 1080p" : "this game's swapchain was not found") : "not presenting"));
                        VicStage("live:no_game");
                        said_wait_game = true;
                    }
                    CaptureRelease("live");
                    /* v0.7.17: a game that will draw again is looked for sooner
                     * (plus the 200 ms present check above) */
                    os::SleepThread(TimeSpan::FromMilliSeconds(have_app ? 100 : 800));
                    continue;
                }
                said_wait_game = false;
                hidden_since_ns = 0;
                said_hidden_wait = false;

                /* v0.7.10: the capture region only now - a viewer reads and a
                 * game presents. Short of memory (an applet such as the web
                 * browser holds the Applet pool): wait and try again rather
                 * than take what the applet needs. */
                if (!CaptureAcquire("live")) {
                    static u32 short_n = 0;
                    if ((short_n++ % 15) == 0) { LogLine("   live: not enough memory free to stream right now - trying again"); }
                    VicStage("live:no_memory");
                    SetViewerReason(ViewerReason_NoMemory);
                    os::SleepThread(TimeSpan::FromSeconds(2));
                    continue;
                }

                SetViewerReason(ViewerReason_Starting);
                ++sessions;
                g_live_sessions.store(sessions, std::memory_order_relaxed);
                ::ams::svc::Handle dbg = ::ams::svc::InvalidHandle;
                if (!DmAttach(pid.value, std::addressof(dbg))) {
                    LogLine("   live[%u]: no attach to pid %llu (direct failed, dmnt not holding it) - retrying in 5 s", sessions,
                            static_cast<unsigned long long>(pid.value));
                    os::SleepThread(TimeSpan::FromSeconds(5));
                    continue;
                }
                /* M87: this game's geometry, as its setPreallocatedBuffer
                 * parcels described it; a consistent copy (the binder thread
                 * writes it) */
                GameSurface geo;
                const GameSurface &src_surface = applet_target ? g_applet_surface : g_game_surface;
                g_session_surface = std::addressof(src_surface);
                for (u32 tries = 0; tries < 10; ++tries) {
                    const u32 gen = src_surface.generation;
                    geo = src_surface;
                    if (gen == src_surface.generation) { break; }
                }
                if (applet_target) { LogLine("   live[%u]: the Album / hbmenu is in front (pid %llu)", sessions, static_cast<unsigned long long>(pid.value)); }
                u64 slot_base = 0;
                const u64 f0 = armTicksToNs(armGetSystemTick());
                const bool found = LocateSwapchain(dbg, geo, std::addressof(slot_base), "live");
                u64 want = FbSwapSize;
                if (geo.num_slots != 0 && geo.buf_size != 0) {
                    u32 top = 0;
                    for (u32 k = 0; k < geo.num_slots && k < 8; ++k) { if (geo.slot_offset[k] > top) { top = geo.slot_offset[k]; } }
                    want = static_cast<u64>(top) + geo.buf_size;
                }
                /* A direct attach stopped the game: drain the attach burst and
                 * continue. Through dmnt:cht the game never stopped (dmnt pumps
                 * its own handle), so DbgResume is a no-op there. */
                u32 nev = 0;
                const Result rc = DbgResume(dbg, std::addressof(nev));
                const u64 frozen_us = (armTicksToNs(armGetSystemTick()) - f0) / 1000;
                LogLine("   live[%u]: attached to pid %llu; %ux%u, %u slot(s); swapchain (%llu B) %s%010llx; game held %llu us; %u attach events, continue rc=0x%x",
                        sessions, static_cast<unsigned long long>(pid.value), geo.width, geo.height, geo.num_slots,
                        static_cast<unsigned long long>(want), found ? "at 0x" : "NOT FOUND ",
                        static_cast<unsigned long long>(slot_base), static_cast<unsigned long long>(frozen_us), nev, rc.GetValue());
                if (R_FAILED(rc)) {
                    DbgDetach(dbg);
                    os::SleepThread(TimeSpan::FromSeconds(2));
                    continue;
                }
                if (!found) {
                    DbgDetach(dbg);
                    skip_pid = pid.value;
                    skip_gen = geo.generation;
                    skip_big = false;
                    continue;
                }
                /* v0.7.19: above 1080p (a 2560x1440 mod, #48) the frame does not fit
                 * the capture region: say so once and wait for new buffers, instead
                 * of attaching and failing every 5 s */
                if (geo.width > 1920 || geo.height > 1088) {
                    DbgDetach(dbg);
                    LogLine("   live: this game draws at %ux%u - above 1080p, not streamed (until it makes new frame buffers)", geo.width, geo.height);
                    skip_pid = pid.value;
                    skip_gen = geo.generation;
                    skip_big = true;
                    SetViewerReason(ViewerReason_TooBig);
                    continue;
                }
                if (!DbgIsDmnt(dbg)) { DebugPumpStart(dbg); }
                g_reconfig_request.store(false, std::memory_order_relaxed);   /* this session starts with the current settings */
                const GameSurface *gp = (geo.num_slots != 0 && geo.buf_size != 0) ? std::addressof(geo) : nullptr;
                const AttachRecord attached = NoteAttach(pid.value, applet_target);   /* v0.7.19: auto-skip */
                g_live_pid.store(pid.value, std::memory_order_relaxed);
                const StreamEnd end = g_uvc_raw ? TryUvcRawStream(dbg, slot_base, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr, gp)
                                                : TryNvencStream(dbg, slot_base, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr, true, gp);
                g_live_pid.store(0, std::memory_order_relaxed);
                const bool target_exited = !DbgIsDmnt(dbg) && DebugPumpTargetGone();
                if (!DbgIsDmnt(dbg)) { DebugPumpStop(); }
                DbgDetach(dbg);
                g_live_fps_x10.store(0, std::memory_order_relaxed);
                g_live_game_fps_x10.store(0, std::memory_order_relaxed);
                static const char *const names[] = { "done", "the game went away", "the viewer went away", "NVENC stalled", "failed",
                                                     "the picture size changed - restarting at the new size", "turned off from the overlay",
                                                     "a 1080p picture - setting up again on the full memory loan" };
                LogLine("   live[%u]: session ended - %s; detached", sessions, names[static_cast<int>(end)]);
                if (end == StreamEnd::ViewerGone) { g_viewer_left.fetch_add(1, std::memory_order_relaxed); }
                if (end == StreamEnd::GameGone && target_exited) { AutoSkipIfClosedAtOnce(attached); }
                /* Viewer closed while capturing: CaptureRelease alone leaves the
                 * donor mapped. A later HOME into SwitchU Album then races that
                 * ~42 MB. Free it now when home_menu is not about to reuse it. */
                if (end == StreamEnd::ViewerGone && g_donor_mode && !g_ui_stream_armed) {
                    PrepareForHomeMenu();
                    CaptureRelease("live");
                    if (g_ind_buf == nullptr && g_capture_handles == 0) {
                        LogLine("   live: viewer closed - closing the engines, memory back for HOME/Album");
                        return;
                    }
                }
                if (end == StreamEnd::Failed) { os::SleepThread(TimeSpan::FromSeconds(5)); }
                /* v0.7.14: with the HOME menu streaming, its session follows a
                 * game's at once - the 1 s pause was most of the 1.35 s the
                 * viewer stood still when a game was quit (ovl3d) */
                else if (end == StreamEnd::GameGone && g_ui_stream_armed) {
                    /* the system says what is in front, or HOME was pressed and the
                     * game stopped drawing: nothing to wait for (these waits were
                     * ~0.7 s of the 1.5 s HOME took to show) */
                    if (!target_exited && !applet_target && (GameIsBackground(pid.value) || HomeButtonRecent(1500))) { covered_ns = armTicksToNs(armGetSystemTick()); covered_pid = pid.value; }
                    else { covered_ns = 0; os::SleepThread(TimeSpan::FromMilliSeconds(300)); }
                }
                else if (end != StreamEnd::Reconfigure && end != StreamEnd::Disabled && end != StreamEnd::Regrow) { os::SleepThread(TimeSpan::FromSeconds(1)); }
                else if (end == StreamEnd::Reconfigure && g_size_restart_gen != ~0u && g_size_restart_gen == g_game_surface.generation) {
                    /* v0.7.24 (#114, #98): only the picture size changed, in the
                     * same buffers - nothing to settle; the 1.3 s wait below was
                     * most of the frozen picture at each switch */
                    g_size_restart_gen = ~0u;
                }
                else if (end == StreamEnd::Reconfigure) {
                    g_size_restart_gen = ~0u;
                    os::SleepThread(TimeSpan::FromMilliSeconds(300));   /* a new buffer set registers slot by slot */
                    /* not for the Album / SwitchU's menu: it waits on the game's
                     * presents - with no game drawing, the full 8 s every time the
                     * Album made new buffers (logs/v0721-beta3-test2) - and
                     * attaching to an applet does not stop a game */
                    if (!applet_target) { SettleAfterRebuild(); }
                }
            }
        }

        void TryDebugCapture(u32 vfd, u32 nvmap_fd, u32 cmd_handle, u32 syncpt, u32 cfg_addr, u32 dst_addr) {
            if (!g_dbg_armed) { return; }
            if (g_live_armed) { RunLive(vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr); return; }

            VicStage("dbg:1_find_pid");
            if (g_pmdmnt_rc != 0) {
                LogLine("   pmdmntInitialize() failed at boot (rc=0x%x) - skipping", g_pmdmnt_rc);
                VicStage("dbg:1_no_pmdmnt");
                return;
            }
            ::ams::os::ProcessId pid{};
            {
                const Result r = ::ams::pm::dmnt::GetApplicationProcessId(std::addressof(pid));
                LogLine("   pm:dmnt GetApplicationProcessId rc=0x%x -> pid=%llu",
                        r.GetValue(), static_cast<unsigned long long>(pid.value));
                if (R_FAILED(r)) { VicStage("dbg:1_FAILED"); return; }
            }

            /* ---- attached from here. The game is STOPPED until we Continue. -- */
            RegionHit   big[8]  = {};   u32 nbig  = 0;
            FbCandidate cand    = {};   bool found = false, by_size = false;
            u32  steps = 0, reads = 0, budget = 24000, nexact = 0;
            bool walk_complete = false;

            u32  nev = 0;
            ::ams::Result r_attach{}, r_cont = ::ams::svc::ResultInvalidHandle();
            bool attached = false, resumed = false;

            u64  strip_ns = 0, dump_ns = 0, full_ns = 0;
            u32  strip_chunks_ok = 0, dump_chunks = 0, full_strips = 0;
            u32  cap_done = 0, cap_missed = 0, cap_distinct = 0;
            u64  cap_min = ~UINT64_C(0), cap_max = 0, cap_sum = 0, cap_ns = 0;
            u32  fps_before = 0, fps_during = 0, fps_after = 0;
            u32  cap_over = 0, slot_hits[4] = {};
            u32  strip_own_rc = 0, strip_pin = 0;
            u64  frozen_ns = 0;
            bool strip_read_ok = false, strip_blit_ok = false, strip_dumped = false, vic_dumped = false;
            u32  strip_ok_count = 0, strip_dump_count = 0, variant_sum[8] = {};
            bool dumped = false;
            u32  nonzero = 0, distinct = 0, lane_ff[4] = {}, total_px = 0;
            u8   live_a[16] = {}, live_b[16] = {};
            bool live_ok = false, live_changed = false;

            ::ams::svc::Handle dbg = ::ams::svc::InvalidHandle;
            attached = DmAttach(pid.value, std::addressof(dbg));
            if (attached) { r_attach = ResultSuccess(); } else { r_attach = ::ams::svc::ResultInvalidHandle(); }
            if (attached) {

                u64 addr = 0;
                for (; steps < 4000; ++steps) {
                    ::ams::svc::MemoryInfo mi = {};
                    ::ams::svc::PageInfo   pi = {};
                    if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr)) { walk_complete = true; break; }
                    if (mi.size == 0) { walk_complete = true; break; }

                    const u32  attr = static_cast<u32>(mi.attribute);
                    const bool dev  = (attr & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count > 0;

                    if (dev && mi.size >= FbSwapSize && nbig < 8) {
                        const RegionHit r = { mi.base_address, mi.size, static_cast<u32>(mi.state),
                                              static_cast<u32>(mi.permission), attr, mi.device_count };
                        if (mi.size == FbSwapSize) {
                            for (u32 k = nbig; k > nexact; --k) { big[k] = big[k - 1]; }
                            big[nexact++] = r;
                        } else {
                            big[nbig] = r;
                        }
                        ++nbig;
                    }
                    const u64 next = mi.base_address + mi.size;
                    if (next <= addr) { walk_complete = true; break; }
                    addr = next;
                }

                /* A device-shared region of EXACTLY three slots is the swapchain:
                 * that is nvmap 1268's size, and it held at offset 0 on both runs
                 * that found it. Take it without demanding a pixel pattern - the
                 * corner can legitimately be flat white, which is what confused
                 * M36's lane detection. The signature scan stays as the fallback
                 * for a console whose layout does not produce an exact region. */
                u8 s[3][64];
                if (nexact > 0) {
                    cand.addr        = big[0].base;
                    cand.region_base = big[0].base;
                    cand.lane        = 3;                  /* A8B8G8R8 -> R,G,B,A */
                    found            = true;
                    by_size          = true;
                    for (u32 k = 0; k < 3; ++k) {
                        ++reads;
                        if (DbgRead(dbg, s[k], cand.addr + FbSlotOff[k], 64)) {
                            std::memcpy(cand.head[k], s[k], 16);
                        }
                    }
                }
                for (u32 r = 0; r < nbig && !found && budget > 0; ++r) {
                    const u64 last = big[r].size - FbSwapSize;
                    for (u64 off = 0; off <= last && !found && budget > 0; off += 0x1000) {
                        --budget; ++reads;
                        if (!DbgRead(dbg, s[0], big[r].base + off, 64)) { continue; }
                        u32 varied = 0;
                        const s32 lane = FbPixelLane(s[0], std::addressof(varied));
                        if (lane < 0) { continue; }

                        bool all_slots = true;
                        for (u32 k = 1; k < 3; ++k) {
                            --budget; ++reads;
                            if (!DbgRead(dbg, s[k], big[r].base + off + FbSlotOff[k], 64)
                                || FbPixelLane(s[k], nullptr) != lane) { all_slots = false; break; }
                        }
                        if (!all_slots) { continue; }

                        cand.addr        = big[r].base + off;
                        cand.region_base = big[r].base;
                        cand.lane        = static_cast<u32>(lane);
                        cand.varied      = varied;
                        for (u32 k = 0; k < 3; ++k) { std::memcpy(cand.head[k], s[k], 16); }
                        found = true;
                    }
                }

                /* Resuming is now done as early as possible, so it is a guarded
                 * lambda rather than a fixed point in the sequence. */
                const u64 t_frozen0 = armTicksToNs(armGetSystemTick());
                auto resume_game = [&]() {
                    if (resumed) { return; }
                    r_cont = DbgResume(dbg, std::addressof(nev));
                    resumed = R_SUCCEEDED(r_cont);
                    frozen_ns = armTicksToNs(armGetSystemTick()) - t_frozen0;
                    /* M84: from here on, every later thread start/exit in the
                     * game raises an event that stops it until continued. Run I
                     * froze at a loading screen for want of this. No pump on a
                     * dmnt session: dmnt already pumps its own handle. */
                    if (resumed && !DbgIsDmnt(dbg)) { DebugPumpStart(dbg); }
                };

                /* ---- THE VIC, ON REAL GAME PIXELS -------------------------
                 * Everything here happens while the game is stopped, so the raw
                 * strip and the VIC's output are the SAME pixels and can be
                 * compared byte-for-byte on the PC. If they came from different
                 * moments, any mismatch would be ambiguous between "wrong VIC
                 * config" and "the frame moved", which is untestable.
                 *
                 * The capture buffer is nvmap'd CACHEABLE: ReadDebugProcessMemory
                 * writes 983,040 B into it and an uncached destination would cost
                 * far more than the explicit flush below. */
                /* M82: an nvframe run skips the older one-shot steps (strip dump,
                 * 120-frame read loop); its own loop measures what they did */
                if (found && !g_stream_armed && !g_nvframe_armed && !g_nvstream_armed && !g_nvp_armed && !g_nv1080_armed && g_ind_buf != nullptr && g_ind_size >= FbBlockRow && cfg_addr != 0 && dst_addr != 0) {
                    VicStage("vs:1_own_capture_buf");
                    u32 cap_handle = 0, cap_id = 0, cap_addr = 0;
                    const auto orc = NvmapOwn(nvmap_fd, g_ind_buf, static_cast<u32>(FbBlockRow), 0,
                                              std::addressof(cap_handle), std::addressof(cap_id), true);
                    if (R_SUCCEEDED(orc)) {
                        VicStage("vs:2_pin");
                        MapCmdBuffer(vfd, cap_handle, std::addressof(cap_addr), "capture", 0);
                        if (cap_addr != 0) {
                            VicStage("vs:3_read_block_row");
                            strip_read_ok = DbgRead(dbg, g_ind_buf, cand.addr, FbBlockRow);
                            if (strip_read_ok) {
                                /* the engine reads this through the SMMU; our
                                 * cached writes must reach memory first */
                                armDCacheFlush(g_ind_buf, FbBlockRow);

                                /* THE STUTTER FIX. Only the 983 KB read above needs
                                 * the game stopped - everything below works on our
                                 * own buffer. M45 kept the game frozen for 4.78 s
                                 * (181.195 -> 185.971) doing blits and 1.3 MB of SD
                                 * writes with the target halted, which is the
                                 * stutter felt on the console. Resume here. */
                                resume_game();

                                VicStage("vs:4_dump_strip");
                                strip_dumped = WriteBufToSd(StripBinPath, g_ind_buf, FbBlockRow);

                                const JobCtx sctx{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr,
                                                   cap_addr, 0, 0, 0, 0, SelfSrc };
                                for (u32 v = 0; v < StripVariantCount; ++v) {
                                    const StripVariant &sv = StripVariants[v];
                                    /* layout fixed at what M43 proved correct;
                                     * only the source pixel format varies */
                                    g_strip_src = SrcDesc{ StripW, StripH, StripW,
                                                           vic::BLK_KIND_GENERIC_16Bx2, 4,
                                                           sv.src_fmt, vic::CACHE_WIDTH_64Bx4,
                                                           sv.rect_w, sv.rect_h };
                                    g_strip_out = OutDesc{ StripOut.w, StripOut.h,
                                                           StripOut.stride_px, sv.out_fmt };
                                    char stage[48];
                                    std::snprintf(stage, sizeof(stage), "vb:strip_%s", sv.name);
                                    VicStage("vs:5_sweep");
                                    if (RunOneJob(stage, VicJob::BlitStrip, true, sctx)) { ++strip_ok_count; }

                                    /* g_vic_dst_buf is UNCACHED nvmap memory, and handing that
                                     * straight to fs::WriteFile is what made every vic dump report
                                     * failure in M41 and M42 while strip.bin - which comes from the
                                     * CACHEABLE capture buffer - succeeded every time. The files it
                                     * left behind did not even match the engine's own checksum, so
                                     * they were never the VIC's output. Stage through normal cached
                                     * heap past the nvmap'd region first. */
                                    std::memcpy(g_stage_buf, g_vic_dst_buf, StripOutSize);
                                    variant_sum[v] = 0;
                                    for (u32 k = 0; k < StripOutSize; ++k) { variant_sum[v] += g_stage_buf[k]; }
                                    char path[64];
                                    std::snprintf(path, sizeof(path), "sdmc:/applet-mitm-vic-%s.bin", sv.name);
                                    if (WriteBufToSd(path, g_stage_buf, StripOutSize)) { ++strip_dump_count; }
                                }
                                strip_blit_ok = strip_ok_count > 0;
                                vic_dumped    = strip_dump_count > 0;
                            }
                            UnmapCmdBuffer(vfd, cap_handle);
                        }
                    }
                    strip_own_rc = orc;   /* ::Result is libnx's u32, not ams::Result */
                    strip_pin    = cap_addr;
                }

                /* Dump the frame BEFORE resuming. M37 continued the game first
                 * and then streamed 8.8 MB to the SD at 24 MB/s, so the game
                 * redrew that slot ~21 times across the 358 ms write. The decoded
                 * PNG showed it exactly: a monotonic brightness ramp, one step per
                 * 128-row block-row - mean luma 191, 223, 237, 249, 254, 251 - as
                 * MK8's fade-to-white advanced down the image in the same order we
                 * read it. Tearing, not a decode fault.
                 *
                 * With the game still stopped nothing can write to the slot, so the
                 * frame comes out coherent. It costs ~400 ms frozen, once, which is
                 * a fine trade for a screenshot. A streaming capture would instead
                 * read into RAM at 1129 MB/s and never go near the SD card. */
                if (found && g_dump_armed && g_ind_buf != nullptr && g_ind_size >= 0x10000) {
                    dumped = DumpSlotToSd(dbg, cand.addr, std::addressof(dump_ns), std::addressof(dump_chunks));
                }

                /* fallback: if the strip section was skipped, resume here */
                resume_game();

                /* ---- M63: VIC benchmark, instrumentation OFF ---------------
                 * The number M59 reported (119,023 us/blit) was dominated by
                 * its own diagnostics. This times the same engine with
                 * g_vic_quiet set, and then does it again with an NV12 output
                 * surface so we learn the cost of the format conversion that
                 * NVENC will need. Runs after resume_game(), so the game is
                 * live throughout and any starvation would be visible. */
                if (found && g_bench_armed && g_ind_buf != nullptr
                    && g_ind_size >= FbSlotSize && cfg_addr != 0 && dst_addr != 0) {
                    VicStage("bn:1_pin");
                    u32 bh = 0, bi = 0, ba = 0;
                    const auto brc = NvmapOwn(nvmap_fd, g_ind_buf, static_cast<u32>(FbSlotSize), 0,
                                              std::addressof(bh), std::addressof(bi), true);
                    if (R_FAILED(brc)) {
                        LogLine("   bench: NvmapOwn rc=0x%x", brc);
                    } else {
                        MapCmdBuffer(vfd, bh, std::addressof(ba), "bench-src", 0);
                        if (ba == 0) {
                            LogLine("   bench: pin returned 0 - refusing to submit");
                        } else {
                            VicStage("bn:2_read");
                            if (!DbgRead(dbg, g_ind_buf, cand.addr, FbSlotSize)) {
                                LogLine("   bench: slot read failed");
                            } else {
                                armDCacheFlush(g_ind_buf, FbSlotSize);

                                const SrcDesc full_src{ 1920, 1080, 1920,
                                                        vic::BLK_KIND_GENERIC_16Bx2, 4,
                                                        vic::PIXFMT_A8R8G8B8, vic::CACHE_WIDTH_64Bx4,
                                                        1920, 1080 };
                                const JobCtx bc{ vfd, cmd_handle, syncpt, cfg_addr, dst_addr, ba, 0, 0, 0, 0, SelfSrc };
                                constexpr u32 BenchW = 640, BenchH = 360, BenchN = 60;

                                struct BenchCase { const char *name; u32 fmt; };
                                const BenchCase cases[2] = {
                                    { "RGBA", vic::PIXFMT_A8B8G8R8 },
                                    { "NV12", vic::PIXFMT_Y8_U8V8_N420 },
                                };

                                for (u32 ci = 0; ci < 2; ++ci) {
                                    g_strip_src = full_src;
                                    g_strip_out = OutDesc{ BenchW, BenchH, BenchW, cases[ci].fmt };

                                    /* one warm-up outside the timed region, loud,
                                     * so a failure is diagnosable */
                                    g_vic_quiet = false;
                                    const bool warm = RunOneJob("bn:warmup", VicJob::BlitStrip, true, bc);
                                    LogLine("   bench %s: warm-up %s", cases[ci].name, warm ? "OK" : "FAILED");
                                    if (!warm) { continue; }

                                    g_vic_quiet    = true;
                                    g_vic_ns_total = 0; g_vic_ns_worst = 0; g_vic_jobs = 0; g_vic_timeouts = 0;
                                    u32 ok = 0;
                                    const u64 t0 = armTicksToNs(armGetSystemTick());
                                    for (u32 i = 0; i < BenchN; ++i) {
                                        if (RunOneJob("bn:job", VicJob::BlitStrip, true, bc)) { ++ok; }
                                    }
                                    const u64 wall = armTicksToNs(armGetSystemTick()) - t0;
                                    g_vic_quiet = false;

                                    const u32 n = (g_vic_jobs > 0) ? g_vic_jobs : 1;
                                    LogLine("   bench %s: %u timeouts (syncpt never reached the fence)",
                                            cases[ci].name, g_vic_timeouts);
                                    LogLine("   bench %s %ux%u: %u/%u jobs, submit+wait avg %llu us, worst %llu us",
                                            cases[ci].name, BenchW, BenchH, ok, BenchN,
                                            static_cast<unsigned long long>(g_vic_ns_total / 1000 / n),
                                            static_cast<unsigned long long>(g_vic_ns_worst / 1000));
                                    LogLine("   bench %s: wall %llu us for %u jobs = %llu us/frame  (60 fps budget 16667)",
                                            cases[ci].name,
                                            static_cast<unsigned long long>(wall / 1000), BenchN,
                                            static_cast<unsigned long long>(wall / 1000 / BenchN));
                                }

                                /* dump the NV12 result so correctness is checked
                                 * on the PC, not asserted here. g_vic_dst_buf is
                                 * UNCACHED nvmap - stage through cached memory
                                 * first, the M41/M42 lesson. */
                                {
                                    const size_t nv12_sz = static_cast<size_t>(BenchW) * BenchH * 3 / 2;
                                    if (g_stage_buf != nullptr && nv12_sz <= StreamStageSize) {
                                        std::memcpy(g_stage_buf, g_vic_dst_buf, nv12_sz);
                                        /* Does the engine write the UV plane at
                                         * all? Luma and chroma reported apart,
                                         * so "green image" stops being ambiguous
                                         * between a bad matrix and an unwritten
                                         * second plane. */
                                        const size_t ysz = static_cast<size_t>(BenchW) * BenchH;
                                        u8 ymin = 255, ymax = 0, cmin = 255, cmax = 0;
                                        for (size_t i = 0; i < ysz; ++i) {
                                            const u8 v = g_stage_buf[i];
                                            if (v < ymin) { ymin = v; }
                                            if (v > ymax) { ymax = v; }
                                        }
                                        for (size_t i = ysz; i < nv12_sz; ++i) {
                                            const u8 v = g_stage_buf[i];
                                            if (v < cmin) { cmin = v; }
                                            if (v > cmax) { cmax = v; }
                                        }
                                        LogLine("   bench: luma %u..%u   chroma %u..%u   %s",
                                                ymin, ymax, cmin, cmax,
                                                (cmin == cmax) ? "*** CHROMA PLANE NOT WRITTEN ***" : "chroma varies");
                                        const bool w = WriteBufToSd("sdmc:/applet-mitm-nv12.bin", g_stage_buf, nv12_sz);
                                        LogLine("   bench: nv12 dump %s (%zu B, %ux%u)",
                                                w ? "OK -> sdmc:/applet-mitm-nv12.bin" : "FAILED", nv12_sz, BenchW, BenchH);
                                    }
                                }
                            }
                            UnmapCmdBuffer(vfd, bh);
                        }
                    }
                    VicStage("bn:done");
                }

                /* ---- M82: NVENC on real game frames. Below resume_game(): the
                 * game runs throughout, and only the reads touch it. */
                if (found && g_nvframe_armed && !g_stream_armed && cfg_addr != 0) {
                    TryNvencRealFrames(dbg, cand.addr, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr);
                }
                /* M83: the H.264 stream, after nvframe's checks, on a fresh channel */
                if (found && g_nvstream_armed && !g_stream_armed && cfg_addr != 0) {
                    TryNvencStream(dbg, cand.addr, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr);
                }
                /* M83: P frames, opt-in, LAST - the riskiest job this build has */
                if (found && g_nvp_armed && !g_stream_armed && cfg_addr != 0) {
                    TryNvencPFrames(dbg, cand.addr, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr);
                }
                /* M90: 1080p on the encoder - after everything 720p */
                if (found && g_nv1080_armed && !g_stream_armed && cfg_addr != 0) {
                    TryNvenc1080(dbg, cand.addr, vfd, nvmap_fd, cmd_handle, syncpt, cfg_addr);
                }

                /* ---- M67: stream, through the VIC -------------------------
                 * MUST STAY BELOW resume_game(): M59's first run put this above
                 * it, where DebugActiveProcess still has the game halted, and
                 * the loop waited for a frame that could not arrive.
                 *
                 * The engine is back. M60 used a CPU point-sampler because M59
                 * measured the VIC at 119 ms/blit; M63-M65 showed that figure
                 * was ~7 SD-flushing log calls plus a 65,536-iteration checksum
                 * inside the timed region. Measured quiet, it is 0.8 ms - and
                 * it emits 1.5 bytes/pixel instead of 4. */
                if (found && g_stream_armed && g_ind_buf != nullptr
                    && g_ind_size >= FbSlotSize && cfg_addr != 0 && dst_addr != 0) {
                    VicStage("st:1_pin");
                    u32 sh = 0, si = 0, sa = 0;
                    const auto srrc = NvmapOwn(nvmap_fd, g_ind_buf, static_cast<u32>(FbSlotSize), 0,
                                               std::addressof(sh), std::addressof(si), true);
                    if (R_FAILED(srrc)) {
                        LogLine("   stream: NvmapOwn(slot) rc=0x%x", srrc);
                    } else {
                        MapCmdBuffer(vfd, sh, std::addressof(sa), "stream-src", 0);
                        if (sa == 0) {
                            LogLine("   stream: pin returned 0 - refusing to submit");
                        } else {
                            VicStage("st:2_loop");
                            if (g_sweep_armed) {
                                /* M70: the whole resolution/fps curve in one
                                 * hardware cycle. M67 showed usb wait averaging
                                 * 120 us, i.e. each 497,664 B frame had already
                                 * landed during the preceding ~11.5 ms of CPU
                                 * work - so the link does >= 43 MB/s and the
                                 * 29.9 MB/s we were sending was our own ceiling,
                                 * not its. Measure where it actually runs out
                                 * instead of guessing one size per run. */
                                struct Step { u32 w, h; };
                                const Step steps[] = {
                                    {  768, 432 }, {  896, 504 }, {  960, 540 },
                                    { 1152, 648 }, { 1280, 720 },
                                };
                                for (u32 si = 0; si < sizeof(steps)/sizeof(steps[0]); ++si) {
                                    StreamFrames(dbg, cand.addr, vfd, cmd_handle, syncpt,
                                                 cfg_addr, dst_addr, sa,
                                                 steps[si].w, steps[si].h, 300);
                                }
                            } else {
                                /* M71: let the negotiated link choose the size.
                                 *
                                 * M70 measured the High-Speed wall at ~37 MB/s,
                                 * which puts 60 fps at ~800x450 and nothing
                                 * larger. If the BOS descriptor added this
                                 * build actually gets us SuperSpeed, that wall
                                 * moves by roughly an order of magnitude and
                                 * the right answer is completely different -
                                 * so ask, do not assume.
                                 *
                                 * 1600x900 rather than 1920x1080 on purpose:
                                 * StreamStageSize is 0x220000, which holds
                                 * 1,485,482 packed-420 pixels. 1600x900 is
                                 * 1,440,000 and fits; 1080p is 2,073,600 and
                                 * does not. Going native needs the staging
                                 * re-layout, and that is a change worth making
                                 * only once SuperSpeed is confirmed. */
                                const bool ss = UsbIsSuperSpeed();
                                u32 sW = g_stream_w, sH = g_stream_h;
                                if (g_stream_auto) {
                                    if (ss) { sW = 1600; sH = 900; }
                                    else    { sW =  800; sH = 450; }
                                }
                                LogLine("   stream: link=%s -> %ux%u (%u B/frame, %u MB/s at 60 fps)",
                                        ss ? "SUPERSPEED" : "high-speed", sW, sH,
                                        sW * sH * 3 / 2, (sW * sH * 3 / 2) * 60 / 1000000);
                                StreamFrames(dbg, cand.addr, vfd, cmd_handle, syncpt,
                                             cfg_addr, dst_addr, sa, sW, sH);
                            }
                            VicStage("st:3_done");
                        }
                        UnmapCmdBuffer(vfd, sh);
                    }
                }


                if (found) {
                    if (DbgRead(dbg, live_a, cand.addr, 16)) {
                        os::SleepThread(TimeSpan::FromMilliSeconds(120));
                        if (DbgRead(dbg, live_b, cand.addr, 16)) {
                            live_ok = true;
                            live_changed = std::memcmp(live_a, live_b, 16) != 0;
                        }
                    }

                    if (g_ind_buf != nullptr && g_ind_size >= FbBlockRow) {
                        const u64 t0 = armTicksToNs(armGetSystemTick());
                        for (u64 done = 0; done < FbBlockRow; done += 0x10000) {
                            const u64 n = (FbBlockRow - done < 0x10000) ? (FbBlockRow - done) : 0x10000;
                            if (!DbgRead(dbg, g_ind_buf + done, cand.addr + done, n)) { break; }
                            ++strip_chunks_ok;
                        }
                        strip_ns = armTicksToNs(armGetSystemTick()) - t0;

                        u32 hist[256] = {};
                        const u64 got = static_cast<u64>(strip_chunks_ok) * 0x10000;
                        const u64 lim = (got > FbBlockRow) ? FbBlockRow : got;
                        for (u64 i = 0; i < lim; ++i) {
                            const u8 v = g_ind_buf[i];
                            if (v != 0) { ++nonzero; }
                            ++hist[v];
                        }
                        for (u32 i = 0; i < 256; ++i) { if (hist[i] != 0) { ++distinct; } }
                        for (u64 i = 0; i + 3 < lim; i += 4) {
                            ++total_px;
                            for (u32 l = 0; l < 4; ++l) { if (g_ind_buf[i + l] == 0xFF) { ++lane_ff[l]; } }
                        }

                        /* The real per-frame cost: read a whole slot into RAM in
                         * block-row strips with no SD in the loop. This is what a
                         * streaming capture actually does every frame, so it is the
                         * number that decides whether 60 fps holds up. */
                        {
                            const u64 t1 = armTicksToNs(armGetSystemTick());
                            for (u64 done = 0; done < FbSlotSize; done += FbBlockRow) {
                                const u64 n = (FbSlotSize - done < FbBlockRow) ? (FbSlotSize - done) : FbBlockRow;
                                if (!DbgRead(dbg, g_ind_buf, cand.addr + done, n)) { break; }
                                ++full_strips;
                            }
                            full_ns = armTicksToNs(armGetSystemTick()) - t1;
                        }

                        /* ---- M57: THE TRANSPORT ---------------------------
                         * Every piece below is already proven separately; this
                         * is the first time they are joined end to end.
                         *
                         * The loop above reuses g_ind_buf at offset 0 and keeps
                         * nothing - it only times the read. This one reads into
                         * SUCCESSIVE offsets so the whole slot stays resident,
                         * which only became possible once M56 demonstrated a
                         * 16 MB heap (g_ind_size 16,580,608 vs FbSlotSize
                         * 8,847,360).
                         *
                         * resume_game() ran at the top of this block, so the
                         * game is already running: the send costs it nothing and
                         * there is no freeze to budget for.
                         *
                         * g_ind_buf is normal CACHED memory - the uncached
                         * SetMemoryAttribute calls cover only the four VIC
                         * buffers below VicBufsEnd - and sits at addr+0x30000,
                         * so it satisfies both of usbDs's requirements. Sending
                         * from the uncached VIC buffers would fail the way
                         * fs::WriteFile did with 0xd401. */
                        /* M83: not after an H.264 stream - its receiver would get a raw frame */
                        if (!g_stream_armed && !g_nvstream_armed && g_ind_size >= FbSlotSize) {
                            if (!UsbReady()) {
                                LogLine("   usb: not Configured (no host, or \"usb\" absent from the arm file) - skipping transport");
                            } else {
                                const u64 u0 = armTicksToNs(armGetSystemTick());
                                bool read_ok = true;
                                for (u64 done = 0; done < FbSlotSize; done += 0x10000) {
                                    const u64 n = (FbSlotSize - done < 0x10000) ? (FbSlotSize - done) : 0x10000;
                                    if (!DbgRead(dbg, g_ind_buf + done, cand.addr + done, n)) { read_ok = false; break; }
                                }
                                const u64 read_ns = armTicksToNs(armGetSystemTick()) - u0;
                                LogLine("   usb: resident slot read %s in %llu ms (%llu B)",
                                        read_ok ? "OK" : "FAILED",
                                        static_cast<unsigned long long>(read_ns / 1000000),
                                        static_cast<unsigned long long>(FbSlotSize));

                                if (read_ok) {
                                    /* must match sft_hdr_t in tools/raw-recv/raw-recv.c */
                                    struct __attribute__((packed)) SftHdr {
                                        u32 magic; u16 version; u16 flags;
                                        u32 width, height, stride, length, block_h_log2, kind;
                                    };
                                    static_assert(sizeof(SftHdr) == 32, "header must match the PC receiver");

                                    SftHdr h = {};
                                    h.magic        = 0x52544653u;   /* "SFTR" */
                                    h.version      = 1;
                                    h.flags        = 0;
                                    h.width        = 1920;
                                    h.height       = 1080;
                                    h.stride       = 7680;
                                    h.length       = static_cast<u32>(FbSlotSize);
                                    h.block_h_log2 = 4;
                                    h.kind         = 0xFE;
                                    std::memcpy(g_usb_hdr, std::addressof(h), sizeof(h));

                                    const u64 s0 = armTicksToNs(armGetSystemTick());
                                    size_t hdr_sent = 0, body_sent = 0;
                                    const bool hdr_ok = UsbSendBuffer(g_usb_hdr, sizeof(SftHdr), std::addressof(hdr_sent));
                                    const bool body_ok = hdr_ok && UsbSendBuffer(g_ind_buf, FbSlotSize, std::addressof(body_sent));
                                    const u64 send_ns = armTicksToNs(armGetSystemTick()) - s0;

                                    const u64 mbps = (send_ns > 0)
                                        ? (static_cast<u64>(body_sent) * UINT64_C(1000)) / (send_ns / UINT64_C(1000) + 1) / UINT64_C(1024)
                                        : 0;
                                    LogLine("   usb: header %s (%zu B), body %s (%zu / %llu B) in %llu ms ~ %llu KB/s",
                                            hdr_ok ? "sent" : "FAILED", hdr_sent,
                                            body_ok ? "sent" : "FAILED", body_sent,
                                            static_cast<unsigned long long>(FbSlotSize),
                                            static_cast<unsigned long long>(send_ns / 1000000),
                                            static_cast<unsigned long long>(mbps));
                                    LogLine("   usb: %s", (hdr_ok && body_ok)
                                            ? "*** A 1080p FRAME LEFT THE CONSOLE OVER USB ***"
                                            : "transport incomplete - see the rc above");
                                }
                            }
                        }

                        /* ---- sustained per-frame capture ------------------
                         * One timing on a title screen is not a streaming
                         * capture. This is the loop a real implementation runs:
                         * wait until the game presents, read the slot it just
                         * presented into, repeat. It measures the per-frame cost
                         * and - just as important - what the GAME's own frame
                         * rate does while we are doing it. */
                        if (!g_stream_armed && !g_nvframe_armed && !g_nvstream_armed && !g_nvp_armed && !g_nv1080_armed) {
                            constexpr u32 CapFrames = 120;

                            const u32 c0 = g_queue_count.load(std::memory_order_relaxed);
                            os::SleepThread(TimeSpan::FromMilliSeconds(1000));
                            fps_before = g_queue_count.load(std::memory_order_relaxed) - c0;

                            const u32 during0 = g_queue_count.load(std::memory_order_relaxed);
                            u32 seen = during0, last_sig = 0;
                            const u64 cap_t0 = armTicksToNs(armGetSystemTick());

                            for (u32 i = 0; i < CapFrames; ++i) {
                                u32 spins = 0;
                                while (g_queue_count.load(std::memory_order_relaxed) == seen && spins < 200) {
                                    os::SleepThread(TimeSpan::FromMilliSeconds(1));
                                    ++spins;
                                }
                                if (g_queue_count.load(std::memory_order_relaxed) == seen) { ++cap_missed; break; }
                                seen = g_queue_count.load(std::memory_order_relaxed);

                                /* read the slot the game just PRESENTED, not the
                                 * one it is drawing into - that is the whole
                                 * point of having the binder intercept. */
                                const s32 slot = g_queue_slot.load(std::memory_order_relaxed);
                                const u64 off  = (slot >= 0 && static_cast<u32>(slot) < 3) ? FbSlotOff[slot] : 0;

                                if (slot >= 0 && slot < 4) { ++slot_hits[slot]; }

                                const u64 t2 = armTicksToNs(armGetSystemTick());
                                bool ok = true;
                                u32  sig = 0;
                                for (u64 done = 0; done < FbSlotSize; done += FbBlockRow) {
                                    const u64 n = (FbSlotSize - done < FbBlockRow) ? (FbSlotSize - done) : FbBlockRow;
                                    if (!DbgRead(dbg, g_ind_buf, cand.addr + off + done, n)) { ok = false; break; }
                                    if (done == 0) {
                                        /* Hash block-row 0 - the TOP of the picture.
                                         * M39 hashed the buffer AFTER the loop, which
                                         * holds the last strip: rows 1024-1151, almost
                                         * all padding below the 1080-row image. It
                                         * barely changes, which is why only 31 of 120
                                         * frames looked distinct. */
                                        for (u32 k = 0; k < 8192; k += 8) { sig = sig * 31u + g_ind_buf[k]; }
                                    }
                                }
                                const u64 dt = armTicksToNs(armGetSystemTick()) - t2;
                                if (!ok) { ++cap_missed; continue; }

                                ++cap_done;
                                cap_sum += dt;
                                if (dt < cap_min) { cap_min = dt; }
                                if (dt > cap_max) { cap_max = dt; }
                                if (dt > UINT64_C(16667000)) { ++cap_over; }
                                if (sig != last_sig) { ++cap_distinct; last_sig = sig; }
                            }
                            cap_ns = armTicksToNs(armGetSystemTick()) - cap_t0;
                            if (cap_ns > 0) {
                                fps_during = static_cast<u32>((static_cast<u64>(seen - during0) * UINT64_C(1000000000)) / cap_ns);
                            }

                            const u32 c1 = g_queue_count.load(std::memory_order_relaxed);
                            os::SleepThread(TimeSpan::FromMilliSeconds(1000));
                            fps_after = g_queue_count.load(std::memory_order_relaxed) - c1;
                        }
                    }
                }

                /* the pump must be off the handle before it is closed */
                if (!DbgIsDmnt(dbg)) { DebugPumpStop(); }
                DbgDetach(dbg);
            }
            /* ---- detached; log everything --------------------------------- */

            VicStage("dbg:2_attached");
            LogLine("   attach(pid=%llu) rc=0x%x via %s: %s",
                    static_cast<unsigned long long>(pid.value), r_attach.GetValue(),
                    attached ? (DbgIsDmnt(dbg) ? "dmnt:cht" : "direct") : "-",
                    attached ? "ATTACHED" : "failed");
            if (!attached) { VicStage("dbg:2_FAILED"); return; }

            LogLine("   walked %u regions (%s); %u big enough (%u exactly %llu B); %u probe reads",
                    steps, walk_complete ? "complete" : "HIT THE STEP CAP", nbig, nexact,
                    static_cast<unsigned long long>(FbSwapSize), reads);
            for (u32 i = 0; i < nbig; ++i) {
                LogLine("     region %u: base=0x%010llx size=%llu%s", i,
                        static_cast<unsigned long long>(big[i].base),
                        static_cast<unsigned long long>(big[i].size),
                        (big[i].size == FbSwapSize) ? "   <== EXACT SWAPCHAIN SIZE" : "");
            }

            if (!found) {
                LogLine("   no exactly-sized region and no signature match");
                VicStage("dbg:no_signature");
                return;
            }

            LogLine("   *** SWAPCHAIN AT 0x%010llx (offset %llu into its region) - matched by %s ***",
                    static_cast<unsigned long long>(cand.addr),
                    static_cast<unsigned long long>(cand.addr - cand.region_base),
                    by_size ? "EXACT SIZE" : "pixel signature");
            for (u32 k = 0; k < 3; ++k) {
                const u8 *h = cand.head[k];
                LogLine("       slot%u +0x%07llx: %02x %02x %02x %02x  %02x %02x %02x %02x  %02x %02x %02x %02x  %02x %02x %02x %02x",
                        k, static_cast<unsigned long long>(FbSlotOff[k]),
                        h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
                        h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
            }

            LogLine("   GAME FROZEN FOR %llu ms (M45 was 4780 ms - only the strip read needs a halt)",
                    static_cast<unsigned long long>(frozen_ns / 1000000));
            LogLine("   drained %u debug events; ContinueDebugEvent rc=0x%x -> %s",
                    nev, r_cont.GetValue(),
                    resumed ? "GAME RUNNING WHILE WE STAY ATTACHED" : "still frozen");
            if (resumed) { DebugPumpLogStats("attached, in total"); }

            if (live_ok) {
                LogLine("   live sample over 120 ms: %s", live_changed
                        ? "*** PIXELS CHANGED - the game is presenting while attached ***"
                        : "identical (game may be paused, or the corner is static)");
                LogLine("       t0: %02x %02x %02x %02x %02x %02x %02x %02x",
                        live_a[0], live_a[1], live_a[2], live_a[3], live_a[4], live_a[5], live_a[6], live_a[7]);
                LogLine("       t1: %02x %02x %02x %02x %02x %02x %02x %02x",
                        live_b[0], live_b[1], live_b[2], live_b[3], live_b[4], live_b[5], live_b[6], live_b[7]);
            }

            if (strip_chunks_ok > 0 && strip_ns > 0) {
                const u64 got     = static_cast<u64>(strip_chunks_ok) * 0x10000;
                const u64 kbps    = (got * UINT64_C(1000000)) / strip_ns;
                const u64 slot_us = (strip_ns * (FbSlotSize / 1024)) / (got / 1024) / 1000;
                LogLine("   read %llu B of block-row in %llu us -> %llu MB/s",
                        static_cast<unsigned long long>(got),
                        static_cast<unsigned long long>(strip_ns / 1000),
                        static_cast<unsigned long long>(kbps / 1000));
                LogLine("   => one full 8,847,360 B slot ~%llu us; 60 fps needs <= 16667 us  [%s]",
                        static_cast<unsigned long long>(slot_us),
                        (slot_us <= 16667) ? "FEASIBLE" : "too slow for 60 fps at full res");
                LogLine("   block-row: nonzero=%u/%llu  distinct=%u  pixels=%u", nonzero,
                        static_cast<unsigned long long>(got), distinct, total_px);
                LogLine("   0xFF per lane: [0]=%u [1]=%u [2]=%u [3]=%u  (the alpha lane is the big one)",
                        lane_ff[0], lane_ff[1], lane_ff[2], lane_ff[3]);
                LogLine("   first 16 B: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
                        g_ind_buf[0], g_ind_buf[1], g_ind_buf[2], g_ind_buf[3],
                        g_ind_buf[4], g_ind_buf[5], g_ind_buf[6], g_ind_buf[7],
                        g_ind_buf[8], g_ind_buf[9], g_ind_buf[10], g_ind_buf[11],
                        g_ind_buf[12], g_ind_buf[13], g_ind_buf[14], g_ind_buf[15]);
            }

            if (full_strips > 0 && full_ns > 0) {
                const u64 mbps = (FbSlotSize * UINT64_C(1000000)) / full_ns / 1000;
                LogLine("   FULL SLOT into RAM: %u/9 strips, %llu us total, %llu MB/s -> %s",
                        full_strips,
                        static_cast<unsigned long long>(full_ns / 1000),
                        static_cast<unsigned long long>(mbps),
                        (full_ns / 1000 <= 16667) ? "*** FITS IN A 60 fps FRAME BUDGET ***"
                                                  : "over budget for 60 fps");
            }

            LogLine("   ---- VIC on real game pixels ----");
            LogLine("   nvmapOwn(capture, cacheable) rc=0x%x -> pinned at 0x%08x", strip_own_rc, strip_pin);
            LogLine("   block-row read %s; strip blit %s", strip_read_ok ? "OK" : "FAILED",
                    strip_blit_ok ? "*** COMPLETED ***" : "did not complete");
            LogLine("   swept %u variants: %u completed, %u dumped", StripVariantCount, strip_ok_count, strip_dump_count);
            for (u32 v = 0; v < StripVariantCount && v < 8; ++v) {
                /* No "identical - field inert" claim here. A byte sum is blind to
                 * reordering, which is exactly what these variants do, and that
                 * label sent three runs chasing a layout bug that did not exist.
                 * Sameness is decided on the PC by md5, not here by a sum. */
                LogLine("     %-12s bytesum=%u", StripVariants[v].name, variant_sum[v]);
            }
            LogLine("   dumps: %s %s   (compare with tools/compare_vic.py)",
                    strip_dumped ? "strip.bin OK" : "strip.bin FAILED",
                    vic_dumped   ? "vic.bin OK"   : "vic.bin FAILED");

            if (cap_done > 0) {
                const u64 avg     = cap_sum / cap_done;
                const u32 cap_fps = (cap_ns > 0) ? static_cast<u32>((static_cast<u64>(cap_done) * UINT64_C(1000000000)) / cap_ns) : 0;
                LogLine("   ---- sustained per-frame capture ----");
                LogLine("   captured %u full frames in %llu ms -> %u fps  (%u distinct, %u missed)",
                        cap_done, static_cast<unsigned long long>(cap_ns / 1000000),
                        cap_fps, cap_distinct, cap_missed);
                LogLine("   per-frame read: min %llu us  avg %llu us  max %llu us  (%u of %u over the 16667 us budget)",
                        static_cast<unsigned long long>(cap_min / 1000),
                        static_cast<unsigned long long>(avg / 1000),
                        static_cast<unsigned long long>(cap_max / 1000),
                        cap_over, cap_done);
                LogLine("   slots read: [0]=%u [1]=%u [2]=%u  (a rotating swapchain should hit all three)",
                        slot_hits[0], slot_hits[1], slot_hits[2]);
                /* Compare against the average of before and after, with a tight
                 * tolerance. M39 used "before - 6" and called 56 vs 59/61 fps
                 * unaffected; that hid a real ~4 fps dip. */
                const u32 base = (fps_before + fps_after) / 2;
                LogLine("   game presented: %u fps before, %u during, %u after -> %d fps delta  [%s]",
                        fps_before, fps_during, fps_after,
                        static_cast<int>(fps_during) - static_cast<int>(base),
                        (fps_during + 3 >= base) ? "*** GAME UNAFFECTED ***" : "GAME SLOWED while capturing");
            } else if (cap_missed > 0) {
                LogLine("   capture loop never got a frame (%u misses) - was the game presenting?", cap_missed);
            }

            if (dumped && dump_ns > 0) {
                const u64 mbps = (FbSlotSize * UINT64_C(1000000)) / dump_ns / 1000;
                LogLine("   *** WROTE A WHOLE FRAME (game stopped - no tearing): %s (%llu B, %u chunks, %llu ms, %llu MB/s incl. SD) ***",
                        FrameBinPath, static_cast<unsigned long long>(FbSlotSize), dump_chunks,
                        static_cast<unsigned long long>(dump_ns / 1000000),
                        static_cast<unsigned long long>(mbps));
                char meta[256];
                const int n = std::snprintf(meta, sizeof(meta),
                        "addr=0x%llx\nslot_bytes=%llu\nwidth=1920\nheight=1080\npadded_height=1152\n"
                        "pitch=7680\nbpp=4\nblock_height_log2=4\nkind=0xfe\nformat=A8B8G8R8 (bytes R,G,B,A)\n",
                        static_cast<unsigned long long>(cand.addr),
                        static_cast<unsigned long long>(FbSlotSize));
                fs::DeleteFile(FrameTxtPath);
                if (n > 0 && R_SUCCEEDED(fs::CreateFile(FrameTxtPath, n))) {
                    fs::FileHandle mf;
                    if (R_SUCCEEDED(fs::OpenFile(std::addressof(mf), FrameTxtPath, fs::OpenMode_Write))) {
                        static_cast<void>(fs::WriteFile(mf, 0, meta, n, fs::WriteOption::Flush));
                        fs::CloseFile(mf);
                    }
                }
                VicStage("dbg:FRAME_ON_SD");
            } else {
                LogLine("   frame dump did not complete (%u chunks)", dump_chunks);
                VicStage("dbg:dump_failed");
            }
        }

        /* ---- M68: NVENC magic probe ---------------------------------------
         * The cheapest test that validates the whole encode approach. It fills
         * nvenc_h264_drv_pic_setup_s with nothing but the magic and submits,
         * then reads back what the firmware thought:
         *
         *   BAD_MAGIC     (0x30000004) -> wrong generation, try 6.0 next
         *   INVALID_INPUT (0x30000002) -> magic ACCEPTED, config incomplete.
         *                                 That is the expected result here and
         *                                 means the method table, the class id
         *                                 and the struct layout are all right.
         *   NONE          (0)          -> it encoded something
         *
         * Safe by construction: the firmware validates the magic and reports an
         * error rather than hanging, unlike the VIC where a bad surface address
         * takes the compositor down.
         *
         * Buffers are carved out of the VIC destination allocation, which is
         * already nvmap'd; they only need pinning onto the msenc channel, since
         * MAP_CMD_BUFFER is per-channel. The setup struct must be 256-byte
         * aligned, which offset 0 of a page-aligned buffer satisfies. */
        /* M71: the NVENC ladder.
         *
         * M69 swept candidate magics and learned nothing, because every case -
         * including a deliberately invalid control - behaved identically. That
         * is the signature of a job that never runs, and no amount of varying
         * the CONTENTS of a job that never runs will say why.
         *
         * So stop varying the content and vary the STRUCTURE instead. Five
         * submits on one channel, each adding exactly one layer:
         *
         *   L0  bare INCR_SYNCPT, IMMEDIATE      does host1x run our cmdbuf here?
         *   L1  + SETCL to class 0x21            does the class switch survive?
         *   L2  + one method write               are methods accepted?
         *   L3  + full method set + EXECUTE      is the job handed to the engine?
         *   L4  same, but INCR on OP_DONE        does the engine COMPLETE it?
         *
         * L0-L3 end with an IMMEDIATE increment, which host1x performs as it
         * retires the opcode regardless of what the engine does. So a fence that
         * moves means "host1x got this far". The first level whose fence does
         * NOT move is the layer that is broken, and that is a fact rather than
         * an inference. If all of L0-L3 pass and only L4 stalls, the engine is
         * receiving fully-formed work and failing to finish it - which is a
         * completely different problem from the one we have been chasing.
         *
         * L3/L4 carry a real, fully populated H.264 all-intra IDR setup with
         * every surface the engine can dereference, at a deliberately tiny
         * 256x128 so the encode is trivial. That is hypothesis (3) from M68-M69,
         * tested for free inside the ladder rather than as a separate run. */
        constexpr u32 NvEncW = 256;      /* 16 MBs across */
        constexpr u32 NvEncH = 128;      /*  8 MBs down   */

        /* all 256-aligned: every method below takes an address >> 8 */
        constexpr u32 EncSetupOff  = 0x000000;   /* drv_pic_setup      512 B */
        constexpr u32 EncSliceOff  = 0x000200;   /* slice_control      128 B */
        constexpr u32 EncMeOff     = 0x000280;   /* me_control         192 B */
        constexpr u32 EncMdOff     = 0x000340;   /* md_control         128 B */
        constexpr u32 EncQOff      = 0x0003C0;   /* quant_control      192 B */
        constexpr u32 EncStatOff   = 0x001000;   /* pic_stat           128 B */
        constexpr u32 EncBitsOff   = 0x002000;   /* bitstream          256 K */
        constexpr u32 EncBitsSize  = 0x040000;
        constexpr u32 EncHistOff   = 0x042000;   /* IO history          64 K */
        constexpr u32 EncHistSize  = 0x010000;
        constexpr u32 EncInYOff    = 0x060000;
        constexpr u32 EncInUVOff   = EncInYOff  + NvEncW * NvEncH;
        constexpr u32 EncRefYOff   = EncInUVOff + NvEncW * NvEncH / 2;
        constexpr u32 EncRefUVOff  = EncRefYOff + NvEncW * NvEncH;
        constexpr u32 EncEnd       = EncRefUVOff + NvEncW * NvEncH / 2;
        static_assert(EncEnd <= VicDstSize, "NVENC probe surfaces do not fit the VIC dst buffer");

        /* One surface_cfg. `tiled` is the 16x16 tiling the header says reference
         * pictures must use; input comes from the VIC as plain pitch-linear. */
        void FillEncSurface(nvenc_h264_surface_cfg_s *c, u32 w, u32 h, bool tiled) {
            std::memset(c, 0, sizeof(*c));
            c->frame_width_minus1  = static_cast<unsigned short>(w - 1);
            c->frame_height_minus1 = static_cast<unsigned short>(h - 1);
            c->sfc_pitch           = static_cast<unsigned short>(w);
            c->sfc_pitch_chroma    = static_cast<unsigned short>(w);
            c->sfc_trans_mode      = 0;
            c->luma_top_frm_offset   = 0;
            c->luma_bot_offset       = 0;
            c->chroma_top_frm_offset = 0;
            c->chroma_bot_offset     = 0;
            c->block_height   = 0;
            c->tiled_16x16    = tiled ? 1 : 0;
            c->memory_mode    = 0;      /* semi-planar NV12 */
            c->nv21_enable    = 0;
            c->input_bl_mode  = 0;
        }

        /* A complete single-frame IDR configuration: baseline profile, CAVLC,
         * constant QP, one slice, no references consulted. Everything the
         * firmware might dereference is present and in range. */
        void FillEncSetup(u8 *base) {
            auto *st = reinterpret_cast<nvenc_h264_drv_pic_setup_s *>(base + EncSetupOff);
            std::memset(base + EncSetupOff, 0, EncQOff + 192 - EncSetupOff);

            st->magic = NV_NVENC_DRV_MAGIC_VALUE;
            FillEncSurface(std::addressof(st->input_cfg),     NvEncW, NvEncH, false);
            FillEncSurface(std::addressof(st->refpic_cfg),    NvEncW, NvEncH, true);
            FillEncSurface(std::addressof(st->outputpic_cfg), NvEncW, NvEncH, true);
            FillEncSurface(std::addressof(st->half_scaled_outputpic_cfg), NvEncW / 2, NvEncH / 2, true);

            st->sps_data.profile_idc               = 66;    /* baseline */
            st->sps_data.level_idc                 = 42;
            st->sps_data.chroma_format_idc         = 1;     /* 4:2:0 */
            st->sps_data.pic_order_cnt_type        = 2;     /* all-intra: simplest */
            st->sps_data.log2_max_frame_num_minus4 = 0;
            st->sps_data.frame_mbs_only            = 1;

            st->pps_data.pic_param_set_id                        = 0;
            st->pps_data.entropy_coding_mode_flag                = 0;   /* CAVLC */
            st->pps_data.num_ref_idx_l0_active_minus1            = 0;
            st->pps_data.num_ref_idx_l1_active_minus1            = 0;
            st->pps_data.pic_init_qp_minus26                     = 0;   /* QP 26 */
            st->pps_data.deblocking_filter_control_present_flag  = 1;

            auto *rc = std::addressof(st->rate_control);
            rc->hrd_type  = 2;
            rc->QP[0] = rc->QP[1] = rc->QP[2] = 26;
            rc->minQP[0] = rc->minQP[1] = rc->minQP[2] = 10;
            rc->maxQP[0] = rc->maxQP[1] = rc->maxQP[2] = 51;
            rc->framerate  = 60;
            rc->gop_length = 0xFFFFFFFFu;           /* infinite: every frame IDR */
            rc->rhopbi[0] = rc->rhopbi[1] = rc->rhopbi[2] = 256;

            auto *pc = std::addressof(st->pic_control);
            pc->pic_struct            = 0;          /* frame */
            pc->pic_type              = 3;          /* IDR   */
            pc->ref_pic_flag          = 1;
            pc->slice_mode            = 1;          /* static, from the array below */
            pc->codec                 = nvenc::CONTROL_CODEC_H264;
            pc->frame_num             = 0;
            pc->pic_order_cnt_lsb     = 0;
            pc->idr_pic_id            = 0;
            pc->num_forced_slices_minus1 = 0;
            pc->num_me_controls_minus1   = 0;
            pc->num_md_controls_minus1   = 0;
            pc->num_q_controls_minus1    = 0;
            pc->slice_control_offset  = EncSliceOff - EncSetupOff;
            pc->me_control_offset     = EncMeOff    - EncSetupOff;
            pc->md_control_offset     = EncMdOff    - EncSetupOff;
            pc->q_control_offset      = EncQOff     - EncSetupOff;
            pc->hist_buf_size         = EncHistSize;
            pc->bitstream_buf_size    = EncBitsSize;
            pc->bitstream_start_pos   = 0;
            pc->max_slice_size        = EncBitsSize;

            auto *sl = reinterpret_cast<nvenc_h264_slice_control_s *>(base + EncSliceOff);
            std::memset(sl, 0, sizeof(*sl));
            sl->num_mb       = (NvEncW / 16) * (NvEncH / 16);   /* the whole picture */
            sl->qp_avr       = 26;
            sl->qp_slice_min = 10;
            sl->qp_slice_max = 51;
            sl->force_intra  = 1;

            auto *me = reinterpret_cast<nvenc_h264_me_control_s *>(base + EncMeOff);
            std::memset(me, 0, sizeof(*me));
            me->refinement_mode = 1;    /* qpel */

            auto *md = reinterpret_cast<nvenc_h264_md_control_s *>(base + EncMdOff);
            std::memset(md, 0, sizeof(*md));
            md->intra_luma4x4_mode_enable   = 0x1FF;   /* all nine 4x4 modes   */
            md->intra_luma8x8_mode_enable   = 0x1FF;
            md->intra_luma16x16_mode_enable = 0xF;     /* all four 16x16 modes */
            md->intra_chroma_mode_enable    = 0xF;

            auto *q = reinterpret_cast<nvenc_h264_quant_control_s *>(base + EncQOff);
            std::memset(q, 0, sizeof(*q));
            q->qpp_mode = 0;   /* no coefficient pruning */
        }

        void TryNvencProbe(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle) {
            if (g_engine_wedged) { LogLine("   nvenc: skipped - an engine job is stuck this boot"); return; }
            if (g_clk_armed) { ClocksHoldForEngines("nvenc"); }
            VicStage("nvp:1_open");
            u32 efd = 0, nverr = 0;
            if (R_FAILED(NvOpen("/dev/nvhost-msenc", std::addressof(efd), std::addressof(nverr))) || nverr != 0) {
                LogLine("   nvenc-probe: /dev/nvhost-msenc open failed nverr=%u", nverr);
                return;
            }
            LogLine("   ---- NVENC LADDER (magic 0x%08x, %ux%u) ----",
                    static_cast<unsigned>(NV_NVENC_DRV_MAGIC_VALUE), NvEncW, NvEncH);

            u32 esyncpt = 0;
            {
                struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
                nverr = 0;
                NvIoctl(efd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
                esyncpt = gs.syncpt;
            }
            { struct { u32 fd; } sn = { nvmap_fd }; nverr = 0;
              NvIoctl(efd, NvHostIocChannelSetNvmapFd, std::addressof(sn), sizeof(sn), std::addressof(nverr)); }
            /* bound so a level that genuinely hangs the engine does not hold the
             * channel down for the levels after it */
            { struct { u32 ms; } to = { 1000 }; nverr = 0;
              NvIoctl(efd, NvHostIocChannelSetSubmitTo, std::addressof(to), sizeof(to), std::addressof(nverr)); }

            VicStage("nvp:2_pin");
            u32 buf_addr = 0, cmd_addr = 0;
            MapCmdBuffer(efd, dst_handle, std::addressof(buf_addr), "nvenc-buf", 0);
            MapCmdBuffer(efd, cmd_handle, std::addressof(cmd_addr), "nvenc-cmd", 0);
            LogLine("   syncpt=%u (the VIC uses 12) buf=0x%08x cmd=0x%08x", esyncpt, buf_addr, cmd_addr);
            if (buf_addr == 0) { LogLine("   buffer pin failed - refusing to submit"); NvClose(efd); return; }

            /* Grey input, so the encoder has something legal to read even before
             * a real frame ever lands here. */
            std::memset(g_vic_dst_buf + EncInYOff,  0x80, NvEncW * NvEncH);
            std::memset(g_vic_dst_buf + EncInUVOff, 0x80, NvEncW * NvEncH / 2);
            std::memset(g_vic_dst_buf + EncRefYOff, 0x00, EncEnd - EncRefYOff);
            std::memset(g_vic_dst_buf + EncHistOff, 0x00, EncHistSize);

            auto *stat = reinterpret_cast<nvenc_pic_stat_s *>(g_vic_dst_buf + EncStatOff);

            struct Level { const char *name; u32 depth; bool op_done; };
            const Level levels[] = {
                { "L0  bare INCR_SYNCPT (no class, no engine)", 0, false },
                { "L1  + SETCL class 0x21",                     1, false },
                { "L2  + SET_APPLICATION_ID",                   2, false },
                { "L3  + full surfaces + EXECUTE",              3, false },
                { "L4  same, INCR on OP_DONE",                  3, true  },
            };

            for (u32 li = 0; li < sizeof(levels) / sizeof(levels[0]); ++li) {
                const Level &L = levels[li];

                std::memset(g_vic_dst_buf + EncStatOff, 0, sizeof(nvenc_pic_stat_s));
                if (L.depth >= 3) {
                    FillEncSetup(g_vic_dst_buf);
                    std::memset(g_vic_dst_buf + EncBitsOff, 0, 0x1000);
                }
                armDCacheFlush(g_vic_dst_buf, EncEnd);

                VicStage("nvp:3_submit");
                auto *w = reinterpret_cast<u32 *>(g_vic_cmd_buf);
                u32 n = 0;
                auto m = [&](u32 method, u32 value) {
                    w[n++] = Host1xIncr0x10x2; w[n++] = method >> 2; w[n++] = value;
                };
                if (L.depth >= 1) {
                    w[n++] = vic::Host1xOpcodeSetClass(0, nvenc::HOST1X_CLASS_NVENC, 0);
                }
                if (L.depth >= 2) {
                    m(nvenc::SET_APPLICATION_ID, nvenc::APPLICATION_ID_H264);
                }
                if (L.depth >= 3) {
                    m(nvenc::SET_CONTROL_PARAMS,      nvenc::CONTROL_CODEC_H264);
                    m(nvenc::SET_PICTURE_INDEX,       0);
                    m(nvenc::SET_IN_DRV_PIC_SETUP,    (buf_addr + EncSetupOff) >> 8);
                    m(nvenc::SET_IN_CUR_PIC,          (buf_addr + EncInYOff)   >> 8);
                    m(nvenc::SET_IN_CUR_PIC_CHROMA_U, (buf_addr + EncInUVOff)  >> 8);
                    m(nvenc::SET_OUT_REF_PIC_LUMA,    (buf_addr + EncRefYOff)  >> 8);
                    m(nvenc::SET_OUT_REF_PIC_CHROMA,  (buf_addr + EncRefUVOff) >> 8);
                    m(nvenc::SET_IOHISTORY,           (buf_addr + EncHistOff)  >> 8);
                    m(nvenc::SET_OUT_ENC_STATUS,      (buf_addr + EncStatOff)  >> 8);
                    m(nvenc::SET_OUT_BITSTREAM,       (buf_addr + EncBitsOff)  >> 8);
                    m(nvenc::EXECUTE,                 1u << 8);
                }
                n = AppendIncrSyncpt(w, n, esyncpt, L.op_done);
                armDCacheFlush(g_vic_cmd_buf, VicCmdSize);

                alignas(8) u8 sb[16 + 12 + 20 + 4] = {};
                u32 off = 0;
                auto put = [&](u32 v) { std::memcpy(sb + off, std::addressof(v), 4); off += 4; };
                put(1); put(0); put(1); put(1);
                put(cmd_handle); put(0); put(n);
                put(esyncpt); put(1); put(0); put(0); put(0);
                const u32 fence_off = off; put(0);
                const u32 sz = off;
                const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;
                u32 fence_val = 0; nverr = 0;
                const auto rc = NvIoctl(efd, req, sb, sz, std::addressof(nverr));
                std::memcpy(std::addressof(fence_val), sb + fence_off, 4);

                if (R_FAILED(rc) || nverr != 0) {
                    LogLine("   %-44s SUBMIT REJECTED rc=0x%x nverr=%u", L.name, rc, nverr);
                    continue;
                }

                const u32 cfd = CtrlFd();
                bool done = false;
                u32 seen = 0;
                if (cfd != 0) {
                    struct { u32 id; u32 thresh; u32 timeout; } a = { esyncpt, fence_val, 200 };
                    u32 we = 0;
                    NvIoctl(cfd, NvHostIocCtrlSyncptWait, std::addressof(a), sizeof(a), std::addressof(we));
                    struct { u32 id; u32 value; } r = { esyncpt, 0 };
                    for (u32 spin = 0; spin < 400 && !done; ++spin) {
                        u32 e2 = 0; r.value = 0;
                        NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                        seen = r.value;
                        done = (seen >= fence_val);
                        if (!done) { os::SleepThread(TimeSpan::FromMicroSeconds(200)); }
                    }
                }
                armDCacheFlush(g_vic_dst_buf, EncEnd);

                if (L.depth < 3) {
                    LogLine("   %-44s words=%2u fence %u/%u  %s", L.name, n, seen, fence_val,
                            done ? "REACHED" : "*** STALLED - this layer is the problem ***");
                } else {
                    const u32 ucode = stat->ucode_error_status;
                    const u32 est   = stat->error_status;
                    u32 nz = 0;
                    for (u32 i = 0; i < 4096; ++i) { if (g_vic_dst_buf[EncBitsOff + i] != 0) { ++nz; } }
                    LogLine("   %-44s words=%2u fence %u/%u %s  err=%u ucode=0x%08x (%s)  bitstream %u/4096 B nonzero  bits=%u",
                            L.name, n, seen, fence_val, done ? "REACHED" : "STALLED",
                            est, ucode, nvenc::ErrName(ucode), nz, stat->total_bit_count);
                }
            }

            UnmapCmdBuffer(efd, dst_handle);
            NvClose(efd);
            VicStage("nvp:done");
        }


        /* ---- M73: NVJPG, the hardware JPEG encoder -----------------------
         *
         * The compression path. See applet_mitm_nvjpg.cpp for why this engine
         * rather than NVENC.
         *
         * Every attempt gets a FRESH CHANNEL. That is the fix for the flaw
         * that invalidated M71: one channel shared across attempts means the
         * first job to hang the engine stalls every later job identically, so
         * nothing after the first is informative. Open, submit, wait, close.
         *
         * input_type is not documented in NVIDIA's public header, so it is
         * swept rather than guessed. memory_mode 0 is semi-planar, which is
         * what the VIC already produces. */
        bool NvjpgOneAttempt(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle,
                             const NvjpgLayout &L, u32 memory_mode, u32 input_type,
                             u32 *out_scan_len, u32 *out_err) {
            *out_scan_len = 0; *out_err = 0xFFFFFFFFu;

            u32 jfd = 0, nverr = 0;
            if (R_FAILED(NvOpen("/dev/nvhost-nvjpg", std::addressof(jfd), std::addressof(nverr))) || nverr != 0) {
                LogLine("   nvjpg: /dev/nvhost-nvjpg open FAILED nverr=%u", nverr);
                return false;
            }

            u32 syncpt = 0;
            {
                struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
                nverr = 0;
                NvIoctl(jfd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
                syncpt = gs.syncpt;
            }
            /* M73 never logged this. If nvjpg were handed the VIC's syncpoint
             * (12), our increments would corrupt nvnflinger's - the M63
             * RESCUE_INCR failure - so it needs to be on the record. */
            if (syncpt == 12) {
                LogLine("   nvjpg: syncpt is 12, the SAME one nvnflinger composites on - REFUSING");
                NvClose(jfd);
                return false;
            }
            { struct { u32 fd; } sn = { nvmap_fd }; nverr = 0;
              NvIoctl(jfd, NvHostIocChannelSetNvmapFd, std::addressof(sn), sizeof(sn), std::addressof(nverr)); }
            /* M74: deliberately NOT setting SET_SUBMIT_TIMEOUT. M73 set 1000 ms,
             * so every stalled attempt ended in a channel abort, and repeated
             * engine resets are a plausible contributor to the compositor
             * corruption that ended that run. nvservices' own default is
             * gentler, and we close the channel ourselves anyway. */

            u32 buf_addr = 0, cmd_addr = 0;
            MapCmdBuffer(jfd, dst_handle, std::addressof(buf_addr), "nvjpg-buf", 0);
            MapCmdBuffer(jfd, cmd_handle, std::addressof(cmd_addr), "nvjpg-cmd", 0);
            if (buf_addr == 0) {
                LogLine("   nvjpg: buffer pin failed - refusing to submit");
                NvClose(jfd);
                return false;
            }

            /* M74: M27's lesson, applied to this engine at last. M73's fourth
             * case ran a PLANAR encode with chroma_v_addr = 0, i.e. handed the
             * engine a null surface - and a zero address does not fail
             * politely, it wedges the pipe. It took the compositor with it and
             * cost a forced power-off. Every address the engine will
             * dereference is checked here, once. */
            const u32 a_param = buf_addr + L.param_off,  a_status = buf_addr + L.status_off;
            const u32 a_bits  = buf_addr + L.bits_off,   a_luma   = buf_addr + L.luma_off;
            const u32 a_chroma = buf_addr + L.chroma_off;
            const u32 a_chroma_v = (memory_mode == 1) ? (a_chroma + L.w * L.h / 4) : 0;
            if (a_param == 0 || a_status == 0 || a_bits == 0 || a_luma == 0 || a_chroma == 0 ||
                (memory_mode == 1 && a_chroma_v == 0)) {
                LogLine("   nvjpg: REFUSING to submit, a surface address is zero "
                        "(param=%#x status=%#x bits=%#x luma=%#x cu=%#x cv=%#x)",
                        a_param, a_status, a_bits, a_luma, a_chroma, a_chroma_v);
                UnmapCmdBuffer(jfd, dst_handle);
                NvClose(jfd);
                return false;
            }

            NvjpgFillParams(g_vic_dst_buf, L, memory_mode, input_type);
            std::memset(g_vic_dst_buf + L.status_off, 0, sizeof(nvjpg_enc_status));
            std::memset(g_vic_dst_buf + L.bits_off, 0, 0x1000);
            armDCacheFlush(g_vic_dst_buf, VicDstSize);

            auto *w = reinterpret_cast<u32 *>(g_vic_cmd_buf);
            u32 n = NvjpgBuildCmdbuf(w, a_param, a_status, a_bits, a_luma, a_chroma, a_chroma_v);
            n = AppendIncrSyncpt(w, n, syncpt, true);
            armDCacheFlush(g_vic_cmd_buf, VicCmdSize);

            alignas(8) u8 sb[16 + 12 + 20 + 4] = {};
            u32 off = 0;
            auto put = [&](u32 v) { std::memcpy(sb + off, std::addressof(v), 4); off += 4; };
            put(1); put(0); put(1); put(1);
            put(cmd_handle); put(0); put(n);
            put(syncpt); put(1); put(0); put(0); put(0);
            const u32 fence_off = off; put(0);
            const u32 sz = off;
            const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;
            u32 fence_val = 0; nverr = 0;
            const auto rc = NvIoctl(jfd, req, sb, sz, std::addressof(nverr));
            std::memcpy(std::addressof(fence_val), sb + fence_off, 4);

            bool done = false;
            u32 seen = 0;
            if (R_SUCCEEDED(rc) && nverr == 0) {
                const u32 cfd = CtrlFd();
                if (cfd != 0) {
                    struct { u32 id; u32 thresh; u32 timeout; } a = { syncpt, fence_val, 300 };
                    u32 we = 0;
                    NvIoctl(cfd, NvHostIocCtrlSyncptWait, std::addressof(a), sizeof(a), std::addressof(we));
                    struct { u32 id; u32 value; } r = { syncpt, 0 };
                    for (u32 spin = 0; spin < 400 && !done; ++spin) {
                        u32 e2 = 0; r.value = 0;
                        NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                        seen = r.value;
                        done = (seen >= fence_val);
                        if (!done) { os::SleepThread(TimeSpan::FromMicroSeconds(200)); }
                    }
                }
            }
            armDCacheFlush(g_vic_dst_buf, VicDstSize);

            const auto *st = reinterpret_cast<const nvjpg_enc_status *>(g_vic_dst_buf + L.status_off);
            *out_err      = st->error_status;
            *out_scan_len = st->bitstream_size;

            LogLine("   nvjpg mem_mode=%u input_type=%u words=%u rc=0x%x nverr=%u fence %u/%u %s"
                    "  err=%u bytes=%u mcu=%ux%u cycles=%u",
                    memory_mode, input_type, n, rc, nverr, seen, fence_val,
                    done ? "REACHED" : "STALLED",
                    st->error_status, st->bitstream_size, st->mcu_x, st->mcu_y, st->cycle_count);

            UnmapCmdBuffer(jfd, dst_handle);
            NvClose(jfd);
            return done && st->error_status == 0 && st->bitstream_size > 0;
        }

        void TryNvjpgProbe(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle) {
            if (g_engine_wedged) { LogLine("   nvjpg-enc: skipped - an engine job is stuck this boot"); return; }
            if (g_clk_armed) { ClocksHoldForEngines("nvjpg-enc"); }
            VicStage("jpg:1");

            NvjpgLayout L = {};
            L.param_off  = 0x000000;
            L.status_off = 0x002000;
            L.bits_off   = 0x003000;
            L.bits_size  = 0x080000;
            L.luma_off   = 0x090000;
            L.w = 1280; L.h = 720;
            L.chroma_off = L.luma_off + L.w * L.h;
            L.quality    = g_nvjpg_quality;
            static_assert(0x090000 + 1280 * 720 * 3 / 2 <= VicDstSize, "nvjpg probe surfaces must fit");

            /* A gradient with a hard edge: compresses to something obviously
             * non-trivial, and any plane mix-up is visible at a glance. */
            for (u32 y = 0; y < L.h; ++y) {
                u8 *row = g_vic_dst_buf + L.luma_off + y * L.w;
                for (u32 x = 0; x < L.w; ++x) {
                    row[x] = static_cast<u8>(((x * 255) / L.w) ^ ((y < L.h / 2) ? 0 : 0xFF));
                }
            }
            for (u32 y = 0; y < L.h / 2; ++y) {
                u8 *row = g_vic_dst_buf + L.chroma_off + y * L.w;
                for (u32 x = 0; x < L.w / 2; ++x) {
                    row[2 * x + 0] = static_cast<u8>((x * 255) / (L.w / 2));
                    row[2 * x + 1] = static_cast<u8>((y * 255) / (L.h / 2));
                }
            }

            auto wrap_and_save = [&](u32 scan_len, u32 attempt) {
                if (scan_len == 0 || scan_len > L.bits_size) { return; }
                u8 *out = g_vic_dst_buf + L.chroma_off + L.w * L.h / 2;
                const u32 avail = VicDstSize - static_cast<u32>(out - g_vic_dst_buf);
                if (scan_len + 0x400 > avail) { return; }
                const u32 total = NvjpgWriteContainer(out, L.w, L.h, L.quality,
                                                      g_vic_dst_buf + L.bits_off, scan_len);
                char path[64];
                std::snprintf(path, sizeof(path), "sdmc:/nvjpg-%03u.jpg", attempt);
                /* M78: `out` is inside the uncached engine buffer - the same
                 * write that could never have succeeded (see WriteSdVerified) */
                if (WriteEngineOutputToSd(path, out, total, nullptr)) {
                    LogLine("   *** NVJPG ENCODED %u BYTES -> %s (%u B file) ***", scan_len, path, total);
                }
            };

            /* ---- M74: the power-gating test ------------------------------
             *
             * M73 established that NVJPG fails exactly as NVENC does: channel
             * real, submit accepted, engine never runs, cycles=0. Two engines,
             * two unrelated configs, one with no version word to get wrong. So
             * the blocker is not configuration.
             *
             * The one difference left between these engines and the VIC, which
             * works for us, is that nvnflinger drives the VIC continuously. It
             * is powered, clocked and initialised before we touch it. NVENC and
             * NVJPG sit idle, and an idle Tegra engine is clock/power-gated - a
             * gated engine behaves precisely like this.
             *
             * That is testable without guessing a single ioctl. The system uses
             * NVJPG to encode screenshots. So: submit one well-formed job per
             * second for a long window while the console's own software wakes
             * the engine. If an attempt completes exactly when a screenshot is
             * taken, gating is the answer and the fix is to find how nvservices
             * ungates. If every attempt fails regardless, gating is ruled out
             * and the cause is elsewhere.
             *
             * Either result is worth the run, which is the point. */
            const u32 attempts = g_nvjpg_attempts;
            LogLine("   ---- NVJPG POWER-GATING TEST (quality %u, %u attempts, ~1/s) ----",
                    g_nvjpg_quality, attempts);
            LogLine("   TAKE SCREENSHOTS NOW - press Capture repeatedly for the next ~%u seconds.", attempts);
            LogLine("   The system encodes every screenshot with this engine; if one of our jobs");
            LogLine("   completes in the same second, power gating is confirmed.");

            u32 n_ok = 0, n_fail = 0, first_ok = 0;
            for (u32 i = 0; i < attempts; ++i) {
                u32 scan_len = 0, err = 0;
                const bool ok = NvjpgOneAttempt(nvmap_fd, cmd_handle, dst_handle, L,
                                                0 /* semi-planar, what the VIC makes */,
                                                0 /* input_type: M73 showed 0,1,2 behave alike */,
                                                std::addressof(scan_len), std::addressof(err));
                if (ok) {
                    if (n_ok == 0) { first_ok = i; }
                    ++n_ok;
                    wrap_and_save(scan_len, i);
                    /* One success answers the question. Keep going a little so
                     * the log shows whether it stays up or gates off again. */
                    if (n_ok >= 3) { break; }
                } else {
                    ++n_fail;
                }
                os::SleepThread(TimeSpan::FromMilliSeconds(1000));
            }

            LogLine("   ---- GATING TEST RESULT: %u completed, %u failed%s ----",
                    n_ok, n_fail,
                    n_ok > 0 ? "  *** THE ENGINE CAN BE MADE TO RUN ***"
                             : "  (no attempt ran - power gating is NOT the explanation)");
            if (n_ok > 0) {
                LogLine("   first success was attempt #%u - correlate that second with when "
                        "a screenshot was taken", first_ok);
            }
            VicStage("jpg:done");
        }

        /* ---- M76: NVJPG decode, the positive control ----------------------
         *
         * Every non-VIC job this project has submitted carried a configuration
         * that was itself a guess, so no stall could be attributed: engine,
         * clock, submit path and config were all unknowns at once. This job
         * removes the config from that list. The picture-info record is
         * generated on the PC by tools/nvjpg_dec_control.py in the T210 layout
         * that averne's oss-nvjpg drives on this hardware under Horizon, and
         * was checked byte-for-byte against that project's own struct and
         * parser (0 diffs in 0xB2C bytes). The method sequence is the same one
         * oss-nvjpg submits, plus the SETCL an L4T kernel would insert.
         *
         * So the outcomes mean something:
         *   completes, output matches  -> our submit path drives non-VIC
         *                                 engines; M68-M74 were clock and/or
         *                                 config. Encoding is a config problem.
         *   stalls with the clock held -> the problem is in how THIS process
         *                                 reaches the engine, not in any config.
         *
         * Two guards, both from this project's own history:
         *   - no submit unless clkrst shows NVJPG clocked after the mm:u
         *     request. A job the engine cannot run is what wedged M74.
         *   - on a stall the channel is deliberately LEFT OPEN. M74 found the
         *     wedge inside teardown (NvClose blocked ~20 s, then the compositor
         *     went), so this run does not tear down a channel with a stuck job.
         */
        void TryNvjpgDecodeControl(u32 nvmap_fd, u32 cmd_handle, u32 dst_handle) {
            namespace ctl = nvjpg_dec_control;
            VicStage("jd:1");
            LogLine("   ---- NVJPG DECODE POSITIVE CONTROL (M77: clock ensured after open, read at submit) ----");
            if (g_engine_wedged) { LogLine("   an earlier engine job never completed - not submitting"); return; }
            ON_SCOPE_EXIT { ClockWatchStop(); };

            /* M77: informational only. M76 gated the whole probe here on a
             * hold made ~10 s earlier, and Run B found NVJPG back at 0 by the
             * time it looked. The clock is now established after the channel
             * is open (the order oss-nvjpg and nvtegra both use) and checked
             * immediately before the submit - see ClockEnsure below. */
            ClockSurvey("jpgdec-pre");

            /* Layout inside the (uncached) dst buffer. Every offset is
             * 256-aligned: host1x carries addresses >> 8. */
            constexpr u32 PicOff = 0x000000, StatOff = 0x001000, ScanOff = 0x002000, OutOff = 0x010000;
            constexpr u32 OutSize = ctl::Pitch * ctl::Height;
            static_assert(sizeof(ctl::PictureInfo) <= StatOff - PicOff);
            static_assert(sizeof(ctl::ScanData) <= OutOff - ScanOff);
            static_assert(OutOff + OutSize <= VicDstSize);

            u32 jfd = 0, nverr = 0;
            if (R_FAILED(NvOpen("/dev/nvhost-nvjpg", std::addressof(jfd), std::addressof(nverr))) || nverr != 0) {
                LogLine("   jpgdec: /dev/nvhost-nvjpg open FAILED nverr=%u", nverr);
                VicStage("jd:open_FAILED");
                return;
            }
            u32 syncpt = 0;
            {
                struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
                nverr = 0;
                NvIoctl(jfd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
                syncpt = gs.syncpt;
            }
            if (syncpt == 0 || syncpt == 12) {
                LogLine("   jpgdec: syncpt=%u (%s) - REFUSING", syncpt, syncpt == 12 ? "nvnflinger's" : "none");
                NvClose(jfd);
                VicStage("jd:bad_syncpt");
                return;
            }
            { struct { u32 fd; } sn = { nvmap_fd }; nverr = 0;
              NvIoctl(jfd, NvHostIocChannelSetNvmapFd, std::addressof(sn), sizeof(sn), std::addressof(nverr)); }

            u32 buf_addr = 0, cmd_addr = 0;
            MapCmdBuffer(jfd, dst_handle, std::addressof(buf_addr), "jpgdec-buf", 0);
            MapCmdBuffer(jfd, cmd_handle, std::addressof(cmd_addr), "jpgdec-cmd", 0);
            if (buf_addr == 0 || cmd_addr == 0) {
                LogLine("   jpgdec: pin failed (buf=%#x cmd=%#x) - refusing to submit", buf_addr, cmd_addr);
                if (buf_addr != 0) { UnmapCmdBuffer(jfd, dst_handle); }
                if (cmd_addr != 0) { UnmapCmdBuffer(jfd, cmd_handle); }
                NvClose(jfd);
                VicStage("jd:pin_FAILED");
                return;
            }
            const u32 a_pic = buf_addr + PicOff, a_stat = buf_addr + StatOff;
            const u32 a_scan = buf_addr + ScanOff, a_out = buf_addr + OutOff;

            std::memset(g_vic_dst_buf, 0, OutOff);
            std::memcpy(g_vic_dst_buf + PicOff,  ctl::PictureInfo, sizeof(ctl::PictureInfo));
            std::memcpy(g_vic_dst_buf + ScanOff, ctl::ScanData,    sizeof(ctl::ScanData));
            std::memset(g_vic_dst_buf + OutOff, 0xAB, OutSize);   /* poison: any write is visible */
            armDCacheFlush(g_vic_dst_buf, OutOff + OutSize);

            auto *w = reinterpret_cast<u32 *>(g_vic_cmd_buf);
            u32 n = 0;
            auto m = [&](u32 method, u32 value) {
                w[n++] = vic::Host1xOpcodeIncr(vic::UCLASS_METHOD_OFFSET, 2);
                w[n++] = method >> 2;
                w[n++] = value;
            };
            w[n++] = vic::Host1xOpcodeSetClass(0, 0xC0, 0);
            m(0x200, 1);             /* operation type: decode        */
            m(0x708, a_pic  >> 8);   /* picture info                  */
            m(0x70C, a_stat >> 8);   /* status ("read info")          */
            m(0x710, a_scan >> 8);   /* entropy-coded scan            */
            m(0x714, a_out  >> 8);   /* output surface                */
            m(0x300, 0x100);         /* EXECUTE, awaken               */
            n = AppendIncrSyncpt(w, n, syncpt, true);
            armDCacheFlush(g_vic_cmd_buf, VicCmdSize);
            LogLine("   jpgdec: syncpt=%u pic=%#x stat=%#x scan=%#x (%zu B) out=%#x, %u words",
                    syncpt, a_pic, a_stat, a_scan, sizeof(ctl::ScanData), a_out, n);

            alignas(8) u8 sb[16 + 12 + 20 + 4] = {};
            u32 off = 0;
            auto put = [&](u32 v) { std::memcpy(sb + off, std::addressof(v), 4); off += 4; };
            put(1); put(0); put(1); put(1);
            put(cmd_handle); put(0); put(n);
            put(syncpt); put(1); put(0); put(0); put(0);
            const u32 fence_off = off; put(0);
            const u32 sz = off;
            const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;

            /* M77: the clock, established with the channel already open and
             * everything else prepared, then read once more with nothing but
             * a timestamp between that read and the submit. */
            LogMark("jd:clock");
            const u32 ensured_hz = ClockEnsure(PcvModule_NVJPG, "jpgdec");
            /* the breadcrumb goes BEFORE the final read: it is an SD flush,
             * and nothing that slow may sit between the read and the submit */
            LogMark("jd:submit");
            u32 jpg_hz = 0;
            const bool readable = ClockRateOf(PcvModule_NVJPG, std::addressof(jpg_hz));
            const u64 t_read = armTicksToNs(armGetSystemTick());
            if (ensured_hz == 0 || !readable || jpg_hz == 0) {
                /* Nothing has been submitted, so closing is safe. */
                LogLine("   jpgdec: NOT submitting - ClockEnsure=%u Hz, final read %s %u Hz. An engine that",
                        ensured_hz, readable ? "=" : "UNREADABLE", jpg_hz);
                LogLine("   cannot run is what wedged M74. The clk-ensure lines above are this run's result.");
                UnmapCmdBuffer(jfd, dst_handle);
                UnmapCmdBuffer(jfd, cmd_handle);
                NvClose(jfd);
                VicStage("jd:no_clock");
                return;
            }

            u32 fence_val = 0; nverr = 0;
            const auto rc = NvIoctl(jfd, req, sb, sz, std::addressof(nverr));
            const u64 t_submit = armTicksToNs(armGetSystemTick());
            std::memcpy(std::addressof(fence_val), sb + fence_off, 4);
            LogMark("jd:submitted");

            bool done = false;
            u32 seen = 0;
            const u64 t0 = armTicksToNs(armGetSystemTick());
            if (R_SUCCEEDED(rc) && nverr == 0) {
                const u32 cfd = CtrlFd();
                if (cfd != 0) {
                    struct { u32 id; u32 thresh; u32 timeout; } a = { syncpt, fence_val, 300 };
                    u32 we = 0;
                    NvIoctl(cfd, NvHostIocCtrlSyncptWait, std::addressof(a), sizeof(a), std::addressof(we));
                    struct { u32 id; u32 value; } r = { syncpt, 0 };
                    for (u32 spin = 0; spin < 400 && !done; ++spin) {
                        u32 e2 = 0; r.value = 0;
                        NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                        seen = r.value;
                        done = (seen >= fence_val);
                        if (!done) { os::SleepThread(TimeSpan::FromMicroSeconds(200)); }
                    }
                }
            }
            const u64 us = (armTicksToNs(armGetSystemTick()) - t0) / 1000;
            armDCacheFlush(g_vic_dst_buf, OutOff + OutSize);

            struct Status { u32 used_bytes, mcu_x, mcu_y, reserved, result, pad[3]; };
            static_assert(sizeof(Status) == 0x20);
            Status st;
            std::memcpy(std::addressof(st), g_vic_dst_buf + StatOff, sizeof(st));

            u32 written = 0;
            for (u32 i = 0; i < OutSize; ++i) { if (g_vic_dst_buf[OutOff + i] != 0xAB) { ++written; } }
            u32 after_hz = 0;
            const bool after_ok = ClockRateOf(PcvModule_NVJPG, std::addressof(after_hz));
            LogLine("   jpgdec: submit rc=0x%x nverr=%u fence %u/%u %s after %llu us | NVJPG %u Hz read %llu us before submit returned, %u Hz%s after"
                    " | status used=%u mcu=%ux%u result=%u | %u/%u output bytes written",
                    rc, nverr, seen, fence_val, done ? "REACHED" : "STALLED",
                    static_cast<unsigned long long>(us), jpg_hz,
                    static_cast<unsigned long long>((t_submit - t_read) / 1000), after_hz, after_ok ? "" : " (unreadable)",
                    st.used_bytes, st.mcu_x, st.mcu_y, st.result, written, OutSize);

            if (done) {
                /* compare 8x8 block means with what libjpeg decodes on the PC */
                u32 worst = 0, worst_block = 0;
                for (u32 by = 0; by < ctl::Height / 8; ++by) {
                    for (u32 bx = 0; bx < ctl::Width / 8; ++bx) {
                        for (u32 ch = 0; ch < 3; ++ch) {
                            u32 sum = 0;
                            for (u32 y = by * 8; y < by * 8 + 8; ++y) {
                                for (u32 x = bx * 8; x < bx * 8 + 8; ++x) {
                                    sum += g_vic_dst_buf[OutOff + y * ctl::Pitch + x * 4 + ch];
                                }
                            }
                            const u32 mean = (sum + 32) / 64;
                            const u32 idx = (by * (ctl::Width / 8) + bx) * 3 + ch;
                            const u32 want = ctl::ExpectedBlockMeans[idx];
                            const u32 d = mean > want ? mean - want : want - mean;
                            if (d > worst) { worst = d; worst_block = idx / 3; }
                        }
                    }
                }
                const u8 *p0 = g_vic_dst_buf + OutOff;
                LogLine("   jpgdec: px(0,0)=%02x %02x %02x %02x  px(63,0)=%02x %02x %02x %02x  px(0,63)=%02x %02x %02x %02x",
                        p0[0], p0[1], p0[2], p0[3],
                        p0[63 * 4], p0[63 * 4 + 1], p0[63 * 4 + 2], p0[63 * 4 + 3],
                        p0[63 * ctl::Pitch], p0[63 * ctl::Pitch + 1], p0[63 * ctl::Pitch + 2], p0[63 * ctl::Pitch + 3]);
                LogLine("   jpgdec: worst 8x8 block-mean deviation %u (block %u)  ->  %s", worst, worst_block,
                        worst <= 6 ? "*** NVJPG RAN AND DECODED CORRECTLY - this process can drive a non-VIC engine ***"
                                   : "engine ran, output differs - check nvjpg-dec.rgba on the PC");

                /* raw surface to SD for tools/nvjpg_dec_control.py check. M78:
                 * staged through cached memory and verified - see
                 * WriteSdVerified for what M77 Run C's file actually held. */
                static_assert(OutSize <= 0x10000);
                u32 fnv = 0;
                WriteEngineOutputToSd("sdmc:/nvjpg-dec.rgba", g_vic_dst_buf + OutOff, OutSize, std::addressof(fnv));
                UnmapCmdBuffer(jfd, dst_handle);
                UnmapCmdBuffer(jfd, cmd_handle);
                NvClose(jfd);
                VicStage(worst <= 6 ? "jd:MATCH" : "jd:ran_mismatch");
            } else if (!(R_SUCCEEDED(rc) && nverr == 0)) {
                /* nvservices refused the submit: nothing reached the engine,
                 * so there is no stuck job and teardown is safe. */
                LogLine("   jpgdec: submit REJECTED (rc=0x%x nverr=%u) - nothing reached the engine", rc, nverr);
                UnmapCmdBuffer(jfd, dst_handle);
                UnmapCmdBuffer(jfd, cmd_handle);
                NvClose(jfd);
                VicStage("jd:submit_rejected");
            } else {
                g_engine_wedged = true;
                LogLine("   jpgdec: STALLED with NVJPG clocked at %u Hz. Leaving the channel OPEN on purpose", jpg_hz);
                LogLine("   (M74: tearing down a channel with a stuck job took the compositor with it).");
                LogLine("   No further engine work this boot. Reboot the console when convenient.");
                ClockSurvey("jpgdec-stall");
                VicStage("jd:STALLED_left_open");
            }
        }

        /* ---- M80: grc's own IDR job, submitted from our channel -----------
         *
         * M79 Run E read both halves of a working NVENC job out of grc: an
         * IDR setup (pic_type 3, frame_num 0) and the command buffer that
         * submits it. This replays that job with our own buffers. The setup
         * holds no addresses, so grc's bytes go in verbatim (nvenc_grc_idr.h,
         * generated by tools/nvenc_replay.py); the method sequence is grc's,
         * word for word, down to the THI register 0x0B write after SETCL and
         * SET_CONTROL_PARAMS = 0x12001103 (H.264, FORCE_OUT_PIC, GPTIMER_ON,
         * RCMODE 18). M71 sent none of those, bound none of IO_RC_PROCESS or
         * the ME prediction buffers, and ran a hand-built setup that differed
         * from grc's in a dozen fields. For an IDR frame grc binds twelve
         * methods; the ME and reference inputs appear only on its P frames.
         *
         * Buffers mirror grc's (sizes from its IOVA spacing and the setup's
         * own size fields), in one cached nvmap arena flushed around the job.
         * The input is 32-row luma stripes (32 + 8k) on neutral chroma: a
         * 32-row band is one contiguous range in pitch-linear and in grc's
         * 32-row block-linear input alike, so it needs no swizzle, and the PC
         * can check the decoded picture band by band.
         *
         * Completion is judged by the status buffer, not the fence alone: our
         * channel shares syncpoint 14 with grc's (as ours shares 12 with the
         * compositor on the VIC), so a grc job can advance it. The job carries
         * a unique picture index and counts as ours only when the engine has
         * written that index back. */
        constexpr u32 NvgrcPictureIndex = 0x4D383000u;   /* "M80\0", + variant */

        /* ---- M81: three variants of the same job --------------------------
         *
         * Run F encoded correctly (the decode matched the input, band for band)
         * and the engine still reported error_status = 2, a 2-bit field NVIDIA's
         * header documents only as "report error if any". It was written by the
         * engine, not left over: the status block was poisoned and every byte
         * of it came back rewritten. Each variant below changes one thing, so
         * the flag can be pinned to a cause rather than guessed at:
         *   a  Run F's job exactly                   - is the 2 reproducible?
         *   b  the same job, input that costs bits   - Run F's flat stripes
         *      took 516 B against a 5 Mbps / 30 fps budget and the rate control
         *      fell to QP 8; if the flag is rate control noting that, a frame
         *      near its budget clears it
         *   c  RCMODE 0 (constant QP) in SET_CONTROL_PARAMS, flat stripes
         *   d  grc's job with the setup's rc hrd_type 1 -> 0, flat stripes:
         *      rate control on, HRD verification off. The header says
         *      picture-level RC "will also perform HRD verification", and grc's
         *      VCL HRD (5 Mbit CPB at 5 Mbps) is the only part of the job that
         *      passes a verdict beyond "ran"
         *   e  grc's job with the setup's two_pass_rc 1 -> 0 ("1: first pass of
         *      2 pass rc"), flat stripes
         * All five are IDR frames with fresh RC and history buffers, so each
         * is an independent first frame. d and e are the only ones that change
         * grc's setup, so they go last: M68-M71's hand-built setups stalled,
         * and a stall ends engine work for the boot. */
        constexpr u32 SetupRc = __builtin_offsetof(nvenc_h264_drv_pic_setup_s, rate_control);
        constexpr u32 SetupRcHrdType = SetupRc + __builtin_offsetof(nvenc_h264_rc_s, hrd_type);
        constexpr u32 SetupRcTwoPass = SetupRc + __builtin_offsetof(nvenc_h264_rc_s, two_pass_rc);
        static_assert(SetupRcHrdType == 0x70 && SetupRcTwoPass == 0xBA, "nvsetup-dump reads these offsets");
        static_assert(nvenc_grc_idr::Setup[SetupRcHrdType] == 1 && nvenc_grc_idr::Setup[SetupRcTwoPass] == 1,
                      "grc's IDR setup has VCL HRD and two_pass_rc 1");
        struct NvgrcVariant { char tag; u32 control; bool noise; u32 patch_off; u8 patch_val; const char *what; };
        constexpr NvgrcVariant NvgrcVariants[] = {
            { 'a', 0x12001103u, false, 0, 0, "grc's job, flat stripes (Run F)" },
            { 'b', 0x12001103u, true,  0, 0, "grc's job, stripes + balanced noise" },
            { 'c', 0x00001103u, false, 0, 0, "RCMODE 0 (constant QP), flat stripes" },
            { 'd', 0x12001103u, false, SetupRcHrdType, 0, "grc's job, setup rc hrd_type 0 (no HRD), flat stripes" },
            { 'e', 0x12001103u, false, SetupRcTwoPass, 0, "grc's job, setup two_pass_rc 0, flat stripes" },
        };

        void TryNvencGrcReplay(u32 nvmap_fd, u32 cmd_handle) {
            namespace idr = nvenc_grc_idr;
            VicStage("ng:1");
            LogLine("   ---- NVENC: REPLAY OF GRC'S IDR JOB (M81: five variants) ----");
            if (g_engine_wedged) { LogLine("   an earlier engine job never completed - not submitting"); return; }
            ON_SCOPE_EXIT { ClockWatchStop(); };

            constexpr u32 LumaAlloc = idr::Width * ((idr::Height + 31) / 32 * 32);        /* 1280 x 736 */
            constexpr u32 ChromaAlloc = idr::Width * ((idr::Height / 2 + 31) / 32 * 32);  /* 1280 x 368 */
            constexpr u32 OffSetup  = 0x000000;
            constexpr u32 OffStatus = 0x003000;
            constexpr u32 OffRc     = OffStatus + 0x20000;
            constexpr u32 OffBits   = OffRc + 0x20000;      constexpr u32 BitsSize = 0x160000;
            constexpr u32 OffHist   = OffBits + BitsSize;   constexpr u32 HistSize = 0x0C0000;
            constexpr u32 OffCur    = OffHist + HistSize;
            constexpr u32 OffCurUV  = OffCur + LumaAlloc;
            constexpr u32 RefSize   = 0x160000;
            constexpr u32 OffRefOut = (OffCurUV + ChromaAlloc + 0xFFF) & ~0xFFFu;
            constexpr u32 ArenaSize = OffRefOut + RefSize;
            constexpr u32 ArenaOff  = 0x10000;             /* past TryGrcScan's 64 KB scratch */
            constexpr u32 ReconY    = idr::Width * idr::Height;
            constexpr u32 BandBytes = idr::Width * 32;
            static_assert(sizeof(idr::Setup) <= OffStatus - OffSetup);
            static_assert(ArenaOff + ArenaSize <= FbBlockRowStage, "the arena must stay clear of the stage buffers");
            static_assert(ReconY + idr::Width * idr::Height / 2 <= RefSize);
            static_assert(HistSize >= 706560 && BitsSize >= 1382400, "grc's setup names these sizes");
            static_assert(BandBytes % 2 == 0);
            if (g_ind_buf == nullptr || g_ind_size < FbBlockRowStage + 2 * ((ReconY + 0xFFF) & ~0xFFFu)) {
                LogLine("   nvgrc: heap too small (capture region %zu KB) - not running", g_ind_size / 1024);
                return;
            }
            u8 *const a = g_ind_buf + ArenaOff;
            std::memset(a, 0, ArenaSize);

            u32 ah = 0, aid = 0;
            if (R_FAILED(NvmapOwn(nvmap_fd, a, ArenaSize, 0, std::addressof(ah), std::addressof(aid), true))) {
                LogLine("   nvgrc: nvmap of the %u KB arena failed - not running", ArenaSize / 1024);
                VicStage("ng:nvmap_FAILED");
                return;
            }

            u32 efd = 0, nverr = 0;
            if (R_FAILED(NvOpen("/dev/nvhost-msenc", std::addressof(efd), std::addressof(nverr))) || nverr != 0) {
                LogLine("   nvgrc: /dev/nvhost-msenc open FAILED nverr=%u", nverr);
                VicStage("ng:open_FAILED");
                return;
            }
            u32 syncpt = 0;
            {
                struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
                nverr = 0;
                NvIoctl(efd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
                syncpt = gs.syncpt;
            }
            if (syncpt == 0 || syncpt == 12) {
                LogLine("   nvgrc: syncpt=%u - REFUSING", syncpt);
                NvClose(efd);
                VicStage("ng:bad_syncpt");
                return;
            }
            { struct { u32 fd; } sn = { nvmap_fd }; nverr = 0;
              NvIoctl(efd, NvHostIocChannelSetNvmapFd, std::addressof(sn), sizeof(sn), std::addressof(nverr)); }

            u32 base = 0, cmd_addr = 0;
            MapCmdBuffer(efd, ah, std::addressof(base), "nvgrc-arena", 0);
            MapCmdBuffer(efd, cmd_handle, std::addressof(cmd_addr), "nvgrc-cmd", 0);
            auto close_all = [&]() {
                if (base != 0) { UnmapCmdBuffer(efd, ah); }
                if (cmd_addr != 0) { UnmapCmdBuffer(efd, cmd_handle); }
                NvClose(efd);
            };
            if (base == 0 || cmd_addr == 0) {
                LogLine("   nvgrc: pin failed (arena=%#x cmd=%#x) - refusing to submit", base, cmd_addr);
                close_all();
                VicStage("ng:pin_FAILED");
                return;
            }
            LogLine("   nvgrc: syncpt=%u arena=%#x (%u KB) setup=%#x status=%#x bits=%#x cur=%#x/%#x ref out=%#x",
                    syncpt, base, ArenaSize / 1024, base + OffSetup, base + OffStatus, base + OffBits,
                    base + OffCur, base + OffCurUV, base + OffRefOut);

            u32 n_encoded = 0;
            for (u32 vi = 0; vi < sizeof(NvgrcVariants) / sizeof(NvgrcVariants[0]); ++vi) {
                const NvgrcVariant &v = NvgrcVariants[vi];
                const u32 pic_index = NvgrcPictureIndex + vi;
                LogLine("   nvgrc[%c]: %s, SET_CONTROL_PARAMS %#010x, picture index %#x%s", v.tag, v.what, v.control, pic_index,
                        v.patch_off != 0 ? ", setup patched" : "");

                /* fresh first frame: grc's setup, the input, zeroed RC/history/
                 * bitstream/reference, poisoned status */
                std::memset(a + OffStatus, 0, OffCur - OffStatus);
                std::memset(a + OffRefOut, 0, RefSize);
                std::memcpy(a + OffSetup, idr::Setup, sizeof(idr::Setup));
                if (v.patch_off != 0) {
                    LogLine("   nvgrc[%c]: setup byte %#x: %u -> %u", v.tag, v.patch_off, a[OffSetup + v.patch_off], v.patch_val);
                    a[OffSetup + v.patch_off] = v.patch_val;
                }
                u32 lcg = 0x4D383100u + vi;
                for (u32 k = 0; k < LumaAlloc / BandBytes; ++k) {
                    const s32 y = static_cast<s32>(32 + 8 * k > 235 ? 235 : 32 + 8 * k);
                    u8 *band = a + OffCur + k * BandBytes;
                    if (!v.noise) {
                        std::memset(band, y, BandBytes);
                        continue;
                    }
                    /* noise in [-24, 24], the second half of the band mirroring
                     * the first, so every 32-row band keeps its exact mean in
                     * any layout - the PC's band check still applies */
                    for (u32 i = 0; i < BandBytes / 2; ++i) {
                        lcg = lcg * 1664525u + 1013904223u;
                        const s32 d = static_cast<s32>((lcg >> 16) % 49u) - 24;
                        band[i] = static_cast<u8>(y + d);
                        band[BandBytes / 2 + i] = static_cast<u8>(y - d);
                    }
                }
                std::memset(a + OffCurUV, 128, ChromaAlloc);
                std::memset(a + OffStatus, 0xA5, sizeof(nvenc_pic_stat_s));
                armDCacheFlush(a, ArenaSize);

                /* grc's IDR command buffer; only the control word varies */
                auto *w = reinterpret_cast<u32 *>(g_vic_cmd_buf);
                u32 n = 0;
                auto m = [&](u32 method, u32 value) {
                    w[n++] = vic::Host1xOpcodeIncr(vic::UCLASS_METHOD_OFFSET, 2);
                    w[n++] = method >> 2;
                    w[n++] = value;
                };
                w[n++] = vic::Host1xOpcodeSetClass(0, 0x21, 0);
                w[n++] = vic::Host1xOpcodeIncr(0x0B, 1);
                w[n++] = 0;
                m(0x700, v.control);                      /* SET_CONTROL_PARAMS        */
                m(0x704, pic_index);                      /* SET_PICTURE_INDEX         */
                m(0x200, 1);                              /* SET_APPLICATION_ID: H.264 */
                m(0x710, (base + OffSetup)  >> 8);        /* SET_IN_DRV_PIC_SETUP      */
                m(0x718, (base + OffStatus) >> 8);        /* SET_OUT_ENC_STATUS        */
                m(0x724, (base + OffRc)     >> 8);        /* SET_IO_RC_PROCESS         */
                m(0x71C, (base + OffBits)   >> 8);        /* SET_OUT_BITSTREAM         */
                m(0x720, (base + OffHist)   >> 8);        /* SET_IOHISTORY             */
                m(0x734, (base + OffCur)    >> 8);        /* SET_IN_CUR_PIC            */
                m(0x740, (base + OffCurUV)  >> 8);        /* SET_IN_CUR_PIC_CHROMA_U   */
                m(0x730, (base + OffRefOut) >> 8);        /* SET_OUT_REF_PIC_LUMA      */
                /* grc binds IN_MEPRED_DATA, OUT_MEPRED_DATA and IN_REF_PIC0_LUMA on
                 * its P frames only; its IDR job (picture index 660, a multiple of
                 * its GOP of 15) goes straight from the reference output to EXECUTE */
                m(0x300, 0x100);                          /* EXECUTE                   */
                n = AppendIncrSyncpt(w, n, syncpt, true);
                armDCacheFlush(g_vic_cmd_buf, VicCmdSize);

                alignas(8) u8 sb[16 + 12 + 20 + 4] = {};
                u32 off = 0;
                auto put = [&](u32 x) { std::memcpy(sb + off, std::addressof(x), 4); off += 4; };
                put(1); put(0); put(1); put(1);
                put(cmd_handle); put(0); put(n);
                put(syncpt); put(1); put(0); put(0); put(0);
                const u32 fence_off = off; put(0);
                const u32 sz = off;
                const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;

                /* the clock, ensured and then read right before the submit */
                const u32 ensured_hz = ClockEnsure(PcvModule_NVENC, "nvgrc");
                LogMark("ng:submit");
                u32 enc_hz = 0;
                const bool readable = ClockRateOf(PcvModule_NVENC, std::addressof(enc_hz));
                const u64 t_read = armTicksToNs(armGetSystemTick());
                if (ensured_hz == 0 || !readable || enc_hz == 0) {
                    LogLine("   nvgrc[%c]: NOT submitting - ClockEnsure=%u Hz, final read %s %u Hz", v.tag, ensured_hz,
                            readable ? "=" : "UNREADABLE", enc_hz);
                    close_all();
                    VicStage("ng:no_clock");
                    return;
                }

                u32 fence_val = 0; nverr = 0;
                const auto rc = NvIoctl(efd, req, sb, sz, std::addressof(nverr));
                const u64 t_submit = armTicksToNs(armGetSystemTick());
                std::memcpy(std::addressof(fence_val), sb + fence_off, 4);
                const bool submitted = R_SUCCEEDED(rc) && nverr == 0;

                /* done = fence reached AND the engine wrote OUR picture index:
                 * our channel shares syncpoint 14 with grc's */
                bool fence_done = false, status_ours = false;
                u32 seen = 0;
                nvenc_pic_stat_s st = {};
                u64 t_status = 0;
                if (submitted) {
                    const u32 cfd = CtrlFd();
                    while (armTicksToNs(armGetSystemTick()) - t_submit < UINT64_C(1000000000) && !(fence_done && status_ours)) {
                        if (cfd != 0 && !fence_done) {
                            struct { u32 id; u32 value; } r = { syncpt, 0 };
                            u32 e2 = 0;
                            NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                            seen = r.value;
                            fence_done = (static_cast<s32>(seen - fence_val) >= 0);
                        }
                        armDCacheFlush(a + OffStatus, 0x1000);
                        std::memcpy(std::addressof(st), a + OffStatus, sizeof(st));
                        if (!status_ours && st.picture_index == pic_index) {
                            status_ours = true;
                            t_status = armTicksToNs(armGetSystemTick());
                        }
                        if (!(fence_done && status_ours)) { os::SleepThread(TimeSpan::FromMicroSeconds(250)); }
                    }
                }
                u32 after_hz = 0;
                static_cast<void>(ClockRateOf(PcvModule_NVENC, std::addressof(after_hz)));
                LogLine("   nvgrc[%c]: submit rc=0x%x nverr=%u fence %u/%u %s, status %s %llu us after submit | NVENC %u Hz read %llu us before submit returned, %u Hz after",
                        v.tag, rc, nverr, seen, fence_val, fence_done ? "REACHED" : "not reached",
                        status_ours ? "WRITTEN" : "NOT written",
                        static_cast<unsigned long long>(status_ours ? (t_status - t_submit) / 1000 : 0), enc_hz,
                        static_cast<unsigned long long>((t_submit - t_read) / 1000), after_hz);

                if (!submitted) {
                    LogLine("   nvgrc[%c]: submit REJECTED - nothing reached the engine", v.tag);
                    close_all();
                    VicStage("ng:submit_rejected");
                    return;
                }
                if (!status_ours) {
                    g_engine_wedged = true;
                    LogLine("   nvgrc[%c]: no status from our job after 1 s. Leaving the channel OPEN (M74: tearing down a", v.tag);
                    LogLine("   stuck channel took the compositor with it). No further engine work this boot.");
                    VicStage("ng:STALLED_left_open");
                    return;
                }

                armDCacheFlush(a, ArenaSize);
                std::memcpy(std::addressof(st), a + OffStatus, sizeof(st));
                LogLine("   nvgrc[%c]: status error_status=%u ucode_error_status=%#x total_bit_count=%u (%u B) pic_type=%u num_slices=%u avgQP=%u QP %u..%u hrdFullness=%d intra/inter MBs=%u/%u",
                        v.tag, st.error_status, st.ucode_error_status, st.total_bit_count, st.total_bit_count / 8,
                        st.pic_type, st.num_slices, st.avgQP, st.actual_min_qp_used, st.actual_max_qp_used,
                        st.hrdFullness, st.intra_mb_count, st.inter_mb_count);

                const u8 *bs = a + OffBits;
                u32 worst = 0;
                for (u32 t = 0; t < idr::Height / 16; ++t) {
                    u64 sum = 0;
                    const u8 *row = a + OffRefOut + t * idr::Width * 16;
                    for (u32 i = 0; i < idr::Width * 16; ++i) { sum += row[i]; }
                    const u32 mean = static_cast<u32>((sum + idr::Width * 8) / (idr::Width * 16));
                    const u32 want = 32 + 8 * (t / 2);
                    const u32 d = mean > want ? mean - want : want - mean;
                    if (d > worst) { worst = d; }
                }
                const bool encoded = st.total_bit_count != 0 && st.ucode_error_status == 0;
                if (encoded) { ++n_encoded; }
                LogLine("   nvgrc[%c]: bitstream starts %02x %02x %02x %02x %02x; reconstructed luma worst stripe deviation %u -> %s",
                        v.tag, bs[0], bs[1], bs[2], bs[3], bs[4], worst,
                        !encoded ? "NO OUTPUT" : (worst <= 8 ? "encoded, reconstruction matches the input" : "encoded, reconstruction differs"));

                u32 bits_len = st.total_bit_count / 8 + st.bitstream_start_pos + 16;
                if (st.last_valid_byte_offset + 1 > bits_len) { bits_len = st.last_valid_byte_offset + 1; }
                if (bits_len < 0x1000 || st.total_bit_count == 0) { bits_len = 0x10000; }
                if (bits_len > 0x100000) {
                    LogLine("   nvgrc[%c]: bitstream is %u B, saving only the first 1 MB (the stage buffer's limit)", v.tag, bits_len);
                    bits_len = 0x100000;
                }
                char path[48];
                std::snprintf(path, sizeof(path), "sdmc:/nvenc-%c-status.bin", v.tag);
                WriteEngineOutputToSd(path, a + OffStatus, 0x1000, nullptr);
                std::snprintf(path, sizeof(path), "sdmc:/nvenc-%c-bits.bin", v.tag);
                WriteEngineOutputToSd(path, bs, bits_len, nullptr);
                if (v.tag == 'a') {
                    WriteEngineOutputToSd("sdmc:/nvenc-a-recon-y.bin", a + OffRefOut, ReconY, nullptr);
                }
                /* the RC-process buffer went in zeroed; whatever is non-zero now
                 * is the rate control's state as the engine left it (HRD
                 * fullness among it, if error_status is an HRD verdict) */
                u32 rc_used = 0;
                for (u32 i = OffBits - OffRc; i > 0; --i) {
                    if (a[OffRc + i - 1] != 0) { rc_used = i; break; }
                }
                LogLine("   nvgrc[%c]: RC-process buffer: last non-zero byte at +%#x of %#x", v.tag, rc_used, OffBits - OffRc);
                if (rc_used != 0) {
                    std::snprintf(path, sizeof(path), "sdmc:/nvenc-%c-rc.bin", v.tag);
                    WriteEngineOutputToSd(path, a + OffRc, (rc_used + 0xFFF) & ~0xFFFu, nullptr);
                }
            }

            close_all();
            LogLine("   nvgrc: %u of %u variants encoded", n_encoded, static_cast<u32>(sizeof(NvgrcVariants) / sizeof(NvgrcVariants[0])));
            VicStage(n_encoded != 0 ? "ng:ENCODED" : "ng:engine_error");
        }

        /* ---- M82/M83: NVENC on real game frames ------------------------------
         *
         * The presented slot is read out of the game (the debug-SVC route, M56),
         * the VIC converts it to 1280x720 NV12 in GPU block-linear layout, and
         * NVENC encodes that as an IDR frame with grc's setup at constant QP
         * (RCMODE 0: M81 variant c showed the QP then comes from the setup's
         * I-frame QP, patched per encode, with no rate-control state).
         *
         * M83 fixes the two things M82 Run H measured:
         *   - LAYOUT. M82 wrote 32-row blocks (VIC OutBlkHeight 2, log2 GOBs, the
         *     same number as grc's NVENC block_height 2). NVENC read those bytes
         *     as 16-row blocks: Run H's decode matched the VIC's bytes read at
         *     h=1 at 47.9 dB (QP 16) and at h=2 at 9.5 dB, luma and chroma alike.
         *     So NVENC's block_height 2 means 16 rows, and the VIC writes
         *     OutBlkHeight 1. Planes round to 16 rows: luma 720, chroma 368 -
         *     grc's own chroma allocation was 368 rows, which already said so.
         *   - COLOUR. The VIC's matrix is now understood (tools/vic_csc.py: the
         *     law reproduces all 528 values Run H measured) and programmed with
         *     real BT.709 limited range, generated into vic_csc_bt709.h.
         *
         * One arena, past the three stage buffers, holds every NVENC surface
         * plus the NVENC pushbuffer, and is mapped into BOTH channels: the VIC
         * writes the picture into it and NVENC reads it from there. The NVENC
         * pushbuffer does not share the VIC's: the VIC's completion is judged
         * on syncpoint 12, which the compositor also advances, so overwriting
         * the VIC's pushbuffer with NVENC methods after a fence that fired early
         * could feed them to the VIC. */
        constexpr u32 NvfW = 1280, NvfH = 720;
        constexpr OutDesc NvfOut{ NvfW, NvfH, NvfW, vic::PIXFMT_Y8_U8V8_N420, vic::BLK_KIND_GENERIC_16Bx2, 1 };
        constexpr u32 NvfLuma = Nv12LumaBytes(NvfOut), NvfChroma = Nv12ChromaBytes(NvfOut);
        constexpr u32 NvfOffSetup  = 0x000000;
        constexpr u32 NvfOffStatus = 0x001000;
        constexpr u32 NvfOffRc     = 0x002000;
        constexpr u32 NvfOffCmd    = 0x006000;
        constexpr u32 NvfOffBits   = 0x010000;  constexpr u32 NvfBitsSize = 0x160000;
        constexpr u32 NvfOffHist   = NvfOffBits + NvfBitsSize;
        constexpr u32 NvfOffCur    = NvfOffHist + 0x0C0000;
        constexpr u32 NvfOffCurUV  = NvfOffCur + NvfLuma;
        constexpr u32 NvfOffRefOut = (NvfOffCurUV + NvfChroma + 0xFFF) & ~0xFFFu;
        constexpr u32 NvfArenaSize = NvfOffRefOut + 0x160000;
        constexpr size_t NvfArenaBase = FbBlockRowStage + 3 * StreamStageSize;   /* past both stream stages */
        /* v0.1.1b: the live capture may use the first stage (g_stage_buf, which
         * the live stream never touches) as the tail of a larger slot */
        constexpr size_t MaxSlotBytes = FbBlockRowStage + StreamStageSize;
        static_assert(NvfLuma == 1280 * 720 && NvfChroma == 1280 * 368, "16-row blocks: what NVENC reads");
        static_assert(NvfOffCurUV % 0x100 == 0 && NvfArenaBase % 0x1000 == 0);
        static_assert(sizeof(nvenc_grc_idr::Setup) <= NvfOffStatus && sizeof(nvenc_pic_stat_s) <= NvfOffRc - NvfOffStatus);
        constexpr u32 NvfPictureIndex = 0x4D383300u;   /* "M83\0" + n */
        constexpr u32 SetupRcQpI = SetupRc + __builtin_offsetof(nvenc_h264_rc_s, QP) + 2;   /* QP[P,B,I] */
        static_assert(SetupRcQpI == 0x73 && nvenc_grc_idr::Setup[SetupRcQpI] == 24, "grc's I-frame QP is 24");
        constexpr u32 SetupIdrPicId = __builtin_offsetof(nvenc_h264_drv_pic_setup_s, pic_control)
                                    + __builtin_offsetof(nvenc_h264_pic_control_s, idr_pic_id);
        static_assert(SetupIdrPicId == 0x180 && nvenc_grc_idr::Setup[SetupIdrPicId] == 0,
                      "tools/nvenc_replay.py reads idr_pic_id at 0x180; grc's setup_8 has 0");

        /* the production matrix: RGB -> BT.709 limited range (tools/vic_csc.py gen) */
        constexpr CscProbe NvfBt709 = { "bt709", 1, vic_csc::Shift, {
            { vic_csc::Bt709[0][0], vic_csc::Bt709[0][1], vic_csc::Bt709[0][2], vic_csc::Bt709[0][3] },
            { vic_csc::Bt709[1][0], vic_csc::Bt709[1][1], vic_csc::Bt709[1][2], vic_csc::Bt709[1][3] },
            { vic_csc::Bt709[2][0], vic_csc::Bt709[2][1], vic_csc::Bt709[2][2], vic_csc::Bt709[2][3] } } };
        /* the same for a B, G, R, A surface: its R and B land in each other's column */
        constexpr CscProbe NvfBt709Bgra = { "bt709-bgra", 1, vic_csc::Shift, {
            { vic_csc::Bt709[0][2], vic_csc::Bt709[0][1], vic_csc::Bt709[0][0], vic_csc::Bt709[0][3] },
            { vic_csc::Bt709[1][2], vic_csc::Bt709[1][1], vic_csc::Bt709[1][0], vic_csc::Bt709[1][3] },
            { vic_csc::Bt709[2][2], vic_csc::Bt709[2][1], vic_csc::Bt709[2][0], vic_csc::Bt709[2][3] } } };

        /* Handheld, MK8 renders 1280x720 into the top-left of the same
         * 1920x1080 surface (M36/M37). That corner is block-rows 0-5 (128 rows
         * each) and, in each, the first 80 of 120 GOB columns (1280 px x 4 B /
         * 64 B) - 655,360 contiguous bytes per block-row. Reading just those is
         * 3.9 MB instead of 8.8 MB, and the VIC samples only that rectangle. */
        constexpr u64 CornerBlockRowBytes = 80ull * 8192;
        constexpr u32 CornerBlockRows = 6;
        static_assert(CornerBlockRows * 128 >= NvfH && CornerBlockRowBytes * 120 / 80 == FbBlockRow);

        /* M90: everything size-dependent about an encode arena, so one set of
         * code drives 720p (the constants above, unchanged) and 1080p. */
        struct NvfLayout {
            u32 w, h;
            OutDesc out;                  /* what the VIC writes for NVENC */
            u32 luma, chroma;             /* plane bytes, 16-row blocks */
            u32 off_setup, off_status, off_rc, off_cmd, off_bits, bits_size, off_hist;
            u32 off_cur, off_cur_uv, off_ref_out, arena_size;
            u32 off_setup_p, off_ref_b, off_me_a, off_me_b, arena_size_p;   /* P frames */
            u32 off_cur2, off_cur2_uv, arena_size_pipe;                     /* M94: a second picture, for the pipeline */
            const u8 *idr_setup, *p_setup;
            const u8 *hdrs; u32 hdrs_len;
        };
        const NvfLayout &Layout720();     /* defined past the P-frame constants */

        struct NvfCtx {
            u8  *a;             /* arena, CPU view (cached) */
            u32 ah;             /* its nvmap handle */
            u32 efd, esyncpt;   /* msenc channel */
            u32 enc;            /* arena IOVA in the msenc channel */
            const NvfLayout *lay = nullptr;   /* M90: nullptr = Layout720() */
        };

        /* Where one job's setup and references live in the arena. The default
         * is the IDR job; a P job (M83 nvp) adds grc's three P-only bindings. */
        struct NvfJob {
            u32 setup  = NvfOffSetup;
            u32 ref_out = NvfOffRefOut;
            u32 ref_in = 0;           /* 0: IDR - no ME or reference inputs */
            u32 me_in = 0, me_out = 0;
            u32 cur = 0, cur_uv = 0;  /* M94: 0 = the layout's picture */
        };

        constinit bool g_nvf_last_fence_done = false, g_nvf_last_ours = false;
        constinit u32  g_nvf_last_fence = 0, g_nvf_last_pic = 0;

        /* One job, grc's shape, RCMODE 0. Returns 0 done, 1 rejected, 2 no
         * status within 1 s (the caller treats that as a stall). */
        /* M94: submit only. 0 submitted (fence and start time out), 1 rejected. */
        int NvfSubmit(const NvfCtx &x, u32 pic_index, const NvfJob &j, u32 *out_fence, u64 *out_t0) {
            u8 *const a = x.a;
            const NvfLayout &L = x.lay != nullptr ? *x.lay : Layout720();
            /* poison only the picture index: it is what says "our job wrote this" */
            const u32 poison = 0xA5A5A5A5u;
            std::memcpy(a + L.off_status, std::addressof(poison), 4);
            armDCacheFlush(a + L.off_status, 0x40);

            auto *w = reinterpret_cast<u32 *>(a + L.off_cmd);
            u32 n = 0;
            auto m = [&](u32 method, u32 value) {
                w[n++] = vic::Host1xOpcodeIncr(vic::UCLASS_METHOD_OFFSET, 2);
                w[n++] = method >> 2;
                w[n++] = value;
            };
            w[n++] = vic::Host1xOpcodeSetClass(0, 0x21, 0);
            w[n++] = vic::Host1xOpcodeIncr(0x0B, 1);
            w[n++] = 0;
            m(0x700, 0x00001103u);                    /* SET_CONTROL_PARAMS: H.264, RCMODE 0 */
            m(0x704, pic_index);                      /* SET_PICTURE_INDEX         */
            m(0x200, 1);                              /* SET_APPLICATION_ID: H.264 */
            m(0x710, (x.enc + j.setup)      >> 8);    /* SET_IN_DRV_PIC_SETUP      */
            m(0x718, (x.enc + L.off_status) >> 8);    /* SET_OUT_ENC_STATUS        */
            m(0x724, (x.enc + L.off_rc)     >> 8);    /* SET_IO_RC_PROCESS         */
            m(0x71C, (x.enc + L.off_bits)   >> 8);    /* SET_OUT_BITSTREAM         */
            m(0x720, (x.enc + L.off_hist)   >> 8);    /* SET_IOHISTORY             */
            m(0x734, (x.enc + (j.cur    != 0 ? j.cur    : L.off_cur))    >> 8);   /* SET_IN_CUR_PIC          */
            m(0x740, (x.enc + (j.cur_uv != 0 ? j.cur_uv : L.off_cur_uv)) >> 8);   /* SET_IN_CUR_PIC_CHROMA_U */
            m(0x730, (x.enc + j.ref_out)    >> 8);    /* SET_OUT_REF_PIC_LUMA      */
            if (j.ref_in != 0) {
                /* grc's P job, in grc's order (Run E / Run G CMDBUF blocks) */
                m(0x738, (x.enc + j.me_in)  >> 8);    /* SET_IN_MEPRED_DATA        */
                m(0x73C, (x.enc + j.me_out) >> 8);    /* SET_OUT_MEPRED_DATA       */
                m(0x400, (x.enc + j.ref_in) >> 8);    /* SET_IN_REF_PIC0_LUMA      */
            }
            m(0x300, 0x100);                          /* EXECUTE                   */
            n = AppendIncrSyncpt(w, n, x.esyncpt, true);
            armDCacheFlush(w, 0x1000);

            alignas(8) u8 sb[16 + 12 + 20 + 4] = {};
            u32 off = 0;
            auto put = [&](u32 v) { std::memcpy(sb + off, std::addressof(v), 4); off += 4; };
            put(1); put(0); put(1); put(1);
            put(x.ah); put(L.off_cmd); put(n);
            put(x.esyncpt); put(1); put(0); put(0); put(0);
            const u32 fence_off = off; put(0);
            const u32 sz = off;
            const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;

            const u64 t0 = armTicksToNs(armGetSystemTick());
            u32 nverr = 0, fence_val = 0;
            const auto rc = NvIoctl(x.efd, req, sb, sz, std::addressof(nverr));
            std::memcpy(std::addressof(fence_val), sb + fence_off, 4);
            if (R_FAILED(rc) || nverr != 0) { return 1; }
            *out_fence = fence_val;
            *out_t0 = t0;
            return 0;
        }

        /* Wait for a submitted job: 0 done, 2 still incomplete after 1 s.
         * Check completion before the deadline: a descheduled waiter can wake
         * after the deadline even though NVENC completed while it slept. */
        int NvfWaitDone(const NvfCtx &x, u32 pic_index, u32 fence_val, u64 t0, nvenc_pic_stat_s *st, u64 *enc_ns) {
            u8 *const a = x.a;
            const NvfLayout &L = x.lay != nullptr ? *x.lay : Layout720();
            const u64 w0 = armTicksToNs(armGetSystemTick());
            const u32 cfd = CtrlFd();
            bool fence_done = false, ours = false;
            auto sample_completion = [&]() {
                if (cfd != 0 && !fence_done) {
                    struct { u32 id; u32 value; } r = { x.esyncpt, 0 };
                    u32 e2 = 0;
                    const Result rc = NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
                    if (R_SUCCEEDED(rc) && e2 == 0) {
                        fence_done = (static_cast<s32>(r.value - fence_val) >= 0);
                    }
                }
                armDCacheFlush(a + L.off_status, 0x80);
                std::memcpy(st, a + L.off_status, sizeof(*st));
                ours = (st->picture_index == pic_index);
            };
            for (;;) {
                sample_completion();
                if (fence_done && ours) { break; }
                if (armTicksToNs(armGetSystemTick()) - w0 >= UINT64_C(1000000000)) {
                    /* The thread may also be descheduled between the fence
                     * read and the status read. Refresh both at the timeout
                     * boundary instead of declaring a stale read a stall. */
                    sample_completion();
                    break;
                }
                os::SleepThread(TimeSpan::FromMicroSeconds(50));
            }
            *enc_ns = armTicksToNs(armGetSystemTick()) - t0;
            /* M91: which half failed - the engine's syncpoint or its status write */
            g_nvf_last_fence_done = fence_done;
            g_nvf_last_ours = ours;
            g_nvf_last_fence = fence_val;
            g_nvf_last_pic = st->picture_index;
            return (fence_done && ours) ? 0 : 2;
        }

        /* M95: has a submitted job finished? One syncpoint read, one status look,
         * no waiting - for use inside another wait. */
        bool NvfPollDone(const NvfCtx &x, u32 pic_index, u32 fence_val) {
            const u32 cfd = CtrlFd();
            if (cfd == 0) { return false; }
            struct { u32 id; u32 value; } r = { x.esyncpt, 0 };
            u32 e2 = 0;
            NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e2));
            if (static_cast<s32>(r.value - fence_val) < 0) { return false; }
            const NvfLayout &L = x.lay != nullptr ? *x.lay : Layout720();
            armDCacheFlush(x.a + L.off_status, 0x80);
            u32 pi = 0;
            std::memcpy(std::addressof(pi), x.a + L.off_status, 4);
            return pi == pic_index;
        }

        int NvfEncode(const NvfCtx &x, u32 pic_index, nvenc_pic_stat_s *st, u64 *enc_ns, const NvfJob &j = NvfJob{}) {
            u32 fence = 0;
            u64 t0 = 0;
            if (NvfSubmit(x, pic_index, j, std::addressof(fence), std::addressof(t0)) != 0) { *enc_ns = 0; return 1; }
            return NvfWaitDone(x, pic_index, fence, t0, st, enc_ns);
        }

        /* v0.7.8: a 4-byte pixel's offset in any block-linear RGBA surface -
         * GOBs of 64 bytes x 8 rows (512 B), 2^bh_log2 GOBs to a block. MK8's
         * 1920-px stride with 16-GOB blocks was the only layout the size check
         * knew (Xenoblade Chronicles X back in handheld kept streaming 1080p). */
        constexpr u64 BlOffset(u32 x, u32 y, u32 stride_px, u32 bh_log2) {
            const u32 xb = x * 4;
            const u32 block_rows = 8u << bh_log2, block_bytes = 512u << bh_log2;
            const u64 gobs_x = (static_cast<u64>(stride_px) * 4 + 63) / 64;
            return static_cast<u64>(y / block_rows) * gobs_x * block_bytes + static_cast<u64>(xb / 64) * block_bytes
                 + ((y % block_rows) / 8) * 512 + ((xb % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((xb % 32) / 16) * 32 + (y % 2) * 16 + (xb % 16);
        }
        /* the MK8 formula it replaces, at the probe's corners */
        constexpr u64 Mk8Offset(u32 x, u32 y) {
            const u32 xb = x * 4;
            return (y / 128) * 120 * 8192 + (xb / 64) * 8192 + ((y % 128) / 8) * 512
                 + ((xb % 64) / 32) * 256 + ((y % 8) / 2) * 64 + ((xb % 32) / 16) * 32 + (y % 2) * 16 + (xb % 16);
        }
        static_assert(BlOffset(1300, 10, 1920, 4) == Mk8Offset(1300, 10) && BlOffset(1900, 1070, 1920, 4) == Mk8Offset(1900, 1070) &&
                      BlOffset(10, 740, 1920, 4) == Mk8Offset(10, 740) && BlOffset(1279, 719, 1920, 4) == Mk8Offset(1279, 719));

        /* All zero outside the top-left 1280x720 means handheld content. */
        bool SlotContentIs720(const u8 *slot, u32 *out_samples, u32 stride_px, u32 bh_log2) {
            auto px = [&](u32 x, u32 y) -> const u8 * { return slot + BlOffset(x, y, stride_px, bh_log2); };
            u32 n = 0;
            bool zero = true;
            for (u32 y = 10; y < 1080; y += 100) {
                for (u32 x = 1300; x < 1920; x += 100) { const u8 *p = px(x, y); zero &= (p[0] | p[1] | p[2]) == 0; ++n; }
            }
            for (u32 y = 740; y < 1080; y += 50) {
                for (u32 x = 10; x < 1280; x += 150) { const u8 *p = px(x, y); zero &= (p[0] | p[1] | p[2]) == 0; ++n; }
            }
            *out_samples = n;
            return zero;
        }

        /* v0.7.3: what a 1080p slot holds, for the 720p/1080p decision. Smash
         * drawing 720p into the corner after docked mode leaves the docked
         * picture around it - not black, so "all black outside" kept the
         * stream at 1080p with the old frame framing the new one. So also:
         * a hash of the same 140 points outside the corner and of 64 inside,
         * compared from one check to the next - a 720p picture changes inside
         * only. */
        using ContentProbe = sft::sizevote::Probe;   /* size_vote.hpp */

        /* v0.7.3: what the last size check decided, for the session it
         * restarts: its first frame cannot tell a 720p picture framed by an
         * old docked one from a 1080p picture (pid, buffer set, 1 = 720p) */
        struct SizeHint { u64 pid; u32 gen; s32 corner; };
        constinit SizeHint g_size_hint = { 0, 0, -1 };

        ContentProbe ProbeContent(::ams::svc::Handle dbg, u64 base, u32 stride_px, u32 bh_log2) {
            auto off = [&](u32 x, u32 y) -> u64 { return BlOffset(x, y, stride_px, bh_log2); };
            ContentProbe r = { true, true, true, true, 2166136261u, 2166136261u };
            u32 first_out = 0; bool have_out = false;
            alignas(8) u8 px[8];
            auto sample = [&](u32 x, u32 y, u32 *h, bool outside) {
                if (!r.ok) { return; }
                if (!DbgRead(dbg, px, base + off(x, y), 4)) { r.ok = false; return; }
                if ((px[0] | px[1] | px[2]) != 0) { (outside ? r.outside_black : r.inside_black) = false; }
                if (outside) {
                    const u32 c = px[0] | static_cast<u32>(px[1]) << 8 | static_cast<u32>(px[2]) << 16;
                    if (!have_out) { first_out = c; have_out = true; } else if (c != first_out) { r.outside_flat = false; }
                }
                for (u32 i = 0; i < 3; ++i) { *h = (*h ^ px[i]) * 16777619u; }
            };
            for (u32 y = 10; y < 1080; y += 100) { for (u32 x = 1300; x < 1920; x += 100) { sample(x, y, std::addressof(r.outside_hash), true); } }
            for (u32 y = 740; y < 1080; y += 50) { for (u32 x = 10; x < 1280; x += 150) { sample(x, y, std::addressof(r.outside_hash), true); } }
            for (u32 y = 30; y < 720; y += 90) { for (u32 x = 40; x < 1280; x += 160) { sample(x, y, std::addressof(r.inside_hash), false); } }
            return r;
        }

        /* The 720p/1080p check both live streams run (v0.7.1-v0.7.6 rules, see
         * the H.264 stream). v0.7.8: on a clock - every 250 ms, not every 15
         * frames: Xenoblade Chronicles X runs at 30 fps, so 8 checks took 4 s
         * and the player left before the stream switched - and the game's own
         * crop going from 1920x1080 to 1280x720 or less switches to 720p at the
         * next check (it reported 1280x720 the moment it was back in handheld).
         * Smash keeps 1280x720 even fake-docked, so only the change counts.
         * v0.7.9: a game whose crop has ever been 1920x1080 is believed
         * outright - XCX back in handheld (crop 1280x720) still draws outside
         * the corner, and the content vote took it back to 1080p after 4 s
         * (masagrator). Only games that never showed a whole 1920x1080 crop
         * (Smash) are judged by their pixels.
         * And each check compares a slot with that slot's last probe: after
         * docked mode every slot holds a different old docked frame around the
         * corner, so slot-to-slot it looked like moving content and the 720p
         * stream went straight back to 1080p (Run v078-1, MK8). Every 15
         * frames had only worked because 15 is a multiple of 3 slots. */
        /* v0.7.18: "an unchanging old picture outside the corner" is how a game
         * that keeps its 1920x1080 buffers looks back in handheld (Mario Kart 8),
         * but a still background there looks the same: Project Diva Mega Mix
         * flipped 1080p -> 720p -> 1080p every 3-10 s in play (#43, ten restarts
         * a minute). A stale switch undone by movement out there within 30 s
         * marks the signal unreliable for that game until it exits; black
         * outside the corner and the game's own crop still count. */
        constinit u64 g_stale_switch_pid = 0, g_stale_switch_ns = 0;
        constinit u64 g_stale_unreliable_pid = 0;
        /* v0.7.19: and for the game itself (its program id) for the rest of the
         * boot - Diva learned it again after every restart of the game (#43) */
        constinit u64 g_stale_unreliable_tid = 0;

        struct SizeCheck {
            bool started_corner = false;
            u32 small_streak = 0, big_streak = 0, stale_streak = 0;
            u32 crop_small_streak = 0;      /* v0.7.15: checks in a row with a crop inside 1280x720 */
            u32 crop_720_streak = 0;        /* v0.7.15: ... of exactly 1280x720 */
            bool was_full = false;          /* v0.7.15: a 1920x1080 crop this session */
            sft::sizevote::Reader reader;   /* each slot against its own last check */
            u32 still_streak = 0;           /* v0.7.27 (#114): a picture came up outside the corner and stands still */
            u64 next_ns = 0;

            static bool CropFull(u32 crop) { return (crop >> 16) >= 1920 && (crop & 0xFFFF) >= 1080; }
            static bool CropSmall(u32 crop) { return crop != 0 && (crop >> 16) <= 1280 && (crop & 0xFFFF) <= 720; }
            /* v0.7.15: wider or taller than the handheld corner - not a 720p picture */
            static bool CropBig(u32 crop) { return crop != 0 && ((crop >> 16) > 1280 || (crop & 0xFFFF) > 720); }

            explicit SizeCheck(bool corner) : started_corner(corner),
                was_full(CropFull(g_queue_crop_wh.load(std::memory_order_relaxed))), reader(corner),
                next_ns(armTicksToNs(armGetSystemTick()) + UINT64_C(250000000)) {}

            /* nullptr, or why the stream restarts at the other size (g_size_hint set) */
            const char *Step(::ams::svc::Handle dbg, u64 addr, s32 slot, u32 stride_px, u32 bh_log2) {
                const u64 now = armTicksToNs(armGetSystemTick());
                if (now < next_ns) { return nullptr; }
                next_ns = now + UINT64_C(250000000);
                /* v0.7.16: a crop in the middle (Kingdom Hearts zooming in) says nothing about the mode */
                const u32 crop = g_queue_crop_origin0.load(std::memory_order_relaxed) ? g_queue_crop_wh.load(std::memory_order_relaxed) : 0;
                const bool crop_full = CropFull(crop);
                /* v0.7.15: a dynamic resolution dips into 1280x720 for a moment
                 * docked too (Super Mario Galaxy): 720p once the crop is
                 * exactly 1280x720 for 0.5 s (a game back in handheld says so
                 * at once - XCX), or anything inside it for 2 s. The dip itself
                 * is drawn right meanwhile (CropDynamic). */
                was_full = was_full || crop_full;
                crop_small_streak = CropSmall(crop) ? crop_small_streak + 1 : 0;
                crop_720_streak = crop == (1280u << 16 | 720u) ? crop_720_streak + 1 : 0;
                const bool small_now = crop_720_streak >= 2 || crop_small_streak >= 8;
                if (!started_corner && was_full && small_now) { return Switch(true, "the game switched to a 720p picture (its picture size went to 1280x720)"); }
                const u64 pid = g_app_pid.load(std::memory_order_relaxed);
                if (pid != 0 && g_crop_full_pid.load(std::memory_order_relaxed) == pid) {
                    if (!started_corner && small_now) { return Switch(true, "the game switched to a 720p picture (its picture size is 1280x720)"); }
                    /* any crop bigger than the corner cannot be the handheld picture */
                    if (started_corner && (crop_full || CropBig(crop))) { return Switch(false, "the game switched to a 1080p picture (its picture is bigger than 1280x720)"); }
                    return nullptr;
                }
                const ContentProbe pr = ProbeContent(dbg, addr, stride_px, bh_log2);
                const u64 tid = g_app_tid.load(std::memory_order_relaxed);
                /* a game known to be in docked mode has not gone back to 720p: its
                 * picture stands still (Super Mario 3D All-Stars' menu was cut to
                 * its top left corner for 4 s) */
                const bool docked = pid != 0 && g_docked_mode_pid.load(std::memory_order_relaxed) == pid;
                const bool stale_ok = !docked && (pid == 0 || (g_stale_unreliable_pid != pid && (tid == 0 || g_stale_unreliable_tid != tid)));   /* v0.7.18, v0.7.19 */
                const s32 vote = reader.Read(static_cast<u32>(slot), pr, crop_full, stale_ok);
                /* 720p after 8 checks in a row (2 s), 1080p after 2 (0.5 s) */
                small_streak = (vote == 1 || vote == 2) ? small_streak + 1 : 0;
                stale_streak = vote == 2 ? stale_streak + 1 : 0;
                big_streak   = vote == 0 ? big_streak + 1 : 0;
                still_streak = vote == 3 ? still_streak + 1 : vote == 1 ? 0 : still_streak;
                if (started_corner && still_streak >= sft::sizevote::ArrivedChecks) { return Switch(false, "the game switched to a 1080p picture (a still one)"); }
                if (!started_corner && small_streak >= 8) {
                    if (stale_streak != 0) { g_stale_switch_pid = pid; g_stale_switch_ns = now; }
                    return Switch(true, stale_streak != 0 ? "the game switched to a 720p picture (an unchanging old picture outside the corner)"
                                                          : "the game switched to a 720p picture (black outside the corner)");
                }
                if (started_corner && big_streak >= 2) {
                    /* v0.7.18: back to 1080p soon after a stale switch - that was a still background */
                    if (pid != 0 && g_stale_switch_pid == pid && now - g_stale_switch_ns < UINT64_C(30000000000) && g_stale_unreliable_pid != pid) {
                        g_stale_unreliable_pid = pid;
                        g_stale_unreliable_tid = g_app_tid.load(std::memory_order_relaxed);
                        LogLine("   nvstream: the picture outside the corner only stood still - this game is not taken for 720p by that again");
                    }
                    return Switch(false, "the game switched to a 1080p picture");
                }
                return nullptr;
            }

            const char *Switch(bool to720, const char *why) {
                g_size_hint = { g_app_pid.load(std::memory_order_relaxed), g_game_surface.generation, to720 ? 1 : 0 };
                return why;
            }
        };

        /* the encode's bitstream length, as M81 sized it */
        u32 NvfBitsLen(const nvenc_pic_stat_s &st) {
            u32 len = st.total_bit_count / 8 + st.bitstream_start_pos + 16;
            if (st.last_valid_byte_offset + 1 > len) { len = st.last_valid_byte_offset + 1; }
            if (len > 0x100000) { len = 0x100000; }   /* the stage buffer's limit */
            return len;
        }

        /* Everything one real-frame run needs, opened fresh and torn down in
         * reverse: the slot copy pinned for the VIC, the arena pinned for the
         * VIC and for a new msenc channel. A channel whose job stalled is left
         * OPEN (M74: tearing down a stuck channel took the compositor with it). */
        /* the last per-slot buffer match (NvfSession::Calibrate): the next
         * session's first guess, so a restart (a size change, the viewer
         * reopened) starts on the right buffers */
        /* v0.7.16: + whose buffer set it was (pid, generation) and whether it was matched, not a give-up */
        struct SlotMatch { u64 addr[8]; u32 n; u32 buf; u64 pid; u32 gen; bool matched; s32 score; };
        constinit SlotMatch g_slot_match = {};

        /* Everything one real-frame run needs, opened fresh and torn down in
         * reverse: the slot copy pinned for the VIC, the arena pinned for the
         * VIC and for a new msenc channel. A channel whose job stalled is left
         * OPEN (M74: tearing down a stuck channel took the compositor with it). */
        /* v0.7.17: where a homebrew's swapchain buffers are, from the app
         * itself. libnx keeps every nvmap object in a struct NvMap { u32
         * handle; u32 id; u32 size; void *cpu_addr; ... } (nvidia/map.h) -
         * deko3d's memory blocks and libnx's Framebuffer both hold one - and
         * the parcels give us each slot's id. So: find those structs in the
         * app's writable memory (its .data/.bss and the start of its heap)
         * and take cpu_addr. gen1recomp and Dusklight draw into buffers no
         * device but the GPU maps, among dozens of their size: watching them
         * change never told the slots apart (flicker, a broken picture).
         * Out: out[k] the CPU address of ids[k]'s object; false unless all. */
        u32 FindLibnxNvMaps(::ams::svc::Handle dbg, const u32 *ids, u32 n, u32 min_size, u64 *out) {
            if (g_ind_buf == nullptr || g_ind_size < 0x10000 || n == 0 || n > 8) { return 0; }
            const u64 t0 = armTicksToNs(armGetSystemTick());
            const size_t chunk = g_ind_size >= 0x100000 ? 0x100000 : 0x10000;
            u32 found = 0;
            for (u32 k = 0; k < n; ++k) { out[k] = 0; }
            u64 scanned = 0, addr = 0;
            /* v0.7.17: 1 GB - Dusklight (Mesa's OpenGL) keeps two of its three
             * records past the first 256 MB of a heap full of game data */
            constexpr u64 Budget = UINT64_C(1024) << 20;
            for (u32 steps = 0; steps < 4000 && found < n && scanned < Budget; ++steps) {
                ::ams::svc::MemoryInfo mi = {};
                ::ams::svc::PageInfo   pi = {};
                if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { break; }
                const u32 attr = static_cast<u32>(mi.attribute);
                const bool dev = (attr & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || mi.device_count > 0;
                const u32 st = static_cast<u32>(mi.state);
                const bool rw = (static_cast<u32>(mi.permission) & 3) == 3;
                const bool data = st == static_cast<u32>(::ams::svc::MemoryState_CodeData) || st == static_cast<u32>(::ams::svc::MemoryState_AliasCodeData) ||
                                  st == static_cast<u32>(::ams::svc::MemoryState_Normal);
                if (rw && data && !dev) {
                    for (u64 off = 0; off < mi.size && found < n && scanned < Budget; off += chunk) {
                        const size_t len = static_cast<size_t>(mi.size - off < chunk ? mi.size - off : chunk);
                        if (!DbgRead(dbg, g_ind_buf, mi.base_address + off, len)) { break; }
                        scanned += len;
                        /* the struct is 8-aligned: id at +4, size at +8, cpu_addr at +16 */
                        for (size_t q = 0; q + 24 <= len; q += 8) {
                            u32 f[4];
                            std::memcpy(f, g_ind_buf + q, sizeof(f));
                            if (f[0] == 0 || f[2] < min_size) { continue; }
                            for (u32 k = 0; k < n; ++k) {
                                if (out[k] != 0 || f[1] != ids[k]) { continue; }
                                u64 va = 0;
                                std::memcpy(std::addressof(va), g_ind_buf + q + 16, sizeof(va));
                                if (va == 0 || (va & 0xFFF) != 0) { continue; }
                                ::ams::svc::MemoryInfo vm = {};
                                ::ams::svc::PageInfo   vp = {};
                                if (!DbgQuery(dbg, std::addressof(vm), std::addressof(vp), va)) { continue; }
                                const bool vdev = (static_cast<u32>(vm.attribute) & ::ams::svc::MemoryAttribute_DeviceShared) != 0 || vm.device_count > 0;
                                if (!vdev || va + f[2] > vm.base_address + vm.size) { continue; }
                                out[k] = va;
                                ++found;
                                /* the same id twice (one object, slots at offsets) */
                                for (u32 j = k + 1; j < n; ++j) { if (ids[j] == ids[k] && out[j] == 0) { out[j] = va; ++found; } }
                            }
                        }
                    }
                }
                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { break; }
                addr = next;
            }
            char line[200];
            int len = std::snprintf(line, sizeof(line), "   swapchain: libnx's nvmap records - %u of %u found in %llu MB of the app's memory (%llu ms):", found, n,
                                    static_cast<unsigned long long>(scanned >> 20), static_cast<unsigned long long>((armTicksToNs(armGetSystemTick()) - t0) / 1000000));
            for (u32 k = 0; k < n && len > 0 && static_cast<size_t>(len) < sizeof(line); ++k) {
                len += std::snprintf(line + len, sizeof(line) - len, " %u=%llx", ids[k], static_cast<unsigned long long>(out[k]));
            }
            LogLine("%s", line);
            return found;
        }

        struct NvfSession {
            u32 vfd = 0, cmd_handle = 0, vsyncpt = 0, cfg_addr = 0;
            u32 sh = 0, slot_vic = 0, arena_vic = 0;
            /* v0.7.25 (stream-copy.txt turns it off): the VIC reads the game's own
             * buffer instead of our copy of it. dc4 (2026-12-03) showed the
             * game's buffer pinned in our VIC lands at the very address the
             * display scans out. Pinned for the one job only: M86b held a
             * FROM_ID reference past the game's exit and its relaunch hung */
            bool ip_ready = false;         /* after the first (copied) frame decided the size */
            bool ip_hold = false;          /* this frame copied anyway (a screenshot wants it) */
            s32 ip_slot = -1;              /* the frame to convert: this slot, in place */
            u32 ip_frames = 0, ip_fails = 0;
            u32 ip_zero_id = 0;            /* v0.7.27: this object sits at device address 0 - its slot at offset 0 is copied */
            u32 ip_checked_id = 0;         /* v0.7.27: the object whose address was looked at (once a session) */
            u32 ip_logged = 0;
            NvfCtx x = {};
            bool efd_open = false, keep_open = false;
            SrcDesc src{ 1920, 1080, 1920, vic::BLK_KIND_GENERIC_16Bx2, 4, vic::PIXFMT_A8R8G8B8, vic::CACHE_WIDTH_64Bx4, 1920, 1080 };
            bool corner = false;       /* handheld: read and convert the 1280x720 corner 1:1 */
            u32 seen = 0;              /* g_queue_count at the last capture */
            u64 present_tick = 0;      /* M85: g_queue_tick of the present the last capture took */
            u32 present_flip = 0;      /* v0.4.1: its transform: bit 0 flip H, bit 1 flip V */
            /* M88: waits on the present's acquire fence before reading */
            u32 fence_waits = 0, fence_timeouts = 0, fence_unknown = 0;
            u32 reread = 0;            /* v0.7.1: reads thrown away - the slot may have been reused mid-read */
            u64 fence_wait_sum = 0, fence_wait_max = 0;
            size_t arena_base = NvfArenaBase;
            u32 arena_size = NvfArenaSize;
            const NvfLayout *lay = nullptr;    /* M90: nullptr = 720p */
            const NvfLayout &Lay() const { return lay != nullptr ? *lay : Layout720(); }
            bool vic_only = false;             /* v0.7.7: webcam-any - no NVENC channel */
            u32 nvfd = 0;                      /* v0.7.10: the nvmap fd our handles live on, to free them */
            /* M87: the game's swapchain geometry. The defaults are MK8's, which
             * every run before M87 hard-coded: three 1920x1080 A8B8G8R8 slots
             * in one nvmap object, 128-row blocks. */
            u32 slot_off[8] = { 0, 0x870000, 0x10E0000 };
            u32 nslots = 3;
            u32 buf_bytes = static_cast<u32>(FbSlotSize);
            bool mk8_layout = true;        /* MK8's layout: the corner can be read alone (CornerBlockRows) */
            bool size_check_ok = true;     /* v0.7.8: any 1920x1080 surface - the 720p/1080p check runs */
            /* v0.7.20: not with a crop elsewhere - it may lie below the corner's rows (FF XII) */
            bool CornerFast() const { return corner && mk8_layout && cap_crop_ow == 0; }

            /* One nvmap object per slot (GameSurface::separate, Smash
             * Ultimate): every slot_off is 0, and slot_base + slot_off read
             * ONE buffer for every slot - each picture sent three times, 20
             * fps of picture in a 60 fps stream. And with no region exactly
             * the swapchain's size, slot_base is only the smallest region
             * that holds it - in Moonlight its texture memory, in DuckStation
             * nothing on screen. Then each slot reads its own buffer
             * instead: cand[] from FindSlotCandidates, slot_cand[k] the
             * candidate slot k reads. Until Calibrate has matched them, slot
             * k reads candidate k (one object per slot) or what slot_base +
             * slot_off[k] read before (one object), or the match the last
             * session found if its buffers are all still there. */
            static constexpr u32 MaxSlotCand = slotmatch::MaxCand;
            static constexpr u32 SigPoints = 32;
            /* v0.7.23: past 48 candidates (#70, Maestro: 95), half the points
             * each - a sample reads what 48 candidates did at 32 */
            static constexpr u32 SigPointsMany = 16;
            u32 sig_points = SigPoints;
            bool sep_layout = false;       /* the geometry says one object per slot */
            bool sep = false;              /* reading per-slot buffers */
            bool sep_locked = false;       /* matched (or given up): no more sampling */
            bool still_guessed = false;    /* slot_cand from StillGuess (a still picture), not yet matched */
            bool chain_display = false;    /* v0.7.17: slot_cand is a run of buffers the display maps too */
            u32 slot_nv[8] = {};           /* v0.7.17: each slot's nvmap id (the parcels) */
            u32 nv_obj = 0;                /* v0.7.25: the surface's own object, when the slots share one */
            u64 slot_cpu[8] = {};          /* v0.7.17: a homebrew's slots, from libnx's records (FindLibnxNvMaps) */
            bool guess_trusted = false;    /* v0.7.3: slot_cand is the last session's match */
            u32 held_ms = 0;               /* v0.7.3: how long the first frames waited for the match */
            bool hold_done = false;        /* v0.7.3: the wait happens once a session */
            u64 cand[MaxSlotCand] = {};
            u32 ncand = 0;
            u8 slot_cand[8] = {};
            slotmatch::Matcher matcher;
            u32 tie_next = 120;            /* v0.7.24 (#98): the next interval count a tie is looked at */

            u64 SlotAddr(u64 slot_base, s32 slot) const {
                const bool valid = slot >= 0 && static_cast<u32>(slot) < nslots;
                if (sep) { return cand[slot_cand[valid ? slot : 0]]; }
                return slot_base + (valid ? slot_off[slot] : 0);
            }

            /* after SetGeometry, while attached: the per-slot buffers -
             * unless slot_base is a region exactly the swapchain's size and
             * the slots are offsets in it (MK8) */
            void PrepareSlots(::ams::svc::Handle dbg, u64 slot_base, const char *who) {
                sep = sep_locked = still_guessed = guess_trusted = false;
                sig_points = SigPoints;
                u64 span = buf_bytes;
                for (u32 k = 0; k < nslots; ++k) { if (slot_off[k] + static_cast<u64>(buf_bytes) > span) { span = slot_off[k] + static_cast<u64>(buf_bytes); } }
                ::ams::svc::MemoryInfo mi = {};
                ::ams::svc::PageInfo   pi = {};
                const bool exact = DbgQuery(dbg, std::addressof(mi), std::addressof(pi), slot_base) &&
                                   mi.base_address == slot_base && mi.size == span;
                if (!sep_layout && exact) {
                    /* v0.7.25 (#128): unless the last session matched these slots
                     * elsewhere - same game, same buffer set, a clear match. A
                     * region of exactly the swapchain's size can appear later
                     * (Clubhouse Games after ReverseNX switched it to 1080p: a
                     * render target, device-mapped once) and took every restart
                     * until the game closed; the match path below finds the old
                     * buffers again. */
                    const SlotMatch &lm = g_slot_match;
                    const bool elsewhere = lm.matched && lm.score >= 900 && lm.n == nslots && lm.buf == buf_bytes &&
                                           lm.pid == g_app_pid.load(std::memory_order_relaxed) && lm.gen == g_game_surface.generation &&
                                           (lm.addr[0] < slot_base || lm.addr[0] >= slot_base + span);
                    /* v0.7.27 (#128): and unless it is mapped for one device
                     * only - a swapchain is mapped for the compositor too (every
                     * exact region in our logs: device mappings 2). Clubhouse
                     * Games launched overclocked had a 1080p render target,
                     * mapped once, before the first session: no last match to
                     * fall back on, and every session streamed garbage. */
                    if (!elsewhere && mi.device_count >= 2) { return; }
                    if (!elsewhere) {
                        LogLine("   %s: a region of exactly the swapchain's size at 0x%010llx is mapped for one device only (not the display's) - matching the slots instead",
                                who, static_cast<unsigned long long>(slot_base));
                    } else {
                        LogLine("   %s: a region of exactly the swapchain's size at 0x%010llx (device mappings %u), but the last session matched the slots at 0x%010llx - matching again",
                                who, static_cast<unsigned long long>(slot_base), mi.device_count, static_cast<unsigned long long>(lm.addr[0]));
                    }
                }
                /* v0.7.17: a homebrew (vi:m) - its own records say where the
                 * slots are; nothing to match */
                u64 nv_base[8] = {};
                u32 nv_found = 0;
                if (g_vim_program.load(std::memory_order_relaxed) == g_app_tid.load(std::memory_order_relaxed) && nslots <= 8) {
                    u64 *const base = nv_base;
                    nv_found = FindLibnxNvMaps(dbg, slot_nv, nslots, sep_layout ? buf_bytes : buf_bytes / 2, base);
                    if (nv_found == nslots) {
                        ncand = nslots;
                        for (u32 k = 0; k < nslots; ++k) { cand[k] = base[k] + slot_off[k]; slot_cand[k] = static_cast<u8>(k); slot_cpu[k] = cand[k]; }
                        sep = true;
                        sep_locked = true;
                        guess_trusted = true;
                        char line[200];
                        int len = std::snprintf(line, sizeof(line), "   %s: slots from the app's nvmap records:", who);
                        for (u32 k = 0; k < nslots && len > 0 && static_cast<size_t>(len) < sizeof(line); ++k) {
                            len += std::snprintf(line + len, sizeof(line) - len, " %u->0x%010llx", k, static_cast<unsigned long long>(cand[k]));
                        }
                        LogLine("%s", line);
                        return;
                    }
                }
                u32 devc[MaxSlotCand] = {};
                /* v0.7.17: more than the matcher takes, then the likeliest first.
                 * Super Mario Sunshine (3D All-Stars) has dozens of 1280x720
                 * render targets below its two slots: the 48 the list held
                 * were all of them, the match never came and the stream
                 * showed whatever the first guess read. First the region the
                 * swapchain was found in, then those mapped for the display
                 * too (2 or more devices), then the rest in address order. */
                {
                    static constexpr u32 MaxScan = 192;
                    static u64 all[MaxScan];
                    static u32 all_devc[MaxScan];
                    u32 nall = FindSlotCandidates(dbg, buf_bytes, slot_off, nslots, sep_layout, all, MaxScan, all_devc);
                    if (nall < nslots && !sep_layout) {
                        const u32 nsep = FindSlotCandidates(dbg, buf_bytes, slot_off, nslots, true, all, MaxScan, all_devc);
                        if (nsep >= nslots) {
                            nall = nsep;
                            sep_layout = true;   /* the first guess and the pruning below as for one object per slot */
                            LogLine("   %s: split swapchain pool - switched to per-slot candidate search (%u buffers)", who, nall);
                        }
                    }
                    ncand = 0;
                    if (nall <= MaxSlotCand) {
                        for (u32 c = 0; c < nall; ++c) { cand[c] = all[c]; devc[c] = all_devc[c]; }
                        ncand = nall;
                    } else {
                        bool taken[MaxScan] = {};
                        const u64 sb_end = slot_base + mi.size;
                        for (u32 pass = 0; pass < 3; ++pass) {
                            for (u32 c = 0; c < nall && ncand < MaxSlotCand; ++c) {
                                if (taken[c]) { continue; }
                                const bool in_base = sep_layout && mi.base_address == slot_base && all[c] >= slot_base && all[c] < sb_end;
                                if ((pass == 0 && in_base) || (pass == 1 && all_devc[c] >= 2) || pass == 2) {
                                    cand[ncand] = all[c]; devc[ncand] = all_devc[c]; ++ncand; taken[c] = true;
                                }
                            }
                        }
                        /* address order again - the matcher and the logs expect it */
                        for (u32 i = 1; i < ncand; ++i) {
                            for (u32 j = i; j > 0 && cand[j - 1] > cand[j]; --j) { std::swap(cand[j - 1], cand[j]); std::swap(devc[j - 1], devc[j]); }
                        }
                        LogLine("   %s: %u candidate buffers in the game's memory - kept %u: the swapchain's region, then those the display maps too", who, nall, ncand);
                    }
                }
                /* v0.7.3: one object holding the slots, in more than one region
                 * that could hold it (Sonic: two pools laid out alike) - the
                 * swapchain's region is also mapped for the display, so drop
                 * the regions mapped for one device only. v0.7.9: keep every
                 * region mapped for 2 or more, not only the most - Fire
                 * Emblem: Three Houses has an unrelated region mapped for 3
                 * and its swapchain's for 2; keeping only the 3 left nothing
                 * to match (black menus, garbage). The matcher picks among
                 * the rest.
                 * v0.7.27 (#130): one object per slot too while dmnt's cheat
                 * engine reads for us - every candidate is sampled each frame
                 * until the match (32 reads of 64 B each), and through dmnt:cht
                 * Stardew Valley's 14-19 candidates took 28-43 ms a frame
                 * (17-23 fps) and never matched. Its slots were among those the
                 * display maps. Direct reads keep every candidate as before. */
                /* and for direct reads when the display maps exactly as many as
                 * there are slots: Super Mario 64 (3D All-Stars) has 3 of 11,
                 * never matched in the 2.5 s, or matched slot 2 to a copy the
                 * display does not map (625/1000) */
                if (ncand > nslots) {
                    u32 kept = 0;
                    for (u32 c = 0; c < ncand; ++c) { if (devc[c] >= 2) { ++kept; } }
                    if ((!sep_layout || DbgIsDmnt(dbg) || kept == nslots) && kept >= nslots && kept < ncand) {
                        u32 k2 = 0;
                        for (u32 c = 0; c < ncand; ++c) { if (devc[c] >= 2) { cand[k2] = cand[c]; devc[k2] = devc[c]; ++k2; } }
                        LogLine("   %s: %u of %u candidates kept - the regions mapped for 2 or more devices (the display's too)", who, kept, ncand);
                        ncand = kept;
                    }
                }
                if (ncand == MaxSlotCand) { LogLine("   %s: the candidate list is full (%u) - the slots may be past it", who, ncand); }
                if (ncand < nslots) {
                    LogLine("   %s: %u slot(s)%s, but %u candidate buffer(s) of %u B in the game's memory - reading from 0x%010llx as before",
                            who, nslots, sep_layout ? ", each its own buffer" : "", ncand, buf_bytes, static_cast<unsigned long long>(slot_base));
                    return;
                }
                for (u32 k = 0; k < nslots; ++k) {
                    slot_cand[k] = static_cast<u8>(k);
                    /* v0.7.17: one object per slot - first guess the swapchain's region, slot k its k-th buffer */
                    const u64 want_addr = sep_layout ? slot_base + static_cast<u64>(k) * buf_bytes : slot_base + slot_off[k];
                    for (u32 c = 0; c < ncand; ++c) {
                        if (cand[c] == want_addr) { slot_cand[k] = static_cast<u8>(c); break; }
                    }
                }
                /* v0.7.17: the first guess for one object per slot - a run of
                 * nslots buffers end to end (gaps of at most 256 KB), the
                 * display's mapping first. Every match logged so far was one
                 * (slot k the k-th buffer of the run); homebrew (deko3d,
                 * libnx) often never gets matched - gen1recomp flickered for a
                 * minute on "the first guess", candidates 0-2 in address
                 * order, which were not its slots. */
                chain_display = false;
                bool anchored = false;   /* v0.7.17: slots from the app's records (some of them) */
                if (sep_layout && nslots >= 2 && ncand >= nslots) {
                    /* v0.7.24 (#98): or each buffer in its own 1 MB-aligned block -
                     * Dragon Quest XI's display-mapped 1080p buffers (8640 KB) sit
                     * 9 MB apart, past the 256 KB gap, and the guess took a
                     * buffer that is no slot (garbled frames until a match) */
                    const u64 max_gap = ((static_cast<u64>(buf_bytes) + 0xFFFFF) & ~UINT64_C(0xFFFFF)) + 0x40000;
                    auto run_at = [&](u32 c0) -> bool {
                        for (u32 k = 1; k < nslots; ++k) {
                            const u64 gap = cand[c0 + k] - cand[c0 + k - 1];
                            if (gap < buf_bytes || gap > max_gap) { return false; }
                        }
                        return true;
                    };
                    s32 pick = -1, pick_base = -1, pick_any = -1;
                    for (u32 c0 = 0; c0 + nslots <= ncand; ++c0) {
                        if (!run_at(c0)) { continue; }
                        bool disp = true;
                        for (u32 k = 0; k < nslots; ++k) { disp &= devc[c0 + k] >= 2; }
                        if (disp && pick < 0) { pick = static_cast<s32>(c0); }
                        if (pick_base < 0 && cand[c0] <= slot_base && slot_base < cand[c0 + nslots - 1] + buf_bytes) { pick_base = static_cast<s32>(c0); }
                        if (pick_any < 0) { pick_any = static_cast<s32>(c0); }
                    }
                    chain_display = pick >= 0;
                    if (pick < 0) { pick = pick_base >= 0 ? pick_base : pick_any; }
                    if (pick >= 0) {
                        for (u32 k = 0; k < nslots; ++k) { slot_cand[k] = static_cast<u8>(pick + k); }
                        LogLine("   %s: first guess - %u buffers end to end at 0x%010llx%s", who, nslots, static_cast<unsigned long long>(cand[pick]),
                                chain_display ? ", mapped for the display too" : (pick == pick_base ? ", where the swapchain was found" : ""));
                    }
                    /* v0.7.17: some of the slots from the app's records - the run
                     * of buffers that holds them all, the rest end to end beside them */
                    if (nv_found > 0 && nv_found < nslots && sep_layout) {
                        for (u32 c0 = 0; c0 + nslots <= ncand; ++c0) {
                            if (!run_at(c0)) { continue; }
                            bool all = true;
                            for (u32 k = 0; k < nslots && all; ++k) { all = nv_base[k] == 0 || cand[c0 + k] == nv_base[k] + slot_off[k]; }
                            if (!all) { continue; }
                            for (u32 k = 0; k < nslots; ++k) { slot_cand[k] = static_cast<u8>(c0 + k); }
                            sep = true;
                            sep_locked = true;
                            guess_trusted = true;
                            chain_display = true;
                            anchored = true;
                            LogLine("   %s: %u of %u slots from the app's records, the rest the buffers end to end beside them (0x%010llx...)", who, nv_found, nslots,
                                    static_cast<unsigned long long>(cand[c0]));
                            break;
                        }
                    }
                    /* what the candidates are, for the next look at a game that does not match */
                    char line[240];
                    int len = std::snprintf(line, sizeof(line), "   %s: candidates (address/device maps):", who);
                    for (u32 c = 0; c < ncand && c < 12 && len > 0 && static_cast<size_t>(len) < sizeof(line); ++c) {
                        len += std::snprintf(line + len, sizeof(line) - len, " %llx/%u", static_cast<unsigned long long>(cand[c]), devc[c]);
                    }
                    LogLine("%s%s", line, ncand > 12 ? " ..." : "");
                }
                bool reused = false;
                if (!anchored && g_slot_match.n == nslots && g_slot_match.buf == buf_bytes) {
                    u8 m[8] = {};
                    u32 hits = 0;
                    for (u32 k = 0; k < nslots; ++k) {
                        for (u32 c = 0; c < ncand; ++c) {
                            if (cand[c] == g_slot_match.addr[k]) { m[k] = static_cast<u8>(c); ++hits; break; }
                        }
                    }
                    if (hits == nslots) { std::memcpy(slot_cand, m, sizeof(slot_cand)); reused = true; }
                    guess_trusted = reused;
                    /* v0.7.16: the same game and the same buffer set it matched
                     * last session - keep that match. Matching again from a
                     * still picture (Doom 3 after a save, back from a loading
                     * pause) took three other regions (875/1000) and the
                     * stream showed raw memory. */
                    if (reused && g_slot_match.matched && g_slot_match.score >= 900 && g_slot_match.pid == g_app_pid.load(std::memory_order_relaxed) &&
                        g_slot_match.gen == g_game_surface.generation) {
                        sep_locked = true;
                        LogLine("   %s: the same buffers as the last session - keeping its slot match", who);
                    }
                }
                matcher.Reset(nslots, ncand);
                tie_next = 120;
                sig_points = ncand > 48 ? SigPointsMany : SigPoints;
                sep = true;
                LogLine("   %s: %u slot(s), %s; %u candidate buffer(s) of %u B from 0x%010llx%s - matching them to slots while streaming",
                        who, nslots, sep_layout ? "each its own nvmap object" : "no region exactly the swapchain's size",
                        ncand, buf_bytes, static_cast<unsigned long long>(cand[0]),
                        reused ? " (starting from the last session's match)" : "");
            }

            /* a hash of sig_points 64-byte samples spread over the buffer;
             * *varied false when every sample is one repeated 4-byte value
             * (a cleared buffer) */
            u32 SampleSig(::ams::svc::Handle dbg, u64 base, bool *varied) const {
                const u64 step = (buf_bytes / sig_points) & ~UINT64_C(63);
                u32 h = 2166136261u, first = 0;
                bool var = false;
                for (u32 j = 0; j < sig_points; ++j) {
                    alignas(64) u8 b[64];
                    if (!DbgRead(dbg, b, base + j * step + ((step / 2) & ~UINT64_C(63)), sizeof(b))) { *varied = false; return 0; }
                    if (j == 0) { std::memcpy(std::addressof(first), b, sizeof(first)); }
                    for (u32 i = 0; i < sizeof(b); i += 4) { var |= std::memcmp(b + i, std::addressof(first), 4) != 0; }
                    for (u32 i = 0; i < sizeof(b); ++i) { h = (h ^ b[i]) * 16777619u; }
                }
                *varied = var;
                return h;
            }

            /* Boot seed: no queueBuffer / fences through our mitm. Tear-free
             * without them: wait until BOTH slots are quiet after a write, then
             * read the slot that changed (completed back = new front). Never
             * encode a copy that fails SeedTorn (GPU can reclaim mid-read). */
            s32 seed_last_slot = 0;
            u32 pick_seeded = 0;
            u32 seed_reread = 0;
            u32 seed_dropped = 0;

            s32 PickSeededPresent(::ams::svc::Handle dbg, u64 slot_base) {
                if (nslots < 2) { return 0; }
                bool v0 = false, v1 = false;
                u32 a0 = this->SampleSig(dbg, this->SlotAddr(slot_base, 0), std::addressof(v0));
                u32 a1 = this->SampleSig(dbg, this->SlotAddr(slot_base, 1), std::addressof(v1));
                s32 last_changed = seed_last_slot;
                bool saw_change = false;
                u32 quiet = 0;
                for (u32 spins = 0; spins < 80; ++spins) {
                    if (early_poll) { idle_work.Poll(); }
                    if (!g_album_seed_no_binder.load(std::memory_order_relaxed) &&
                        g_queue_count.load(std::memory_order_acquire) != seen) {
                        return -1;
                    }
                    os::SleepThread(TimeSpan::FromMilliSeconds(1));
                    bool nv0 = false, nv1 = false;
                    const u32 b0 = this->SampleSig(dbg, this->SlotAddr(slot_base, 0), std::addressof(nv0));
                    const u32 b1 = this->SampleSig(dbg, this->SlotAddr(slot_base, 1), std::addressof(nv1));
                    const bool c0 = (b0 != a0);
                    const bool c1 = (b1 != a1);
                    a0 = b0; a1 = b1;
                    if (c0 || c1) {
                        saw_change = true;
                        quiet = 0;
                        if (c0) { last_changed = 0; }
                        if (c1) { last_changed = 1; }
                        continue;
                    }
                    ++quiet;
                    if (saw_change && quiet >= 2) {
                        /* Both stable after a GPU write - last_changed is done */
                        seed_last_slot = last_changed;
                        return last_changed;
                    }
                    if (!saw_change && spins >= 3) {
                        /* Static UI */
                        return seed_last_slot;
                    }
                }
                return seed_last_slot;
            }

            /* v0.7.24 (#98): how unlike two buffers are - the byte differences
             * of SampleSig's samples (sig_points x 64 B, the same offsets) */
            u64 Distance(::ams::svc::Handle dbg, u64 a, u64 b) const {
                const u64 step = (buf_bytes / sig_points) & ~UINT64_C(63);
                u64 d = 0;
                for (u32 j = 0; j < sig_points; ++j) {
                    alignas(64) u8 x[64], y[64];
                    const u64 off = j * step + ((step / 2) & ~UINT64_C(63));
                    if (!DbgRead(dbg, x, a + off, sizeof(x)) || !DbgRead(dbg, y, b + off, sizeof(y))) { return ~UINT64_C(0); }
                    for (u32 i = 0; i < sizeof(x); ++i) { d += x[i] > y[i] ? x[i] - y[i] : y[i] - x[i]; }
                }
                return d;
            }

            /* v0.7.24 (#98): every slot decided but one, tied between two
             * buffers that both change exactly with it - Dragon Quest XI
             * handheld: its frame and a scratch target written with it (the
             * stream showed block garbage over the top of every third frame).
             * Frames look like each other; a scratch target does not. The one
             * clearly nearer the decided slots' buffers is the slot's. */
            bool BreakTie(::ams::svc::Handle dbg) {
                u8 m[8] = {}, o[8] = {};
                u32 ties = 0;
                if (!matcher.MatchTies(m, o, &ties) || ties == 0) { return false; }
                for (u32 s = 0; s < nslots; ++s) {
                    if (((ties >> s) & 1) == 0) { continue; }
                    u64 da = 0, db = 0;
                    u32 refs = 0;
                    for (u32 r = 0; r < nslots; ++r) {
                        if (r == s || ((ties >> r) & 1) != 0) { continue; }
                        const u64 a = this->Distance(dbg, cand[m[s]], cand[m[r]]), b = this->Distance(dbg, cand[o[s]], cand[m[r]]);
                        if (a == ~UINT64_C(0) || b == ~UINT64_C(0)) { return false; }
                        da += a; db += b; ++refs;
                    }
                    const bool decided = refs != 0 && (da * 2 <= db || db * 2 <= da);
                    LogLine("   swapchain: slot %u tied between 0x%010llx and 0x%010llx - unlike the other slots' frames by %llu and %llu%s",
                            s, static_cast<unsigned long long>(cand[m[s]]), static_cast<unsigned long long>(cand[o[s]]),
                            static_cast<unsigned long long>(da), static_cast<unsigned long long>(db), decided ? "" : " (too close to call)");
                    if (!decided) { return false; }
                    if (db < da) { m[s] = o[s]; }
                }
                std::memcpy(slot_cand, m, nslots);
                sep_locked = true;
                g_slot_match.n = nslots;
                g_slot_match.buf = buf_bytes;
                g_slot_match.pid = g_app_pid.load(std::memory_order_relaxed);
                g_slot_match.gen = g_game_surface.generation;
                g_slot_match.matched = true;
                g_slot_match.score = 0;   /* by content: not kept for the next session */
                char line[200];
                int len = std::snprintf(line, sizeof(line), "   swapchain: slots matched after %u frame intervals, a tie broken by content:", matcher.intervals);
                for (u32 s = 0; s < nslots && len > 0 && static_cast<size_t>(len) < sizeof(line); ++s) {
                    g_slot_match.addr[s] = cand[m[s]];
                    len += std::snprintf(line + len, sizeof(line) - len, " %u->0x%010llx", s, static_cast<unsigned long long>(cand[m[s]]));
                }
                LogLine("%s", line);
                return true;
            }

            /* once the present of `slot` (present number `count`) is
             * finished, before it is read: a sample for the slot matcher
             * (applet_mitm_slotmatch.hpp) until it has matched every slot */
            void Calibrate(::ams::svc::Handle dbg, u32 count, s32 slot) {
                if (!sep || sep_locked || slot < 0 || static_cast<u32>(slot) >= nslots) { return; }
                u32 sig[MaxSlotCand];
                bool varied[MaxSlotCand];
                for (u32 c = 0; c < ncand; ++c) { sig[c] = this->SampleSig(dbg, cand[c], std::addressof(varied[c])); }
                /* v0.7.9: the slots drawn since the last sample, from the present
                 * ring - a stream slower than the game skips presents */
                u32 drawn = 0;
                if (matcher.have && count > matcher.last && count - matcher.last <= PresentRingSize - 2) {
                    for (u32 c = matcher.last + 1; c <= count; ++c) {
                        PresentSnap p;
                        if (c == count) { drawn |= 1u << slot; continue; }
                        if (!ReadPresent(c, std::addressof(p)) || p.slot < 0 || static_cast<u32>(p.slot) >= nslots) { drawn = 0; break; }
                        drawn |= 1u << p.slot;
                    }
                }
                matcher.AddSpan(count, drawn, sig);
                u8 m[8] = {};
                s32 weakest = 0;
                u32 unused = 0;
                if (matcher.Match(m, std::addressof(weakest), std::addressof(unused))) {
                    std::memcpy(slot_cand, m, nslots);
                    sep_locked = true;
                    g_slot_match.n = nslots;
                    g_slot_match.buf = buf_bytes;
                    g_slot_match.pid = g_app_pid.load(std::memory_order_relaxed);
                    g_slot_match.gen = g_game_surface.generation;
                    g_slot_match.matched = true;
                    g_slot_match.score = weakest;   /* only a clear match is kept for the next session */
                    char line[200];
                    int len = std::snprintf(line, sizeof(line), "   swapchain: slots matched to their buffers after %u frame intervals (weakest score %d/1000):",
                                            matcher.intervals, weakest);
                    for (u32 s = 0; s < nslots && len > 0 && static_cast<size_t>(len) < sizeof(line); ++s) {
                        g_slot_match.addr[s] = cand[m[s]];
                        len += std::snprintf(line + len, sizeof(line) - len, ((unused >> s) & 1) ? " %u never drawn" : " %u->0x%010llx", s, static_cast<unsigned long long>(cand[m[s]]));
                    }
                    LogLine("%s", line);
                } else if (matcher.intervals >= tie_next && (tie_next = matcher.intervals + 60, this->BreakTie(dbg))) {
                    /* v0.7.24 (#98): matched, a tie broken by content (logged there) */
                } else if (u8 g[8] = {}; !still_guessed && !chain_display && slotmatch::StillGuess(sig, varied, ncand, nslots, !sep_layout, g)) {
                    /* v0.7.17: not over a run the display maps - a homebrew's
                     * still picture matched three other buffers (0138a83c...) */
                    /* the picture stands still: show it while waiting for motion */
                    std::memcpy(slot_cand, g, nslots);
                    still_guessed = true;
                    LogLine("   swapchain: the picture stands still - slot 0 shows 0x%010llx (the same picture in every slot) until motion tells them apart",
                            static_cast<unsigned long long>(cand[g[0]]));
                } else if (matcher.GaveUp()) {
                    sep_locked = true;
                    LogLine("   swapchain: slots not told apart in %u samples (%u with a change) - keeping the first guess", matcher.samples, matcher.intervals);
                    char why[320];
                    matcher.Describe(why, sizeof(why));
                    LogLine("   swapchain: %s", why);
                    /* the cN above, and the guess streamed meanwhile */
                    for (u32 c0 = 0; c0 < ncand; c0 += 10) {
                        char line[240];
                        int len = std::snprintf(line, sizeof(line), "   swapchain: c%u-:", c0);
                        for (u32 c = c0; c < ncand && c < c0 + 10 && len > 0 && static_cast<size_t>(len) < sizeof(line); ++c) {
                            len += std::snprintf(line + len, sizeof(line) - len, " %llx", static_cast<unsigned long long>(cand[c]));
                        }
                        LogLine("%s", line);
                    }
                    LogLine("   swapchain: streaming slot 0-%u from c%u c%u c%u", nslots - 1, slot_cand[0], nslots > 1 ? slot_cand[1] : 0, nslots > 2 ? slot_cand[2] : 0);
                }
            }

            bool SetGeometry(const GameSurface &g, const char *who) {
                if (g.num_slots == 0 || g.buf_size == 0 || g.width == 0 || g.height == 0) {
                    LogLine("   %s: no buffer geometry recorded for this game", who); return false;
                }
                if (g.layout != 3) {
                    LogLine("   %s: swapchain layout %u is not block-linear - not supported", who, g.layout); return false;
                }
                /* v0.1.1b: up to the 1080p slot plus the spare stage after it in
                 * g_ind_buf (32-row blocks make a 1080p buffer 9.8 MB, Run AE) */
                if (g.buf_size > MaxSlotBytes || g.width > 1920 || g.height > 1088) {
                    LogLine("   %s: buffer %ux%u, %u B - larger than %zu B, not supported", who, g.width, g.height, g.buf_size, MaxSlotBytes); return false;
                }
                for (u32 k = 0; k < 8; ++k) { slot_off[k] = g.slot_offset[k]; slot_nv[k] = g.slot_nvmap[k]; }
                nv_obj = g.nvmap_id;
                nslots = g.num_slots;
                /* one nvmap object per slot (Smash, Minecraft): their ids differ */
                sep_layout = false;
                for (u32 k = 1; k < g.num_slots && k < 8; ++k) { if (g.slot_nvmap[k] != g.slot_nvmap[0]) { sep_layout = true; } }
                buf_bytes = g.buf_size;
                /* MK8's A8B8G8R8 surface reads correctly as the VIC's
                 * A8R8G8B8 (M36/M83: R,G,B,A in memory); the same is assumed
                 * for any other format and said in the log */
                /* NvColorFormat A8R8G8B8 (0x100d12120) is B, G, R, A in memory.
                 * v0.7.20 (#50): read as the VIC's A8R8G8B8 like MK8's, with red
                 * and blue swapped in the colour matrix - the VIC's A8B8G8R8 takes
                 * alpha from the first byte (ovl2), and RE4, Yo-kai Watch 4,
                 * Wreckfest and Persona 4 streamed solid red */
                /* v0.7.20.1: and X8R8G8B8 (0x10ad12120), the same bytes with no alpha */
                const bool bgra = g.color_format == 0x100d12120ull || g.color_format == 0x10ad12120ull;
                /* v0.7.17: libnx's RGB565 framebuffer (DBI, #42): read as 32-bit, the picture came out garbled */
                const bool rgb565 = g.color_format == 0x10a881210ull;
                const bool known_fmt = g.color_format == 0x100532120ull || g.color_format == 0x10a532120ull /* X8B8G8R8: the homebrew menu */ || bgra;
                src = SrcDesc{ g.width, g.height, g.stride_px, vic::BLK_KIND_GENERIC_16Bx2, g.block_h_log2,
                               rgb565 ? vic::PIXFMT_B5G6R5 : vic::PIXFMT_A8R8G8B8, vic::CACHE_WIDTH_64Bx4, g.width, g.height };
                src.bgra = bgra;
                mk8_layout = g.width == 1920 && g.height == 1080 && g.stride_px == 1920 && g.block_h_log2 == 4;
                size_check_ok = g.width == 1920 && g.height == 1080 && g.stride_px >= 1920 && g.block_h_log2 <= 5;
                LogLine("   %s: game swapchain %ux%u stride %u px, block height 2^%u, %u slot(s) of %u B, format %#llx%s",
                        who, g.width, g.height, g.stride_px, g.block_h_log2, nslots, buf_bytes,
                        static_cast<unsigned long long>(g.color_format), known_fmt ? "" : rgb565 ? " (16-bit RGB565)" : " (not MK8's - colours unverified)");
                return true;
            }

            ~NvfSession() {
                if (efd_open && !keep_open) {
                    if (x.enc != 0) { UnmapCmdBuffer(x.efd, x.ah); }
                    NvClose(x.efd);
                }
                if (arena_vic != 0) { UnmapCmdBuffer(vfd, x.ah); }
                if (slot_vic != 0) { UnmapCmdBuffer(vfd, sh); }
                /* v0.7.10: unmapped everywhere - free the handles, so the
                 * capture region can go back to the system. Not when a job
                 * may still be in the channel (keep_open): the arena stays
                 * referenced and CaptureRelease keeps the memory. */
                if (!keep_open && nvfd != 0) {
                    if (x.ah != 0 && NvmapFree(nvfd, x.ah)) { --g_capture_handles; }
                    if (sh != 0 && NvmapFree(nvfd, sh)) { --g_capture_handles; }
                }
            }

            bool Open(u32 v, u32 nvmap_fd, u32 cmd, u32 vsp, u32 cfg, const char *who) {
                vfd = v; cmd_handle = cmd; vsyncpt = vsp; cfg_addr = cfg;
                if (g_engine_wedged) { LogLine("   %s: an earlier engine job never completed - not submitting", who); return false; }
                if (g_ind_buf == nullptr || g_ind_size < arena_base + arena_size || cfg_addr == 0) {
                    LogLine("   %s: capture region %zu KB, need %zu KB (cfg %#x) - not running",
                            who, g_ind_size / 1024, (arena_base + arena_size) / 1024, cfg_addr);
                    return false;
                }
                u32 si = 0;
                /* the slot copy, as the VIC sees it: one 1080p slot, or more for a
                 * larger buffer (v0.1.1b) */
                const u32 slot_map = static_cast<u32>(buf_bytes > FbSlotSize ? ((buf_bytes + 0xFFFu) & ~0xFFFu) : FbSlotSize);
                if (R_FAILED(NvmapOwn(nvmap_fd, g_ind_buf, slot_map, 0, std::addressof(sh), std::addressof(si), true))) {
                    LogLine("   %s: nvmap of the slot copy failed", who); return false;
                }
                nvfd = nvmap_fd;
                ++g_capture_handles;
                HoldDeviceZero(vfd);   /* v0.7.13.1 */
                MapCmdBuffer(vfd, sh, std::addressof(slot_vic), "nvf-slot", 0);
                if (slot_vic == 0) { LogLine("   %s: slot pin returned 0 - refusing", who); return false; }

                /* zeroed and flushed BEFORE any engine writes it, so no dirty
                 * line from the memset can be written back over engine output */
                x.a = g_ind_buf + arena_base;
                x.lay = lay;
                std::memset(x.a, 0, arena_size);
                if (Lay().idr_setup != nullptr) { std::memcpy(x.a + Lay().off_setup, Lay().idr_setup, 0x1000); }
                armDCacheFlush(x.a, arena_size);
                u32 aid = 0;
                if (R_FAILED(NvmapOwn(nvmap_fd, x.a, arena_size, 0, std::addressof(x.ah), std::addressof(aid), true))) {
                    LogLine("   %s: nvmap of the %u KB arena failed", who, arena_size / 1024); return false;
                }
                ++g_capture_handles;
                MapCmdBuffer(vfd, x.ah, std::addressof(arena_vic), "nvf-arena(vic)", 0);
                if (arena_vic == 0) { LogLine("   %s: arena pin (VIC) returned 0 - refusing", who); return false; }
                if (vic_only) {
                    LogLine("   %s: arena %u KB at +%zu KB; VIC sees it at %#x; picture %#x/%#x (no encoder)",
                            who, arena_size / 1024, arena_base / 1024, arena_vic, arena_vic + Lay().off_cur, arena_vic + Lay().off_cur_uv);
                    seen = g_queue_count.load(std::memory_order_relaxed);
                    return true;
                }

                u32 nverr = 0;
                if (R_FAILED(NvOpen("/dev/nvhost-msenc", std::addressof(x.efd), std::addressof(nverr))) || nverr != 0) {
                    LogLine("   %s: /dev/nvhost-msenc open FAILED nverr=%u", who, nverr); return false;
                }
                efd_open = true;
                {
                    struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
                    nverr = 0;
                    NvIoctl(x.efd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
                    x.esyncpt = gs.syncpt;
                }
                if (x.esyncpt == 0 || x.esyncpt == 12) { LogLine("   %s: msenc syncpt=%u - REFUSING", who, x.esyncpt); return false; }
                { struct { u32 fd; } sn = { nvmap_fd }; nverr = 0;
                  NvIoctl(x.efd, NvHostIocChannelSetNvmapFd, std::addressof(sn), sizeof(sn), std::addressof(nverr)); }
                MapCmdBuffer(x.efd, x.ah, std::addressof(x.enc), "nvf-arena(enc)", 0);
                if (x.enc == 0) { LogLine("   %s: arena pin (NVENC) returned 0 - refusing", who); return false; }
                LogLine("   %s: arena %u KB at +%zu KB; VIC sees it at %#x, NVENC at %#x (syncpt %u); picture %#x/%#x, bits %#x",
                        who, arena_size / 1024, arena_base / 1024, arena_vic, x.enc, x.esyncpt,
                        x.enc + Lay().off_cur, x.enc + Lay().off_cur_uv, x.enc + Lay().off_bits);
                seen = g_queue_count.load(std::memory_order_relaxed);
                return true;
            }

            /* M88: the game's queueBuffer carries an acquire fence: the GPU may
             * still be drawing the slot when the game queues it (the
             * compositor waits on the fence; we did not). Reading early gave
             * Run N's two artifacts - a horizontal seam where the new frame
             * met the slot's previous contents, and whole "old frames" (the
             * slot as it was 2-3 presents ago). Wait for every syncpoint in
             * the fence, polling nvhost-ctrl, at most 30 ms. */
            /* M95: something to do while the GPU finishes (collecting the
             * previous encode); called between polls until it returns true */
            EncodeIdleWork idle_work;
            /* The VIC job handed in early (VicEarly). A game whose GPU ends a
             * picture after its NEXT present (Paper Mario TTYD at 1080p on the
             * handheld screen: ~47 ms after the present, 33 ms a frame) had our
             * job land behind the console's job for that next picture, which
             * waits for the next picture's GPU work: 25-30 ms in the queue,
             * every frame (console latency 100-120 ms). Handed in when the next
             * present arrives, ours sits behind the console's job for the SAME
             * picture and runs right after it. */
            bool early_ok = false;         /* set per capture by the stream: reading in place, live */
            bool early_taken = false;      /* this capture's present is not drawn yet: early_fn/early_fence */
            bool vic_was_slow = false;     /* the last job waited in the queue: we are behind, skip ahead */
            u32 early_fn = 0;
            u64 early_fence[4] = {};
            u32 early_jobs = 0, early_redone = 0, early_skips = 0, early_bad_run = 0, early_off = 0;
            static constexpr u64 EarlyMinAgeNs = UINT64_C(17000000);   /* a refresh: the console has taken the present */
            /* only for a game that draws slower than ~40 fps. At 60 fps every
             * present is nearly a refresh old when the next one comes: a homebrew
             * game had pictures handed in early, and skipped, in its heavy
             * scenes - 47 of its 59 fps were sent. early_gap_ns: the time
             * between its presents, averaged */
            static constexpr u64 EarlyMinGapNs = UINT64_C(25000000);
            u64 early_gap_ns = 0, early_last_tick = 0;
            u32 early_last_count = 0;
            void EarlyNotePresent(u32 count, u64 tick) {
                const u32 n = count - early_last_count;
                if (early_last_tick != 0 && tick > early_last_tick && n >= 1 && n <= 8) {
                    const u64 gap = armTicksToNs(tick - early_last_tick) / n;
                    if (gap < UINT64_C(200000000)) { early_gap_ns = early_gap_ns == 0 ? gap : (early_gap_ns * 15 + gap) / 16; }
                }
                early_last_tick = tick;
                early_last_count = count;
            }
            bool EarlyAllowed() const { return early_ok && early_off == 0 && early_gap_ns >= EarlyMinGapNs; }
            void EarlyFailed() {
                ++early_redone;
                if (++early_bad_run >= 3) {
                    early_bad_run = 0;
                    early_off = 300;
                    LogLine("   early VIC: 3 jobs in a row ran before the picture was whole - off for 300 frames");
                }
            }
            bool early_poll = false;   /* v0.7.12 (PR #12): poll it while waiting for a present too */
            /* v0.7.21: poll it between the 2 MB pieces of a long read too. Run v0713-test3 (a heavy scene):
             * the read took 14 ms and the previous frame's encode, done after ~8, waited for the end of
             * the read, the VIC and the wait for it - a frame's age was 64 ms, 15 of them "->encoded" */
            bool mid_poll = false;
            u64 prev_read_ns = 0;      /* the last read without the collections inside it */
            u32 mid_collects = 0;
            u64 mid_poll_ns = 0;       /* the polls and collections inside the running read */
            u64 mid_poll_sum = 0;      /* the same, over all reads (the loop split of a window) */
            static constexpr u64 MidReadMinNs = UINT64_C(6000000);
            u64 last_flush_ns = 0;

            /* v0.7.1: was 30 ms. Pokemon Sword queues each frame ~20 ms
             * before its GPU work ends (SooraMaru's log: avg 18 ms, max 68,
             * 136 timeouts in 15 minutes), and a read past the timeout took
             * a picture the GPU was still drawing - the dot-grid frames in
             * fades and menu transitions. The GPU finishes in order, so a
             * longer wait only delays the stream; it never deadlocks it. */
            static constexpr u64 FenceTimeoutNs = UINT64_C(250000000);

            /* false: left before the fence was reached - a newer present than
             * `count` is there and this one is a refresh old (EarlyAllowed only) */
            bool WaitPresentFence(u32 n, const u64 fence[4], u32 count = 0, u64 tick = 0) {
                if (n == 0 || n > 4) { ++fence_unknown; return true; }
                const u32 cfd = CtrlFd();
                if (cfd == 0) { ++fence_unknown; return true; }
                const u64 t0 = armTicksToNs(armGetSystemTick());
                const bool may_leave = count != 0 && this->EarlyAllowed();
                bool timed_out = false, left = false;
                for (u32 k = 0; k < n && !left; ++k) {
                    const u64 f = fence[k];
                    const u32 id = static_cast<u32>(f >> 32), want = static_cast<u32>(f);
                    if (id == 0xFFFFFFFFu || id >= 192) { continue; }   /* an unused entry */
                    for (;;) {
                        struct { u32 id; u32 value; } r = { id, 0 };
                        u32 e = 0;
                        if (R_FAILED(NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e))) || e != 0) { break; }
                        if (static_cast<s32>(r.value - want) >= 0) { break; }
                        if (armTicksToNs(armGetSystemTick()) - t0 > FenceTimeoutNs) { timed_out = true; break; }
                        if (may_leave && static_cast<s32>(g_queue_count.load(std::memory_order_acquire) - count) > 0 &&
                            armTicksToNs(armGetSystemTick() - tick) >= EarlyMinAgeNs) { left = true; break; }
                        if (idle_work.Poll()) { continue; }
                        os::SleepThread(TimeSpan::FromMicroSeconds(250));
                    }
                }
                const u64 w = armTicksToNs(armGetSystemTick()) - t0;
                ++fence_waits;
                fence_wait_sum += w;
                if (w > fence_wait_max) { fence_wait_max = w; }
                if (timed_out) { ++fence_timeouts; }
                return !left;
            }

            /* M96: 1 = every syncpoint reached, 0 = the GPU is still drawing,
             * -1 = no readable fence (treated as done, as M88 did) */
            static int FenceState(u32 n, const u64 fence[4]) {
                if (n == 0 || n > 4) { return -1; }
                const u32 cfd = CtrlFd();
                if (cfd == 0) { return -1; }
                for (u32 k = 0; k < n; ++k) {
                    const u32 id = static_cast<u32>(fence[k] >> 32), want = static_cast<u32>(fence[k]);
                    if (id == 0xFFFFFFFFu || id >= 192) { continue; }
                    struct { u32 id; u32 value; } r = { id, 0 };
                    u32 e = 0;
                    if (R_FAILED(NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e))) || e != 0) { return -1; }
                    if (static_cast<s32>(r.value - want) < 0) { return 0; }
                }
                return 1;
            }

            struct PresentSnap { u32 count; s32 slot; u32 fence_n; u64 fence[4]; u64 tick; u32 transform; u32 crop; u32 crop_c; u32 crop_o; u32 crop_ow; };

            /* present c from the ring; false if it was overwritten (8+ behind) */
            static bool ReadPresent(u32 c, PresentSnap *out) {
                PresentRec &r = g_present_ring[c % PresentRingSize];
                for (u32 tries = 0; tries < 8; ++tries) {
                    const u32 s1 = r.seq.load(std::memory_order_acquire);
                    if (s1 & 1) { continue; }
                    out->count   = r.count.load(std::memory_order_relaxed);
                    out->slot    = r.slot.load(std::memory_order_relaxed);
                    out->fence_n = r.fence_n.load(std::memory_order_relaxed);
                    for (u32 k = 0; k < 4; ++k) { out->fence[k] = r.fence[k].load(std::memory_order_relaxed); }
                    out->tick    = r.tick.load(std::memory_order_relaxed);
                    out->transform = r.transform.load(std::memory_order_relaxed);
                    out->crop    = r.crop.load(std::memory_order_relaxed);
                    out->crop_c  = r.crop_c.load(std::memory_order_relaxed);
                    out->crop_o  = r.crop_o.load(std::memory_order_relaxed);
                    out->crop_ow = r.crop_ow.load(std::memory_order_relaxed);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (r.seq.load(std::memory_order_relaxed) == s1) { return out->count == c; }
                }
                return false;
            }

            /* M96: how each capture chose its present */
            u32 pick_ready = 0, pick_waited = 0, pick_legacy = 0;

            /* M96: read in 2 MB pieces. One 8 MB ReadDebugProcessMemory holds
             * the game's page-table lock for the whole ~8.5 ms copy
             * (KPageTableBase::ReadDebugMemory); pieces let the game in
             * between. A few extra SVCs, microseconds. */
            static constexpr u32 ReadPiece = 0x200000;

            /* wait for a new present (M88: up to 50 ms, so a 30 fps game is not
             * re-sent at ~45 fps), then its fence, then read the slot.
             *
             * M96: which present. M89 took the LATEST queued one and waited on
             * its fence; when the game queues ahead of the GPU (MK8 at 1080p)
             * that skipped the finished frame before it and waited ~5 ms for
             * the next (Run V: fence avg 6.7 ms, 2246 of ~11300 presents
             * skipped, 47 fps). Now: the newest present since the last capture
             * whose fence has been reached; if none has, the OLDEST one - the
             * GPU finishes presents in order, so that is the next to be done.
             * The slot is safe to read: a finished present stays on screen or
             * queued until the one after it is drawn, and its slot can only be
             * drawn into again after the present after THAT. */
            bool SlotMayBeReused(u32 c) const {
                PresentSnap next;
                if (!ReadPresent(c + 1, std::addressof(next))) { return false; }
                if (FenceState(next.fence_n, next.fence) != 1) { return false; }
                return nslots <= 2 || g_queue_count.load(std::memory_order_acquire) - c >= nslots - 1;
            }

            /* v0.7.3: before the first frame of a buffer set the matcher has
             * not seen, watch presents go by - every one, in order, once its
             * fence is reached - until it matches or sees a still picture, for
             * up to 2.5 s. Sonic Frontiers keeps both slots 32 MB into one
             * large object: the first guess was another region and the first
             * ~0.75 s of the stream (22 frames at 30 fps) was noise. */
            void HoldForMatch(::ams::svc::Handle dbg) {
                if (hold_done || !sep || sep_locked || still_guessed || guess_trusted) { return; }
                hold_done = true;
                /* only the slots themselves left to tell apart: their order is all
                 * that is open (Super Mario Galaxy and Sunshine: 0 and 1 swapped),
                 * a moving picture shows it within 24 frames */
                const u64 max_ns = chain_display && ncand == nslots ? UINT64_C(1200000000) : UINT64_C(2500000000);
                const u64 t0 = armTicksToNs(armGetSystemTick());
                u32 c = g_queue_count.load(std::memory_order_acquire);
                /* not while an applet waits for our memory: it starts after 1.5 s
                 * whether it is back or not (Super Mario Galaxy opened OfflineWeb
                 * just as this began, and got it with 0.1 s to spare) */
                while (!sep_locked && !still_guessed && !g_applet_needs_memory.load(std::memory_order_relaxed) && armTicksToNs(armGetSystemTick()) - t0 < max_ns) {
                    if (g_queue_count.load(std::memory_order_acquire) == c) { os::SleepThread(TimeSpan::FromMilliSeconds(1)); continue; }
                    ++c;
                    PresentSnap p;
                    if (!ReadPresent(c, std::addressof(p))) { c = g_queue_count.load(std::memory_order_acquire); continue; }   /* fell behind the ring */
                    for (u32 w = 0; w < 100 && FenceState(p.fence_n, p.fence) == 0; ++w) { os::SleepThread(TimeSpan::FromMicroSeconds(500)); }
                    this->Calibrate(dbg, p.count, p.slot);
                }
                held_ms = static_cast<u32>((armTicksToNs(armGetSystemTick()) - t0) / 1000000);
                LogLine("   swapchain: the first frame waited %u ms for the slot match (%s)", held_ms,
                        sep_locked ? "matched" : still_guessed ? "a still picture" : "not yet - streaming the first guess");
                seen = g_queue_count.load(std::memory_order_acquire) - 1;   /* the latest present is new */
            }

            bool Capture(::ams::svc::Handle dbg, u64 slot_base, u64 *read_ns, u32 *sig, u32 *dropped = nullptr) {
                this->HoldForMatch(dbg);
                early_taken = false;
                if (early_off != 0) { --early_off; }
                /* with an encode in flight, look as often as WaitPresentFence does:
                 * at 1 ms a finished frame waited ~0.5 ms for the next look */
                const u64 spin_t0 = armTicksToNs(armGetSystemTick());
                while (g_queue_count.load(std::memory_order_acquire) == seen && armTicksToNs(armGetSystemTick()) - spin_t0 < UINT64_C(50000000)) {
                    if (early_poll) { idle_work.Poll(); }
                    os::SleepThread(TimeSpan::FromMicroSeconds(early_poll && idle_work.fn != nullptr ? 250 : 1000));
                }
                for (u32 retry = 0; ; ) {
                /* collect before picking a slot: the USB send can block, so
                 * never in the middle of a framebuffer copy (PR #12) */
                if (early_poll) { idle_work.Poll(); }
                const u32 qnow = g_queue_count.load(std::memory_order_acquire);
                if (qnow == seen) { break; }
                {
                    const u32 back = qnow - seen;
                    const u32 lo = back > PresentRingSize - 2 ? qnow - (PresentRingSize - 2) : seen;   /* candidates (lo, qnow] */
                    PresentSnap pick = {}, oldest = {};
                    bool have_pick = false, have_oldest = false;
                    for (u32 c = qnow; c != lo; --c) {
                        PresentSnap p;
                        if (!ReadPresent(c, std::addressof(p))) { continue; }
                        if (FenceState(p.fence_n, p.fence) != 0) { pick = p; have_pick = true; break; }
                        oldest = p; have_oldest = true;
                    }
                    if (!have_pick && have_oldest) {
                        early_taken = !this->WaitPresentFence(oldest.fence_n, oldest.fence, oldest.count, oldest.tick);
                        pick = oldest; have_pick = true;
                        ++pick_waited;
                    } else if (have_pick && have_oldest && vic_was_slow && this->EarlyAllowed() && oldest.fence_n >= 1 && oldest.fence_n <= 4) {
                        /* behind: the drawn one would wait in the queue for the
                         * next one's GPU work anyway - take the next one, early */
                        pick = oldest;
                        early_taken = true;
                        ++early_skips;
                        ++fence_waits;
                        ++pick_waited;
                    } else if (have_pick) {
                        ++fence_waits;     /* a wait of 0, so the average stays per capture */
                        ++pick_ready;
                    }
                    if (have_pick) {
                        if (dropped != nullptr && pick.count - seen > 1) { *dropped += pick.count - seen - 1; }
                        seen = pick.count;
                        present_tick = pick.tick;
                        this->EarlyNotePresent(pick.count, pick.tick);
                        present_flip = pick.transform & 3;
                        cap_crop = pick.crop;
                        cap_crop_c = pick.crop_c;
                        cap_crop_o = pick.crop_o;
                        cap_crop_ow = pick.crop_ow;
                        const s32 slot = pick.slot;
                        if (early_taken) { early_fn = pick.fence_n; for (u32 k = 0; k < 4; ++k) { early_fence[k] = pick.fence[k]; } }
                        if (InPlace(dbg, slot_base, slot, pick.count, read_ns, sig)) { return true; }
                        /* copied after all: only a picture that is whole */
                        if (early_taken) { early_taken = false; this->WaitPresentFence(pick.fence_n, pick.fence); }
                        this->Calibrate(dbg, pick.count, slot);
                        if (!this->ReadSlot(dbg, this->SlotAddr(slot_base, slot), read_ns, sig)) { return false; }
                        /* v0.7.1: the slot is the game's again once the present
                         * after it is on screen - and that needs its fence. If
                         * it was reached before the read ended (a slow read, a
                         * double-buffered game), the read may hold some of the
                         * NEXT picture: take that newer one instead. Triple
                         * buffering needs two presents queued after ours. */
                        if (retry < 2 && SlotMayBeReused(pick.count) && ChangedSinceRead(dbg)) {
                            ++reread;
                            ++retry;
                            continue;
                        }
                        return true;
                    }
                }
                break;
                }
                /* Seeded Album/SwitchU at boot: no binder presents - content-sync.
                 * Never encode a torn copy (viewer keeps last good frame). */
                if (g_album_seed_no_binder.load(std::memory_order_relaxed) && nslots >= 2) {
                    for (;;) {
                        if (!g_album_seed_no_binder.load(std::memory_order_relaxed) &&
                            g_queue_count.load(std::memory_order_acquire) != seen) {
                            break;   /* binders - fence path below */
                        }
                        const s32 picked = this->PickSeededPresent(dbg, slot_base);
                        if (picked < 0) { break; }
                        present_tick = armGetSystemTick();
                        this->Calibrate(dbg, seen, picked);
                        if (!this->ReadSlot(dbg, this->SlotAddr(slot_base, picked), read_ns, sig)) { return false; }
                        if (!this->SeedTorn(dbg)) {
                            ++pick_seeded;
                            seed_last_slot = picked;
                            return true;
                        }
                        ++seed_reread;
                        ++seed_dropped;
                        /* Align toward a blanking-sized gap after repeated tears */
                        os::SleepThread(TimeSpan::FromMilliSeconds((seed_dropped % 8u) == 0u ? 16 : 2));
                    }
                }
                ++pick_legacy;
                /* M89: slot and fence as ONE snapshot, taken before the wait.
                 * M88 waited on the fence and only then read the slot; a
                 * present landing during the wait (avg 5.7 ms in MK8) swapped
                 * in a newer slot the GPU had not finished - still holding
                 * the picture from three presents back. Run O: 17 frames in
                 * 3000 matching the frame two before them (A, B, A, B). */
                u32 now = 0, fn = 0;
                u64 fence[4] = {};
                s32 slot = -1;
                for (u32 tries = 0; tries < 8; ++tries) {
                    const u32 s1 = g_queue_seq.load(std::memory_order_acquire);
                    if (s1 & 1) { continue; }
                    now  = g_queue_count.load(std::memory_order_acquire);
                    slot = g_queue_slot.load(std::memory_order_relaxed);
                    fn   = g_queue_fence_n.load(std::memory_order_relaxed);
                    for (u32 k = 0; k < 4; ++k) { fence[k] = g_queue_fence[k].load(std::memory_order_relaxed); }
                    present_tick = g_queue_tick.load(std::memory_order_relaxed);
                    present_flip = g_queue_transform.load(std::memory_order_relaxed) & 3;
                    cap_crop = g_queue_crop_origin0.load(std::memory_order_relaxed) ? g_queue_crop_wh.load(std::memory_order_relaxed) : 0;
                    cap_crop_c = g_queue_crop_c.load(std::memory_order_relaxed);
                    cap_crop_o = g_queue_crop_o.load(std::memory_order_relaxed);
                    cap_crop_ow = g_queue_crop_ow.load(std::memory_order_relaxed);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (g_queue_seq.load(std::memory_order_relaxed) == s1) { break; }
                }
                if (now != seen) { this->WaitPresentFence(fn, fence); }
                if (dropped != nullptr && now - seen > 1) { *dropped += now - seen - 1; }
                seen = now;
                this->Calibrate(dbg, now, slot);
                return this->ReadSlot(dbg, this->SlotAddr(slot_base, slot), read_ns, sig);
            }

            /* v0.7.3, from WillMidia's PR #4: did the slot change after it
             * was copied? Eight 64-byte samples of the slot against the copy -
             * the cheap confirmation before a re-read (SlotMayBeReused only
             * knows the slot MAY be the game's again: Smash's menus re-read
             * 78 frames in one session, each a full copy). */
            u64 last_read = 0;
            u32 logo_serial = 0;   /* the screen capture in g_ind_buf (UiLogoAt) */

            bool ChangedSinceRead(::ams::svc::Handle dbg) const {
                for (u32 k = 0; k < 8; ++k) {
                    const u64 off = CornerFast() ? static_cast<u64>(k % CornerBlockRows) * FbBlockRow + ((static_cast<u64>(k) * 0x2340u % CornerBlockRowBytes) & ~UINT64_C(63))
                                           : ((static_cast<u64>(last_read_bytes) / 8 * k + 1024) & ~UINT64_C(63));
                    alignas(64) u8 b[64];
                    if (!DbgRead(dbg, b, last_read + off, sizeof(b))) { return false; }
                    if (std::memcmp(b, g_ind_buf + off, sizeof(b)) != 0) { return true; }
                }
                return false;
            }

            /* Seed path: denser than ChangedSinceRead - catch mid-copy reclaim
             * that only touched the middle of a 720p slot. */
            bool SeedTorn(::ams::svc::Handle dbg) const {
                if (last_read == 0 || last_read_bytes < 64 || g_ind_buf == nullptr) { return true; }
                for (u32 k = 0; k < 24; ++k) {
                    const u64 off = ((static_cast<u64>(last_read_bytes) / 24 * k + 1536) & ~UINT64_C(63));
                    if (off + 64 > last_read_bytes) { continue; }
                    alignas(64) u8 b[64];
                    if (!DbgRead(dbg, b, last_read + off, sizeof(b))) { return true; }
                    if (std::memcmp(b, g_ind_buf + off, sizeof(b)) != 0) { return true; }
                }
                return false;
            }

            /* v0.7.13: a surface other than 1920x1080 is read only down to the
             * last block row holding what the game shows - SMO handheld: 6 of
             * its 8 (768 of 900 rows), a quarter less to copy. The rows below
             * stay stale in g_ind_buf; the VIC never samples them. */
            u32 ReadBytes() const {
                if (size_check_ok) { return buf_bytes; }
                const u32 rows = PresentRect(src, cap_crop) & 0xFFFF;
                const u32 blk_rows = 8u << src.blk_h_log2;
                const u32 row_bytes = src.stride_px * 4;
                const u64 blk_bytes = static_cast<u64>(row_bytes) * blk_rows;
                if (row_bytes % 64 != 0 || blk_bytes == 0 || buf_bytes % blk_bytes != 0) { return buf_bytes; }
                const u64 n = (static_cast<u64>(rows) + blk_rows - 1) / blk_rows * blk_bytes;
                return n < buf_bytes ? static_cast<u32>(n) : buf_bytes;
            }

            /* this session's nvmap object for slot k, 0 when unknown. The
             * session's own geometry, not g_game_surface: ip1 streamed garbage
             * on the HOME menu with the game suspended - it converted the
             * game's buffers in the HOME menu's layout */
            u32 InPlaceId(s32 k) const {
                if (k < 0 || static_cast<u32>(k) >= nslots || k >= 8) { return 0; }
                return slot_nv[k] != 0 ? slot_nv[k] : nv_obj;
            }

            /* v0.7.25 test: no copy - a 64-byte read says the game is still
             * there, and Vic() converts the slot where it is */
            bool InPlace(::ams::svc::Handle dbg, u64 slot_base, s32 slot, u32 count, u64 *read_ns, u32 *sig) {
                ip_slot = -1;
                if (UiLogoAt(slot_base)) { return false; }
                if (!ip_ready || ip_hold || InPlaceId(slot) == 0) { return false; }
                /* v0.7.27 (#57): the VIC cannot read at 0 - look once where the
                 * object of a slot at its start sits, before its first frame */
                if (slot_off[slot] == 0 && InPlaceId(slot) != ip_checked_id && InPlaceId(slot) != ip_zero_id) {
                    const u32 id = InPlaceId(slot);
                    ip_checked_id = id;
                    struct { u32 id; u32 handle; } a = { id, 0 };
                    u32 nverr = 0, iova = 1;
                    if (R_SUCCEEDED(NvIoctl(nvfd, NvmapIocFromId, std::addressof(a), sizeof(a), std::addressof(nverr))) && nverr == 0 && a.handle != 0) {
                        if (MapCmdBuffer(vfd, a.handle, std::addressof(iova), nullptr, 0)) { UnmapCmdBuffer(vfd, a.handle); }
                        NvmapDropRef(nvfd, a.handle);
                    }
                    if (iova == 0) {
                        ip_zero_id = id;
                        LogLine("   in place: nvmap id %u sits at device address 0 - its first slot is copied, the others read in place", id);
                    }
                }
                if (ip_zero_id != 0 && InPlaceId(slot) == ip_zero_id && slot_off[slot] == 0) { return false; }
                const u64 t0 = armTicksToNs(armGetSystemTick());
                alignas(64) u8 probe[64];
                if (!DbgRead(dbg, probe, slot_base, sizeof(probe))) { return false; }   /* the copy path says why */
                ip_slot = slot;
                last_flush_ns = 0;             /* nothing copied, nothing flushed */
                *sig = count;
                *read_ns = armTicksToNs(armGetSystemTick()) - t0;
                return true;
            }

            bool ReadSlot(::ams::svc::Handle dbg, u64 base, u64 *read_ns, u32 *sig) {
                const u64 t0 = armTicksToNs(armGetSystemTick());
                const bool same_place = last_read == base;
                last_read = base;
                mid_poll_ns = 0;
                /* v0.7.14: never past the capture region (the first frame is
                 * read before Open checks the region's size) */
                {
                    const size_t need = CornerFast() ? (CornerBlockRows - 1) * static_cast<size_t>(FbBlockRow) + CornerBlockRowBytes
                                                     : static_cast<size_t>(ReadBytes());
                    if (g_ind_buf == nullptr || need > g_ind_size) {
                        static bool said = false;
                        if (!said) { LogLine("   slot read of %zu KB refused: the capture region is %zu KB", need / 1024, g_ind_size / 1024); said = true; }
                        return false;
                    }
                }
                if (UiLogoAt(base)) {   /* a screen capture: decoded here in place of the copy */
                    if (!same_place || logo_serial != UiLogoSerial()) {
                        logo_serial = UiLogoDecode(g_ind_buf);
                        armDCacheFlush(g_ind_buf, ReadBytes());
                    }
                    *sig = logo_serial;
                    *read_ns = armTicksToNs(armGetSystemTick()) - t0;
                    return true;
                }
                if (CornerFast()) {
                    for (u32 br = 0; br < CornerBlockRows; ++br) {
                        u8 *dst = g_ind_buf + br * FbBlockRow;
                        if (!DbgRead(dbg, dst, base + br * FbBlockRow, CornerBlockRowBytes)) {
                            return false;
                        }
                        armDCacheFlush(dst, CornerBlockRowBytes);
                    }
                } else {
                    const u32 bytes = ReadBytes();
                    last_read_bytes = bytes;
                    const bool mid = mid_poll && prev_read_ns >= MidReadMinNs;
                    for (u32 off = 0; off < bytes; off += ReadPiece) {
                        const u32 n = bytes - off < ReadPiece ? bytes - off : ReadPiece;
                        if (!DbgRead(dbg, g_ind_buf + off, base + off, n)) {
                            return false;
                        }
                        if (mid && off + n < bytes && idle_work.fn != nullptr) {
                            const u64 tp = armTicksToNs(armGetSystemTick());
                            const bool sent_it = idle_work.Poll();
                            const u64 dp = armTicksToNs(armGetSystemTick()) - tp;
                            mid_poll_ns += dp; mid_poll_sum += dp;
                            if (sent_it) { ++mid_collects; }
                        }
                    }
                    const u64 tf = armTicksToNs(armGetSystemTick());
                    armDCacheFlush(g_ind_buf, bytes);
                    last_flush_ns = armTicksToNs(armGetSystemTick()) - tf;
                }
                u32 h = 0;
                for (u32 k = 0; k < 8192; k += 8) { h = h * 31u + g_ind_buf[k]; }
                *sig = h;
                const u64 total = armTicksToNs(armGetSystemTick()) - t0;
                *read_ns = total > mid_poll_ns ? total - mid_poll_ns : total;
                mid_poll_ns = 0;
                prev_read_ns = *read_ns;
                return true;
            }

            /* after the first full capture: handheld content -> corner mode */
            void Decide(const char *who) {
                if (!size_check_ok) {
                    corner = false;
                    LogLine("   %s: the VIC converts the whole %ux%u picture to 1280x720", who, src.w, src.h);
                    return;
                }
                u32 samples = 0;
                corner = SlotContentIs720(g_ind_buf, std::addressof(samples), src.stride_px, src.blk_h_log2);
                /* v0.7.3: a size check just restarted the stream - its finding
                 * stands (the first frame alone cannot see old docked content) */
                if (g_size_hint.corner >= 0 && g_size_hint.pid == g_app_pid.load(std::memory_order_relaxed) && g_size_hint.gen == g_game_surface.generation) {
                    if ((g_size_hint.corner != 0) != corner) {
                        LogLine("   %s: the last check found a %s picture - starting at that size", who, g_size_hint.corner ? "720p" : "1080p");
                    }
                    corner = g_size_hint.corner != 0;
                }
                /* v0.7.9: a game whose crop follows its mode - its crop decides */
                {
                    const u64 pid = g_app_pid.load(std::memory_order_relaxed);
                    const u32 crop = g_queue_crop_wh.load(std::memory_order_relaxed);
                    if (pid != 0 && g_crop_full_pid.load(std::memory_order_relaxed) == pid && crop != 0) {
                        const bool small = (crop >> 16) <= 1280 && (crop & 0xFFFF) <= 720;
                        if (small != corner) { LogLine("   %s: the game's picture size is %ux%u - starting at that size", who, crop >> 16, crop & 0xFFFF); }
                        corner = small;
                    }
                }
                if (corner) { src.rect_w = NvfW; src.rect_h = NvfH; }
                LogLine("   %s: content %s (%u samples outside the top-left 1280x720 %s) -> %s",
                        who, corner ? "1280x720 (handheld)" : "1920x1080 (docked)", samples, corner ? "all zero" : "not all zero",
                        corner ? (mk8_layout ? "the VIC converts the corner 1:1; later frames read only its 3.9 MB" : "the VIC converts the corner 1:1")
                               : "the VIC scales it to 1280x720");
            }

            /* v0.7.13: a surface other than 1920x1080 - the VIC samples only
             * what the game presents. Super Mario Odyssey draws into 1600x900
             * and presents its top-left 1280x720 in handheld (the whole 1600x900
             * docked); scaling the whole surface left the picture in the top-left
             * 80% of the stream (creeper3010, #7). Followed on every frame, so a
             * docked/handheld switch follows too. Only a 16:9 crop from (0,0)
             * that fits the surface: 1920x1080 surfaces keep the size check
             * (Smash presents 1280x720 while drawing 1920x1080). */
            u32 crop_used = 0;
            u32 cap_crop = 0;          /* v0.7.13: the captured present's crop (PresentRec::crop) */
            u32 cap_crop_c = 0;        /* v0.7.16: ... when it sits in the middle (PresentRec::crop_c) */
            u32 cap_crop_o = 0;        /* v0.7.20: ... when it sits elsewhere: x << 16 | y (PresentRec::crop_o) */
            u32 cap_crop_ow = 0;       /*          and its w << 16 | h, 0: not */
            u32 offset_frames = 0;
            u32 last_read_bytes = 0;   /* v0.7.13: how much of the slot ReadSlot copied */
            /* crop: the captured present's (cap_crop) */
            static u32 PresentRect(const SrcDesc &d, u32 crop) {
                const u32 cw = crop >> 16, ch = crop & 0xFFFF;
                const bool ok = crop != 0
                             && cw >= 320 && ch >= 180 && cw <= d.w && ch <= d.h
                             && (cw * 9 > ch * 16 ? cw * 9 - ch * 16 : ch * 16 - cw * 9) <= cw * 9 / 50;
                return ok ? crop : (d.w << 16 | d.h);
            }
            void CropToPresent(SrcDesc &d) {
                const u32 use = PresentRect(d, cap_crop);
                if (use != crop_used) {
                    if (crop_used != 0 || use != (d.w << 16 | d.h)) {
                        LogLine("   nvf: the game presents %ux%u of its %ux%u picture - the VIC %s", use >> 16, use & 0xFFFF, d.w, d.h,
                                use == (d.w << 16 | d.h) ? "converts all of it" : "converts only that part");
                    }
                    crop_used = use;
                }
                d.rect_w = use >> 16;
                d.rect_h = use & 0xFFFF;
            }

            /* v0.7.15: dynamic resolution on a 1920x1080 surface - Super Mario
             * Galaxy draws 992x704 ... 1280x720 into the handheld corner (and
             * less than 1920x1080 docked) and presents just that part, which
             * the screen stretches; the rest of the slot holds older, bigger
             * frames (stripes at the right and the bottom of the stream). The
             * VIC samples only the present's crop, scaled to the whole stream.
             * Only a crop inside what the size check picked, smaller than it,
             * of a sane shape (1.2 to 2.4 wide per tall): Smash presents
             * 1280x720 while drawing 1920x1080, so exactly 1280x720 is left
             * to the size check. 0: no such crop. */
            /* v0.7.16: who scales it. The PC viewer does, better: the VIC here
             * has no filter table (FilterLength 2 came out "very blurry",
             * ovl4), so its stretch is blocky, and with the crop changing every
             * frame the textures shimmer (video, 1080p). For the viewer the
             * picture stays 1:1 - as sharp as before - and the crop goes in
             * the frame's header (dyn_out); the viewer shows only that part,
             * scaled with its own filter / FSR. A webcam (UVC) cannot be told:
             * there the VIC scales (dyn_vic). */
            bool dyn_vic = true;
            u32 dyn_out = 0;           /* this frame's crop in stream pixels (w << 16 | h), 0: the whole picture */
            bool dyn_center = false;   /* v0.7.16: ... in the middle of the picture, not from its top left */
            u32 center_frames = 0;     /* v0.7.16: frames sent with a centred crop this session */
            u32 dyn_frames = 0;        /* frames sampled through a dynamic crop this session */
            u32 dyn_min = 0, dyn_max = 0;   /* their smallest and biggest crop (w << 16 | h), for the log */
            static u32 DynamicRect(const SrcDesc &d, u32 crop) {
                const u32 cw = crop >> 16, ch = crop & 0xFFFF;
                const bool ok = crop != 0 && cw >= 320 && ch >= 180
                             && cw <= d.rect_w && ch <= d.rect_h && (cw < d.rect_w || ch < d.rect_h)
                             && !(cw == 1280 && ch == 720)
                             && cw * 10 >= ch * 12 && cw * 10 <= ch * 24;
                return ok ? crop : 0;
            }
            /* v0.7.16: Kingdom Hearts presents a part in the MIDDLE of its
             * surface - (96,54)-(1824,1026) down to (480,270)-(1440,810) as it
             * zooms in, and the screen shows only that part, stretched; the
             * rest of the slot is old picture (the glitch at the edges). The
             * whole surface is still converted 1:1; the viewer is told the
             * middle part (header bit 6 with the crop) and shows only that. */
            void CropCentered(SrcDesc &d, const OutDesc &out) {
                if (dyn_out != 0 || cap_crop_c == 0 || d.rect_w != d.w || d.rect_h != d.h) { return; }
                const u32 cw = cap_crop_c >> 16, ch = cap_crop_c & 0xFFFF;
                if (cw < 320 || ch < 180 || cw > d.w || ch > d.h) { return; }
                /* v0.7.17: a viewer that does not draw crops (no SFTC - an older
                 * viewer, the Android app, webcam mode): the VIC samples only the
                 * middle part and scales it to the whole stream picture. Before,
                 * the whole surface went out, old picture round the edges
                 * (Kingdom Hearts II with an older viewer). */
                if (dyn_vic) {
                    if (cw >= d.w && ch >= d.h) { return; }
                    if (center_frames++ == 0) {
                        LogLine("   nvf: the game presents a part in the middle of its %ux%u picture (%ux%u) - the VIC scales that part to the stream", d.w, d.h, cw, ch);
                    }
                    d.rect_x = (d.w - cw) / 2;
                    d.rect_y = (d.h - ch) / 2;
                    d.rect_w = cw;
                    d.rect_h = ch;
                    return;
                }
                const u32 ow = static_cast<u32>(static_cast<u64>(cw) * out.w / d.w) & ~1u;
                const u32 oh = static_cast<u32>(static_cast<u64>(ch) * out.h / d.h) & ~1u;
                if (ow == 0 || oh == 0 || (ow >= out.w && oh >= out.h)) { return; }
                if (center_frames++ == 0) {
                    LogLine("   nvf: the game presents a part in the middle of its %ux%u picture (%ux%u) - the viewer shows only that part", d.w, d.h, cw, ch);
                }
                dyn_out = ow << 16 | oh;
                dyn_center = true;
            }

            /* v0.7.20: the game presents a part that starts elsewhere than the
             * top-left corner and is not centred - Final Fantasy XII handheld:
             * its 1280x720 at (0,360) of a 1920x1080 surface. The VIC samples
             * just that part, whatever the viewer can crop (the stream's crop
             * flags only say "from the corner" or "in the middle"). */
            void CropOffset(SrcDesc &d) {
                if (dyn_out != 0 || cap_crop_ow == 0) { return; }
                const u32 x = cap_crop_o >> 16, y = cap_crop_o & 0xFFFF, w = cap_crop_ow >> 16, h = cap_crop_ow & 0xFFFF;
                if (w < 320 || h < 180 || x + w > d.w || y + h > d.h) { return; }
                if (offset_frames++ == 0) {
                    LogLine("   nvf: the game presents %ux%u at (%u,%u) of its %ux%u picture - the VIC converts that part", w, h, x, y, d.w, d.h);
                }
                d.rect_x = x;
                d.rect_y = y;
                d.rect_w = w;
                d.rect_h = h;
            }

            void CropDynamic(SrcDesc &d, const OutDesc &out) {
                dyn_out = 0;
                const u32 use = DynamicRect(d, cap_crop);
                if (use == 0) { return; }
                if (dyn_frames++ == 0) {
                    LogLine("   nvf: dynamic resolution - the game presents %ux%u of the %ux%u it was sized for; %s",
                            use >> 16, use & 0xFFFF, d.rect_w, d.rect_h,
                            dyn_vic ? "the VIC scales the presented part to the stream" : "the viewer shows only that part (the crop goes in each frame's header)");
                }
                const u32 area = (use >> 16) * (use & 0xFFFF);
                if (dyn_min == 0 || area < (dyn_min >> 16) * (dyn_min & 0xFFFF)) { dyn_min = use; }
                if (area > (dyn_max >> 16) * (dyn_max & 0xFFFF)) { dyn_max = use; }
                if (!dyn_vic) {
                    /* in the stream's pixels (the VIC may still scale the whole
                     * picture: 1080p to 720p), even for the 4:2:0 chroma */
                    const u32 ow = static_cast<u32>(static_cast<u64>(use >> 16) * out.w / d.rect_w) & ~1u;
                    const u32 oh = static_cast<u32>(static_cast<u64>(use & 0xFFFF) * out.h / d.rect_h) & ~1u;
                    if (ow != 0 && oh != 0 && (ow < out.w || oh < out.h)) { dyn_out = ow << 16 | oh; }
                    return;
                }
                d.rect_w = use >> 16;
                d.rect_h = use & 0xFFFF;
            }

            /* RGB -> BT.709 NV12, 16-row block-linear, into the arena */
            bool Vic(const char *stage, u32 cur = 0) {
                g_strip_src = src;
                g_strip_out = Lay().out;
                dyn_out = 0;
                dyn_center = false;
                /* v0.7.16: a viewer that never said it draws crops (SFTC) gets them scaled here */
                dyn_vic = g_uvc_mode || !g_viewer_crop.load(std::memory_order_relaxed);
                if (!size_check_ok) { CropToPresent(g_strip_src); }
                else { CropDynamic(g_strip_src, g_strip_out); }   /* v0.7.15 */
                CropCentered(g_strip_src, g_strip_out);             /* v0.7.16 */
                CropOffset(g_strip_src);                            /* v0.7.20 */
                g_strip_flip = present_flip;
                /* v0.7.14: the overlays showing now, over the game. On an
                 * upside-down present (flip-V: Doom, Paper Mario) they are
                 * stored and placed upside down, and the output flip rights
                 * them; not on a mirrored one (flip-H, 180 degrees) */
                BlendSlot ov[MaxOverlaySlots];
                u32 vx = 0, vy = 0, vw = g_strip_out.w, vh = g_strip_out.h;
                if (dyn_out != 0) {
                    /* the viewer shows only this part: from the corner, or in the middle */
                    vw = dyn_out >> 16;
                    vh = dyn_out & 0xFFFF;
                    if (dyn_center) { vx = ((g_strip_out.w - vw) / 2) & ~1u; vy = ((g_strip_out.h - vh) / 2) & ~1u; }   /* as the viewer's frame_crop */
                }
                const bool ovl_flip = present_flip == 2 && g_ovl_flip_ok;
                g_ovl_nslots = (present_flip == 0 || ovl_flip) && !UiLogoAt(last_read) ?   /* a screen capture has them already */
                                OverlaySlotsFor(g_strip_out, vx, vy, vw, vh, ovl_flip, ov) : 0;
                g_ovl_slots = g_ovl_nslots != 0 ? ov : nullptr;
                ON_SCOPE_EXIT { g_strip_flip = 0; g_ovl_slots = nullptr; g_ovl_nslots = 0; };
                JobCtx vc{ vfd, cmd_handle, vsyncpt, cfg_addr, arena_vic + (cur != 0 ? cur : Lay().off_cur), slot_vic, 0, 0, 0, 0, SelfSrc };
                vc.out_is_dst_buf = false;
                /* v0.7.25 test: the game's buffer itself, pinned for this job */
                u32 ip_h = 0, ip_iova = 0;
                bool mapped = false;
                if (ip_slot >= 0) {
                    const u32 id = InPlaceId(ip_slot);
                    struct { u32 id; u32 handle; } a = { id, 0 };
                    u32 nverr = 0;
                    const ::Result rc = NvIoctl(nvfd, NvmapIocFromId, std::addressof(a), sizeof(a), std::addressof(nverr));
                    if (R_SUCCEEDED(rc) && nverr == 0 && a.handle != 0) {
                        ip_h = a.handle;
                        mapped = MapCmdBuffer(vfd, ip_h, std::addressof(ip_iova), nullptr, 0);
                    }
                    const u64 at = static_cast<u64>(ip_iova) + slot_off[ip_slot];
                    /* v0.7.27 (#57): an object at device address 0 is fine for
                     * the slots after the first - SMO keeps its three in one
                     * object there, and v0.7.25-26 copied every frame of it */
                    if (mapped && at != 0 && at + buf_bytes <= UINT64_C(0x100000000)) {
                        vc.src_addr = static_cast<u32>(at);
                        ++ip_frames;
                        if (ip_logged < 3) {
                            ++ip_logged;
                            LogLine("   in place: slot %d, nvmap id %u -> VIC address %#x (+%#x)", ip_slot, id, ip_iova, slot_off[ip_slot]);
                        }
                    } else if (mapped && at == 0) {
                        /* this slot only: copied from the next frame on (the VIC
                         * gets our last copy for this one frame) */
                        ip_zero_id = id;
                        LogLine("   in place: slot %d, nvmap id %u sits at device address 0 - that slot is copied, the others read in place", ip_slot, id);
                        UnmapCmdBuffer(vfd, ip_h); mapped = false;
                        NvmapDropRef(nvfd, ip_h); ip_h = 0;
                    } else {
                        /* not this time, and not again this session: the copy path
                         * (the VIC gets our last copy for this one frame) */
                        ++ip_fails;
                        ip_ready = false;
                        LogLine("   in place: slot %d, nvmap id %u: FROM_ID rc=0x%x nverr=%u, VIC address %#x - copying again", ip_slot, id, rc, nverr, ip_iova);
                        if (mapped) { UnmapCmdBuffer(vfd, ip_h); ip_iova = 0; mapped = false; }
                        if (ip_h != 0) { NvmapDropRef(nvfd, ip_h); ip_h = 0; }
                    }
                }
                g_csc_override = src.bgra ? std::addressof(NvfBt709Bgra) : std::addressof(NvfBt709);
                const bool ok = RunOneJob(stage, VicJob::BlitStrip, true, vc);
                g_csc_override = nullptr;
                /* the job is done (RunOneJob waited for it) - let go. A job that
                 * never finished keeps it: the buffer must not go away under it */
                if (ip_h != 0 && ok) {
                    if (mapped) { UnmapCmdBuffer(vfd, ip_h); }
                    NvmapDropRef(nvfd, ip_h);
                }
                ip_slot = -1;
                return ok;
            }

            void SetSetupByte(u32 off, u8 v) {
                x.a[NvfOffSetup + off] = v;
                armDCacheFlush(x.a + NvfOffSetup + (off & ~0x3Fu), 0x40);
            }

            /* true: the job finished after all - the engine is not wedged */
            bool Stall(const char *who, const char *what) {
                LogLine("   %s: %s: no status from our job in 1 s.", who, what);
                u32 now = 0;
                /* v0.7.1: late is not wedged. In Minecraft our job waited behind
                 * someone else's (grc's recorder, most likely: the syncpoint went
                 * 64 past our fence with nothing more of ours submitted) and was
                 * done within a second - but this used to end streaming for the
                 * whole boot. Give it 3 s more; if the fence is reached the job
                 * is over, the channel can close normally, and the next session
                 * starts afresh. */
                if (const u32 cfd = CtrlFd(); cfd != 0) {
                    const u64 w0 = armTicksToNs(armGetSystemTick());
                    for (;;) {
                        struct { u32 id; u32 value; } r = { x.esyncpt, 0 };
                        u32 e = 0;
                        NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(e));
                        now = r.value;
                        if (e == 0 && static_cast<s32>(now - g_nvf_last_fence) >= 0) {
                            LogLine("   %s: the job finished %llu ms later (syncpt %u now %u, fence %u) - NVENC was busy, not wedged; the stream restarts",
                                    who, static_cast<unsigned long long>((armTicksToNs(armGetSystemTick()) - w0) / 1000000), x.esyncpt, now, g_nvf_last_fence);
                            return true;
                        }
                        if (armTicksToNs(armGetSystemTick()) - w0 > UINT64_C(3000000000)) { break; }
                        os::SleepThread(TimeSpan::FromMilliSeconds(10));
                    }
                }
                g_engine_wedged = true;
                keep_open = true;
                LogLine("   %s: still not done after 3 s more. Leaving the NVENC channel OPEN (M74).", who);
                LogLine("   %s: syncpt %u now %u, fence %u %s; status picture index %#x %s", who, x.esyncpt, now,
                        g_nvf_last_fence, g_nvf_last_fence_done ? "REACHED" : "not reached",
                        g_nvf_last_pic, g_nvf_last_ours ? "(ours)" : "(not ours - the engine never wrote its status)");
                LogLine("   No further engine work this boot.");
                return false;
            }

            /* the clock, re-ensured: before the first submit, and in a long run
             * whenever a periodic read finds it below 400 MHz */
            bool EnsureClock(const char *who, u32 *hz, bool engine_idle = true) {
                const u32 ensured = ClockEnsure(PcvModule_NVENC, who, engine_idle);
                *hz = 0;
                return ensured != 0 && ClockRateOf(PcvModule_NVENC, hz) && *hz != 0;
            }
        };

        /* M84: a read fails for one expected reason - the game was closed */
        /* v0.7.16: a game's slot could not be read - it is quitting. Give the
         * donor's Applet-pool memory back at once, as for a game that stopped
         * presenting: what comes next may need it. Kingdom Hearts' launcher
         * (010090c022978000) quits and starts the game (...003) - with the
         * 41 MB still held, the game never started and the console hung on a
         * black screen; the 1 s stall that used to free it (v0.7.13) had not
         * come yet, and with the HOME menu streaming it was never freed. The
         * HOME menu's stream then starts after the 5 s hold instead. */
        void GameLeft() {
            if (g_ui_session_active.load(std::memory_order_relaxed)) { return; }   /* a HOME-menu session: vi, not a game */
            LogLine("   live: the game quit while streaming - giving the donor's memory back for what starts next");
            PrepareForHomeMenu();
        }

        /* v0.7.18: with the HOME menu streamed, the HOME button (or the 5 s
         * fallback) ends the game's session but keeps the engines and the
         * donor, so the HOME menu's session follows at once - giving them back
         * with the 5 s hold put ~5 s without picture between the game and the
         * HOME menu (test5). The Album, an applet that needs the memory or a
         * web applet's menu still give them back. */
        bool HomeDetachKeepsEngines(const char *home_why, bool web_fast) {
            if (!g_ui_stream_armed || web_fast || home_why == nullptr) { return false; }
            return std::strcmp(home_why, "HOME button") == 0 || std::strcmp(home_why, "present stall fallback") == 0;
        }

        const char *SlotReadFailure() {
            return DebugPumpTargetGone() ? "slot read failed: the game exited" : "slot read failed";
        }

        void TryNvencRealFrames(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                                u32 cmd_handle, u32 vsyncpt, u32 cfg_addr) {
            VicStage("nf:1");
            LogLine("   ---- NVENC ON REAL GAME FRAMES (M83): game slot -> VIC BT.709 NV12, 16-row block-linear -> IDR ----");
            ON_SCOPE_EXIT { ClockWatchStop(); };
            NvfSession s;
            if (!s.Open(vfd, nvmap_fd, cmd_handle, vsyncpt, cfg_addr, "nvframe")) { VicStage("nf:open_FAILED"); return; }

            char path[48];
            auto save = [&](const char *tag, const nvenc_pic_stat_s &st) {
                /* M85: the arena is CACHEABLE. Run J's q20/q24 files were read
                 * partly through lines still cached from the q16 read before
                 * them (decoded half green); drop those lines first. */
                armDCacheFlush(s.x.a + NvfOffStatus, 0x1000);
                armDCacheFlush(s.x.a + NvfOffBits, NvfBitsLen(st));
                std::snprintf(path, sizeof(path), "sdmc:/nvframe-%s-status.bin", tag);
                WriteEngineOutputToSd(path, s.x.a + NvfOffStatus, 0x1000, nullptr);
                std::snprintf(path, sizeof(path), "sdmc:/nvframe-%s-bits.bin", tag);
                WriteEngineOutputToSd(path, s.x.a + NvfOffBits, NvfBitsLen(st), nullptr);
            };
            auto save_picture = [&](const char *tag) {
                armDCacheFlush(s.x.a + NvfOffCur, NvfLuma + NvfChroma);
                std::snprintf(path, sizeof(path), "sdmc:/nvframe-%s-y.bin", tag);
                WriteEngineOutputToSd(path, s.x.a + NvfOffCur, NvfLuma, nullptr);
                std::snprintf(path, sizeof(path), "sdmc:/nvframe-%s-uv.bin", tag);
                WriteEngineOutputToSd(path, s.x.a + NvfOffCurUV, NvfChroma, nullptr);
            };

            /* ---- frame 0: one picture, three QPs, everything saved ---- */
            u32 enc_hz = 0;
            if (!s.EnsureClock("nvframe", std::addressof(enc_hz))) {
                LogLine("   nvframe: NOT submitting - NVENC clock not established (%u Hz)", enc_hz);
                VicStage("nf:no_clock");
                return;
            }
            u64 read_ns = 0; u32 sig = 0;
            if (!s.Capture(dbg, slot_base, std::addressof(read_ns), std::addressof(sig))) { LogLine("   nvframe: %s", SlotReadFailure()); VicStage("nf:read_FAILED"); return; }
            s.Decide("nvframe");
            if (s.CornerFast()) {
                /* the game's own pixels for the picture's top 128 rows, as read:
                 * the PC converts them in float and checks the VIC's colour */
                WriteSdVerified("sdmc:/nvframe-0-src.bin", g_ind_buf, CornerBlockRowBytes, g_stage_buf, nullptr);
            }
            const u64 v0 = armTicksToNs(armGetSystemTick());
            g_vic_quiet = false;
            const bool vic_ok = s.Vic("nf:vic0");
            const u64 vic_ns = armTicksToNs(armGetSystemTick()) - v0;
            LogLine("   nvframe[0]: slot read %llu us, VIC -> BT.709 NV12 (16-row blocks) %s in %llu us incl. logging (NVENC %u Hz)",
                    static_cast<unsigned long long>(read_ns / 1000), vic_ok ? "done" : "DID NOT COMPLETE",
                    static_cast<unsigned long long>(vic_ns / 1000), enc_hz);
            if (!vic_ok) { VicStage("nf:vic_FAILED"); return; }

            constexpr u8 Qps[] = { 16, 20, 24 };
            u32 pic = NvfPictureIndex;
            for (const u8 qp : Qps) {
                s.SetSetupByte(SetupRcQpI, qp);
                nvenc_pic_stat_s st = {};
                u64 enc_ns = 0;
                const int r = NvfEncode(s.x, pic, std::addressof(st), std::addressof(enc_ns));
                if (r == 1) { LogLine("   nvframe[0] QP %u: submit REJECTED", qp); VicStage("nf:submit_rejected"); return; }
                if (r == 2) { s.Stall("nvframe", "frame 0"); VicStage("nf:STALLED_left_open"); return; }
                LogLine("   nvframe[0] QP %2u: %u B in %llu us (status: error %u ucode %#x pic_type %u avgQP %u intra %u)",
                        qp, st.total_bit_count / 8, static_cast<unsigned long long>(enc_ns / 1000),
                        st.error_status, st.ucode_error_status, st.pic_type, st.avgQP, st.intra_mb_count);
                char tag[8];
                std::snprintf(tag, sizeof(tag), "q%u", qp);
                save(tag, st);
                ++pic;
            }
            save_picture("0");

            /* ---- N frames back to back: read, VIC, encode; nothing else ---- */
            const u32 nframes = g_nvframe_n > 600 ? 600 : g_nvframe_n;
            constexpr u8 LoopQp = 20;
            s.SetSetupByte(SetupRcQpI, LoopQp);
            g_vic_quiet = true;
            u64 s_read = 0, s_vic = 0, s_enc = 0, s_work = 0, s_wait = 0, m_read = 0, m_vic = 0, m_enc = 0, m_work = 0;
            u64 s_bytes = 0;
            u32 b_min = ~0u, b_max = 0, done = 0, distinct = 0, last_sig = 0, errs = 0;
            nvenc_pic_stat_s last = {};
            const u32 q0 = g_queue_count.load(std::memory_order_relaxed);
            const u64 loop_t0 = armTicksToNs(armGetSystemTick());
            bool stalled = false;
            for (u32 i = 0; i < nframes; ++i) {
                const u64 t0 = armTicksToNs(armGetSystemTick());
                u64 rn = 0; u32 sg = 0;
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nvframe: %s at frame %u", SlotReadFailure(), i); break; }
                const u64 t1 = armTicksToNs(armGetSystemTick());
                if (!s.Vic("nf:vic")) { LogLine("   nvframe: VIC did not complete at frame %u", i); break; }
                const u64 t2 = armTicksToNs(armGetSystemTick());
                nvenc_pic_stat_s st = {};
                u64 en = 0;
                const int r = NvfEncode(s.x, pic++, std::addressof(st), std::addressof(en));
                if (r == 1) { LogLine("   nvframe: submit REJECTED at frame %u", i); break; }
                if (r == 2) { g_vic_quiet = false; s.Stall("nvframe", "loop"); stalled = true; break; }
                const u64 t3 = armTicksToNs(armGetSystemTick());
                if (st.ucode_error_status != 0 || st.total_bit_count == 0) { ++errs; }
                const u32 bytes = st.total_bit_count / 8;
                s_bytes += bytes;
                if (bytes < b_min) { b_min = bytes; }
                if (bytes > b_max) { b_max = bytes; }
                if (sg != last_sig) { ++distinct; last_sig = sg; }
                /* rn is the read + flush alone; the rest of t1 - t0 is the wait
                 * for the game's next present */
                const u64 dr = rn, dv = t2 - t1, de = t3 - t2, dw = dr + dv + de;
                s_read += dr; s_vic += dv; s_enc += de; s_work += dw; s_wait += (t1 - t0) - rn;
                if (dr > m_read) { m_read = dr; }
                if (dv > m_vic) { m_vic = dv; }
                if (de > m_enc) { m_enc = de; }
                if (dw > m_work) { m_work = dw; }
                last = st;
                ++done;
            }
            const u64 wall = armTicksToNs(armGetSystemTick()) - loop_t0;
            const u32 presented = g_queue_count.load(std::memory_order_relaxed) - q0;
            g_vic_quiet = false;
            if (stalled) { VicStage("nf:STALLED_left_open"); return; }

            u32 after_hz = 0;
            static_cast<void>(ClockRateOf(PcvModule_NVENC, std::addressof(after_hz)));
            const u32 nd = done ? done : 1;
            const u64 fps_x10 = wall ? static_cast<u64>(done) * UINT64_C(10000000000) / wall : 0;
            const u64 game_x10 = wall ? static_cast<u64>(presented) * UINT64_C(10000000000) / wall : 0;
            LogLine("   nvframe: %u of %u frames at QP %u in %llu ms -> %llu.%llu fps (game presented %llu.%llu fps), %u distinct, %u with errors",
                    done, nframes, LoopQp, static_cast<unsigned long long>(wall / 1000000),
                    static_cast<unsigned long long>(fps_x10 / 10), static_cast<unsigned long long>(fps_x10 % 10),
                    static_cast<unsigned long long>(game_x10 / 10), static_cast<unsigned long long>(game_x10 % 10),
                    distinct, errs);
            LogLine("   nvframe: per frame avg/max us: read+flush %llu/%llu  VIC %llu/%llu  NVENC %llu/%llu  work %llu/%llu  (60 fps budget 16667); waiting for presents avg %llu",
                    static_cast<unsigned long long>(s_read / nd / 1000), static_cast<unsigned long long>(m_read / 1000),
                    static_cast<unsigned long long>(s_vic / nd / 1000), static_cast<unsigned long long>(m_vic / 1000),
                    static_cast<unsigned long long>(s_enc / nd / 1000), static_cast<unsigned long long>(m_enc / 1000),
                    static_cast<unsigned long long>(s_work / nd / 1000), static_cast<unsigned long long>(m_work / 1000),
                    static_cast<unsigned long long>(s_wait / nd / 1000));
            LogLine("   nvframe: IDR size avg %llu B (min %u, max %u) -> %llu Mbps at 60 fps; NVENC %u Hz after",
                    static_cast<unsigned long long>(s_bytes / nd), done ? b_min : 0, b_max,
                    static_cast<unsigned long long>(s_bytes / nd * 8 * 60 / 1000000), after_hz);
            DebugPumpLogStats("nvframe");
            if (done != 0) {
                save("last", last);
                save_picture("last");
            }
            VicStage(done == nframes ? "nf:DONE" : "nf:partial");
        }

        /* P-frame buffers, past the IDR arena (M83 nvp; M85 nvstream with nvgop) */
        constexpr u32 NvpOffSetupP = NvfArenaSize;
        constexpr u32 NvpOffRefB   = NvpOffSetupP + 0x1000;
        constexpr u32 NvpOffMeA    = NvpOffRefB + 0x160000;
        constexpr u32 NvpOffMeB    = NvpOffMeA + 0x40000;     /* grc's MEPRED buffers are 128 KB apart */
        constexpr u32 NvpArenaSize = NvpOffMeB + 0x40000;
        constexpr size_t NvpArenaBase = FbBlockRowStage + StreamStageSize;   /* past g_stage_buf */
        constexpr size_t NvpAccBase   = NvpArenaBase + NvpArenaSize;        /* CPU-only: the GOP's bitstreams */
        constexpr u32 SetupFrameNum = __builtin_offsetof(nvenc_h264_drv_pic_setup_s, pic_control)
                                    + __builtin_offsetof(nvenc_h264_pic_control_s, frame_num);
        constexpr u32 SetupRcQpP = SetupRc + __builtin_offsetof(nvenc_h264_rc_s, QP);   /* QP[P] */
        static_assert(SetupFrameNum == 0x17C && nvenc_grc_p::Setup[SetupFrameNum] == 1 && nvenc_grc_p::Setup[SetupFrameNum + 2] == 2,
                      "grc's P setup: frame_num 1 at 0x17C, POC lsb 2 at 0x17E");
        static_assert(nvenc_grc_p::Setup[0x1A8] == 0x90 && nvenc_grc_idr::Setup[0x1A8] == 0x9C,
                      "pic_control word: P (type 0, ref 1) vs IDR (type 3, ref 1)");
        static_assert(sizeof(nvenc_grc_p::Setup) <= 0x1000);
        static_assert((SetupFrameNum & ~0x3Fu) == ((SetupFrameNum + 3) & ~0x3Fu), "frame_num and POC share a cache line");

        /* M90: the 720p layout is exactly the constants every 720p run used */
        const NvfLayout &Layout720() {
            static constexpr NvfLayout L = {
                NvfW, NvfH, NvfOut, NvfLuma, NvfChroma,
                NvfOffSetup, NvfOffStatus, NvfOffRc, NvfOffCmd, NvfOffBits, NvfBitsSize, NvfOffHist,
                NvfOffCur, NvfOffCurUV, NvfOffRefOut, NvfArenaSize,
                NvpOffSetupP, NvpOffRefB, NvpOffMeA, NvpOffMeB, NvpArenaSize,
                (NvpArenaSize + 0xFFFu) & ~0xFFFu, ((NvpArenaSize + 0xFFFu) & ~0xFFFu) + NvfLuma,
                ((((NvpArenaSize + 0xFFFu) & ~0xFFFu) + NvfLuma + NvfChroma) + 0xFFFu) & ~0xFFFu,
                nvenc_grc_idr::Setup, nvenc_grc_p::Setup,
                nvenc_grc_hdrs::SpsPps, static_cast<u32>(sizeof(nvenc_grc_hdrs::SpsPps)),
            };
            return L;
        }

        /* M90/M91: any size up to 1920x1088. The setups are grc's, resized by
         * tools/nvenc_replay.py resize_setup (which reproduces grc's own 720p
         * setups byte for byte at 1280x720). Planes round to 16-row blocks.
         * The reference and reconstruction buffers are 16x16-tiled luma +
         * chroma (3 MB covers 1920x1088); MEPRED scales with the macroblock
         * count (grc: 128 KB for 3600 MBs -> 512 KB each here).
         *
         * M91: the rate-control scratch buffer (SET_IO_RC_PROCESS) is 128 KB,
         * as grc's is (its RC buffer sits 0x20000 below its bitstream buffer
         * in Run E's jobs). The 720p layout gives it 16 KB and has worked;
         * Run Q's 1080p job never completed, and this is one of the sizes
         * that could scale with the picture. */
        constexpr u32 LxRc = 0x2000, LxCmd = 0x22000, LxBits = 0x30000, LxHistMax = 0x185000;
        constexpr u32 LxRefSize = 0x300000, LxMeSize = 0x80000;
        static_assert(sizeof(nvenc_1080p::IdrSetup) == 0x1000 && sizeof(nvenc_1080p::PSetup) == 0x1000);
        static_assert(nvenc_1080p::HistSize <= LxHistMax && 1920u * 1088u * 3u / 2u <= LxRefSize);

        NvfLayout MakeLayout(u32 w, u32 h, const u8 *idr, const u8 *p, const u8 *hdrs, u32 hdrs_len) {
            NvfLayout L = {};
            L.w = w; L.h = h;
            L.out = OutDesc{ w, h, w, vic::PIXFMT_Y8_U8V8_N420, vic::BLK_KIND_GENERIC_16Bx2, 1 };
            L.luma = Nv12LumaBytes(L.out);
            L.chroma = Nv12ChromaBytes(L.out);
            L.off_setup = NvfOffSetup; L.off_status = NvfOffStatus; L.off_rc = LxRc; L.off_cmd = LxCmd;
            L.off_bits = LxBits; L.bits_size = nvenc_1080p::BitsSize; L.off_hist = LxBits + nvenc_1080p::BitsSize;
            L.off_cur = L.off_hist + LxHistMax;
            L.off_cur_uv = L.off_cur + L.luma;
            L.off_ref_out = (L.off_cur_uv + L.chroma + 0xFFF) & ~0xFFFu;
            L.arena_size = L.off_ref_out + LxRefSize;
            L.off_setup_p = L.arena_size; L.off_ref_b = L.off_setup_p + 0x1000;
            L.off_me_a = L.off_ref_b + LxRefSize; L.off_me_b = L.off_me_a + LxMeSize;
            L.arena_size_p = L.off_me_b + LxMeSize;
            L.off_cur2 = L.arena_size_p;
            L.off_cur2_uv = L.off_cur2 + L.luma;
            L.arena_size_pipe = (L.off_cur2_uv + L.chroma + 0xFFFu) & ~0xFFFu;
            L.idr_setup = idr; L.p_setup = p; L.hdrs = hdrs; L.hdrs_len = hdrs_len;
            return L;
        }

        /* M92: the VIC writes 1080 rows into planes that are 1088 rows (16-row
         * blocks); NVENC codes all 1088 (nvenc_1080p.h: 1920x1088 surfaces,
         * the only 1080p-class size that completes - Run R) and the SPS in
         * SpsPps crops the bottom 8. */
        const NvfLayout &Layout1080() {
            static const NvfLayout L = MakeLayout(1920, 1080, nvenc_1080p::IdrSetup, nvenc_1080p::PSetup,
                                                  nvenc_1080p::SpsPps, static_cast<u32>(sizeof(nvenc_1080p::SpsPps)));
            return L;
        }

        /* v0.7.7: webcam-any - two pitch-linear NV12 pictures (the M70 raw
         * stream's VIC output), nothing for an encoder */
        const NvfLayout &LayoutRaw(u32 w, u32 h) {
            static NvfLayout L;
            L = {};
            L.w = w; L.h = h;
            L.out = OutDesc{ w, h, w, vic::PIXFMT_Y8_U8V8_N420 };
            L.luma = Nv12LumaBytes(L.out);
            L.chroma = Nv12ChromaBytes(L.out);
            L.off_cur = 0x1000;
            L.off_cur_uv = L.off_cur + L.luma;
            L.off_cur2 = (L.off_cur_uv + L.chroma + 0xFFFu) & ~0xFFFu;
            L.off_cur2_uv = L.off_cur2 + L.luma;
            L.arena_size = L.arena_size_p = L.arena_size_pipe = (L.off_cur2_uv + L.chroma + 0xFFFu) & ~0xFFFu;
            return L;
        }

        /* ---- M99: screenshots ----------------------------------------------- */

        /* what the session just read into g_ind_buf: the handheld corner, or
         * the whole surface */
        bool ShotFromSession(const NvfSession &s) {
            /* v0.7.17: the PNG writer reads 4 bytes a pixel - not a 16-bit picture */
            if (vic::Is16Bit(s.src.pixfmt)) { LogLine("shot: a 16-bit picture - no screenshot from the stream"); return false; }
            const u32 shown = s.size_check_ok ? (s.src.w << 16 | s.src.h) : NvfSession::PresentRect(s.src, s.cap_crop);   /* v0.7.13: what the game shows */
            u32 w = s.corner ? NvfW : shown >> 16, h = s.corner ? NvfH : shown & 0xFFFF;
            if (s.size_check_ok) {          /* v0.7.15: dynamic resolution - only the presented part */
                SrcDesc r = s.src;
                r.rect_w = w; r.rect_h = h;
                if (const u32 dyn = NvfSession::DynamicRect(r, s.cap_crop); dyn != 0) { w = dyn >> 16; h = dyn & 0xFFFF; }
            }
            /* v0.7.20: a part presented elsewhere (FF XII handheld) - just that part */
            u32 x0 = 0, y0 = 0;
            if (const u32 ow = s.cap_crop_ow; ow != 0 && (s.cap_crop_o >> 16) + (ow >> 16) <= s.src.w && (s.cap_crop_o & 0xFFFF) + (ow & 0xFFFF) <= s.src.h) {
                x0 = s.cap_crop_o >> 16; y0 = s.cap_crop_o & 0xFFFF; w = ow >> 16; h = ow & 0xFFFF;
            }
            const size_t n = s.CornerFast() ? static_cast<size_t>(CornerBlockRows) * FbBlockRow : s.buf_bytes;
            return WriteShot(g_shot_out, g_ind_buf, n, w, h, s.src.stride_px * 4, s.src.blk_h_log2, s.src.bgra, s.present_flip, x0, y0);
        }

        bool ShotStandalone() {
            if (g_app_excluded.load(std::memory_order_relaxed)) {
                ++g_shot_fail; LogLine("shot: this app is excluded - not attaching"); NotifyShot("Screenshots are off for this app (excluded)"); return false;
            }
            ::ams::os::ProcessId pid{};
            if (g_pmdmnt_rc != 0 || R_FAILED(::ams::pm::dmnt::GetApplicationProcessId(std::addressof(pid)))) {
                ++g_shot_fail; LogLine("shot: no game is running"); return false;
            }
            GameSurface geo;
            for (u32 tries = 0; tries < 10; ++tries) {
                const u32 gen = g_game_surface.generation;
                geo = g_game_surface;
                if (gen == g_game_surface.generation) { break; }
            }
            if (geo.num_slots == 0 || geo.buf_size == 0) { ++g_shot_fail; LogLine("shot: this game's swapchain has not been seen"); return false; }
            /* v0.7.10: the frame needs the capture region - just for the shot */
            const bool took = g_ind_buf == nullptr;
            if (!CaptureAcquire("shot")) { ++g_shot_fail; NotifyShot("Screenshot failed: not enough memory free"); return false; }
            ON_SCOPE_EXIT { if (took) { CaptureRelease("shot"); } };
            ::ams::svc::Handle dbg = ::ams::svc::InvalidHandle;
            if (!DmAttach(pid.value, std::addressof(dbg))) { ++g_shot_fail; LogLine("shot: could not attach to the game"); return false; }
            u64 slot_base = 0;
            const bool found = LocateSwapchain(dbg, geo, std::addressof(slot_base), "shot");
            u32 shot_nev = 0;
            static_cast<void>(DbgResume(dbg, std::addressof(shot_nev)));
            bool ok = false;
            if (!found) {
                ++g_shot_fail; LogLine("shot: the swapchain was not found in the game's memory");
            } else {
                NvfSession s;
                if (s.SetGeometry(geo, "shot")) {
                    s.PrepareSlots(dbg, slot_base, "shot");
                    s.seen = g_queue_count.load(std::memory_order_acquire) - 1;   /* the latest present counts as new */
                    u64 rn = 0; u32 sg = 0;
                    if (s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) {
                        /* M99b: the frame is in g_ind_buf - let go of the game
                         * BEFORE the seconds of SD writing (Run AB held it).
                         * DbgDetach is a no-op for dmnt (it owns the handle). */
                        DbgDetach(dbg);
                        dbg = ::ams::svc::InvalidHandle;
                        s.Decide("shot");
                        ok = ShotFromSession(s);
                    } else {
                        ++g_shot_fail; LogLine("shot: %s", SlotReadFailure());
                    }
                } else {
                    ++g_shot_fail;
                }
            }
            if (dbg != ::ams::svc::InvalidHandle) { DbgDetach(dbg); }
            return ok;
        }

        /* ---- M83: the stream; M85: P frames in it ---------------------------
         *
         * game frame -> VIC (BT.709 NV12) -> NVENC -> USB bulk -> PC.
         *
         * Each frame goes out as one SFTR packet, the transport M57-M71 proved:
         * a 32-byte header in its own transfer (a short packet the host reads
         * on its own), then the payload posted asynchronously, so frame N's
         * transfer runs while frame N+1 is captured and encoded. flags bit 1
         * marks an H.264 payload: SPS + PPS + one slice, a complete Annex-B
         * access unit; bit 2 (M85) marks an IDR. Every packet carries the
         * parameter sets (a few dozen bytes), so a receiver can start at any
         * IDR. idr_pic_id alternates 0/1 as H.264 requires of consecutive IDR
         * pictures. kind carries the frame number; stride, unused for H.264,
         * carries the console-side age of the frame in us (M85: queueBuffer ->
         * header sent), which raw-view reports as the console's latency.
         *
         * nvgop=N (M85): an IDR every N frames and grc's P job in between, with
         * the references and MEPRED buffers ping-ponging as in grc's own jobs
         * (Run E) and nvp. Run J's nvp decoded IPPP... cleanly; its "drift" was
         * a one-frame offset in the probe (see TryNvencPFrames). Any encode
         * error forces the next frame to be an IDR, so a bad frame can never
         * become a reference. At the end the last frame's VIC planes are saved
         * with its frame number: the PC decodes the recording and compares, a
         * drift test at the end of a long P chain. */
        /* v0.7.7: webcam-any - the camera's frames as uncompressed NV12. Each
         * finished present goes through the VIC (BT.709, scaled to the size the
         * camera app committed, pitch-linear, as the M70 raw stream did), is
         * cut into UVC payloads in a stage buffer and handed to the sender.
         * No encoder, so nothing to pipeline: USB 2.0 is the limit (720p ~25
         * fps, 432p 60), and the loop simply waits for the previous frame to
         * leave before it reads the newest present. */
        StreamEnd TryUvcRawStream(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                                  u32 cmd_handle, u32 vsyncpt, u32 cfg_addr, const GameSurface *geo) {
            VicStage("uvcraw:1");
            if (g_stream_stage[0] == nullptr || g_stream_stage[1] == nullptr) { LogLine("   uvcraw: no stage buffers"); return StreamEnd::Failed; }
            NvfSession s;
            if (geo != nullptr && !s.SetGeometry(*geo, "uvcraw")) { VicStage("uvcraw:geometry"); return StreamEnd::Failed; }
            if (geo != nullptr) { s.PrepareSlots(dbg, slot_base, "uvcraw"); }
            {
                u64 rn = 0; u32 sg = 0;
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   uvcraw: %s", SlotReadFailure()); return StreamEnd::GameGone; }
                s.Decide("uvcraw");
            }
            /* the webcams copy as before: in place is untested there */
            u32 w = 0, h = 0;
            UvcFrameSize(std::addressof(w), std::addressof(h));
            g_uvc_new_consumer.store(false, std::memory_order_relaxed);
            s.lay = std::addressof(LayoutRaw(w, h));
            s.vic_only = true;
            const NvfLayout &L = s.Lay();
            s.arena_size = L.arena_size;
            const size_t frame_bytes = L.luma + L.chroma;     /* the planes are back to back */
            LogLine("   ---- WEBCAM (any app): NV12 %ux%u, %zu B a frame, no encoder ----", w, h, frame_bytes);
            if (!s.Open(vfd, nvmap_fd, cmd_handle, vsyncpt, cfg_addr, "uvcraw")) { VicStage("uvcraw:open_FAILED"); return g_engine_wedged ? StreamEnd::EngineStall : StreamEnd::Failed; }
            g_live_w.store(w, std::memory_order_relaxed);
            g_live_h.store(h, std::memory_order_relaxed);
            g_live_state.store(LiveState_Streaming, std::memory_order_relaxed);
            g_streaming_now.store(true, std::memory_order_relaxed);
            ON_SCOPE_EXIT { g_streaming_now.store(false, std::memory_order_relaxed); };
            SetViewerReason(ViewerReason_None);
            g_vic_quiet = true;
            ON_SCOPE_EXIT { g_vic_quiet = false; };

            const char *why = "all frames sent";
            StreamEnd end = StreamEnd::Done;
            u32 parity = 0, sent = 0, frame_no = 0, dropped = 0;
            bool pending = false;
            SizeCheck size_check(s.corner);
            u64 s_read = 0, s_vic = 0, s_pack = 0, s_wait = 0, w_n = 0;
            const u64 loop_t0 = armTicksToNs(armGetSystemTick());
            u64 o_t0 = loop_t0, w_t0 = loop_t0;
            u32 o_sent0 = 0, w_sent0 = 0, o_q0 = g_queue_count.load(std::memory_order_relaxed);
            for (u32 i = 0; ; ++i) {
                const u64 t0 = armTicksToNs(armGetSystemTick());
                if (!g_stream_enabled.load(std::memory_order_relaxed)) { why = "turned off from the overlay"; end = StreamEnd::Disabled; break; }
                if (g_reconfig_request.exchange(false, std::memory_order_relaxed)) { why = "new settings from the manager app"; end = StreamEnd::Reconfigure; break; }
                if (g_app_excluded.load(std::memory_order_relaxed)) { why = "this app was excluded"; end = StreamEnd::Disabled; break; }
                if (g_ui_session_active.load(std::memory_order_relaxed) && g_game_presented_in_ui.load(std::memory_order_relaxed)) { why = "a game is on screen"; end = StreamEnd::GameGone; break; }   /* v0.7.14 */
                if (g_detach_on_home && !g_ui_session_active.load(std::memory_order_relaxed)) {
                    if (g_ui_stream_armed && GameIsBackground(g_live_pid.load(std::memory_order_relaxed))) {
                        LogLine("home: AM background - switching to UI capture");
                        why = "AM background"; end = StreamEnd::GameGone; break;
                    }
                    const u64 qt = g_queue_tick.load(std::memory_order_relaxed);
                    if (qt != 0) {
                        const u64 age_ms = armTicksToNs(armGetSystemTick() - qt) / UINT64_C(1000000);
                        const char *home_why = nullptr;
                        /* v0.7.17: 0.5 s with a web applet's menu over the game.
                         * Not while am says the game is in front: Super Mario
                         * 64 (3D All-Stars) stands still ~0.55 s between two
                         * areas with OfflineWeb open as always, and each door
                         * cost ~6 s of black picture */
                        const bool web_fast = age_ms >= 500 && !GameIsInFront(g_live_pid.load(std::memory_order_relaxed)) && WebMenuUp();
                        if (web_fast || HomeDetachShouldFire(age_ms, g_home_detach_ms, g_home_fallback_ms, std::addressof(home_why))) {
                            why = "HOME / game stopped presenting";
                            if (web_fast && home_why == nullptr) { home_why = "web menu over game"; }
                            LogLine("home: detach (%s) after present stall %llu ms (probe %u, fallback %u)",
                                    home_why != nullptr ? home_why : "?",
                                    static_cast<unsigned long long>(age_ms), g_home_detach_ms, g_home_fallback_ms);
                            if (HomeDetachKeepsEngines(home_why, web_fast)) {
                                LogLine("home: the HOME menu is streamed - the engines stay for its session");
                            } else {
                                /* Free donor now on confirm (and on 5 s fallback) so
                                 * Album / SwitchU is not racing a mapped 42 MB. */
                                PrepareForHomeMenu();
                            }
                            end = StreamEnd::GameGone;
                            break;
                        }
                    }
                }
                if (geo != nullptr && g_session_surface->generation != geo->generation) { why = "the game made new frame buffers"; end = StreamEnd::Reconfigure; break; }
                if (g_uvc_new_consumer.exchange(false, std::memory_order_relaxed)) {
                    u32 nw = 0, nh = 0;
                    UvcFrameSize(std::addressof(nw), std::addressof(nh));
                    if (nw != w) { why = "the camera app asked for another size"; end = StreamEnd::Reconfigure; break; }
                }
                if (UvcHostStalled()) { why = "the camera app stopped reading"; end = StreamEnd::ViewerGone; break; }
                if (!g_uvc_streaming.load(std::memory_order_relaxed)) { why = "the camera app closed (host detached)"; end = StreamEnd::ViewerGone; break; }
                if (t0 - o_t0 >= UINT64_C(1000000000)) {
                    const u32 qn = g_queue_count.load(std::memory_order_relaxed);
                    g_live_fps_x10.store(static_cast<u32>(static_cast<u64>(sent - o_sent0) * UINT64_C(10000000000) / (t0 - o_t0)), std::memory_order_relaxed);
                    g_live_game_fps_x10.store(static_cast<u32>(static_cast<u64>(qn - o_q0) * UINT64_C(10000000000) / (t0 - o_t0)), std::memory_order_relaxed);
                    o_t0 = t0; o_sent0 = sent; o_q0 = qn;
                }
                u64 rn = 0; u32 sg = 0;
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg), std::addressof(dropped))) { why = SlotReadFailure(); GameLeft(); end = StreamEnd::GameGone; break; }
                const u64 t1 = armTicksToNs(armGetSystemTick());
                if (!s.Vic("uvcraw:vic", L.off_cur)) { why = "VIC did not complete"; end = StreamEnd::Failed; break; }
                if (TakeShotRequest()) { static_cast<void>(ShotFromSession(s)); }
                const u64 t2 = armTicksToNs(armGetSystemTick());
                /* the engine wrote it: drop any stale cache lines before reading */
                armDCacheFlush(s.x.a + L.off_cur, frame_bytes);
                if (pending) { UvcWaitSent(); ++sent; pending = false; }
                const u64 t3 = armTicksToNs(armGetSystemTick());
                const size_t total = UvcRawPack(g_stream_stage[parity], s.x.a + L.off_cur, frame_bytes, frame_no++);
                UvcQueueFrame(g_stream_stage[parity], total);
                pending = true;
                parity ^= 1;
                const u64 t4 = armTicksToNs(armGetSystemTick());
                s_read += t1 - t0; s_vic += t2 - t1; s_wait += t3 - t2; s_pack += t4 - t3; ++w_n;

                /* the 720p/1080p check (SizeCheck) */
                if (s.size_check_ok) {
                    const s32 sl = g_queue_slot.load(std::memory_order_relaxed);
                    if (const char *r = size_check.Step(dbg, s.SlotAddr(slot_base, sl), sl, s.src.stride_px, s.src.blk_h_log2)) {
                        why = r; end = StreamEnd::Reconfigure; break;
                    }
                }
                if ((i + 1) % 1200 == 0) {
                    const u64 wn = armTicksToNs(armGetSystemTick());
                    const u64 n = w_n ? w_n : 1;
                    const u64 fps = wn > w_t0 ? static_cast<u64>(sent - w_sent0) * UINT64_C(10000000000) / (wn - w_t0) : 0;
                    LogLine("   uvcraw window: %llu.%llu fps sent; per frame avg us: read %llu  VIC %llu  waiting for USB %llu  pack %llu",
                            static_cast<unsigned long long>(fps / 10), static_cast<unsigned long long>(fps % 10),
                            static_cast<unsigned long long>(s_read / n / 1000), static_cast<unsigned long long>(s_vic / n / 1000),
                            static_cast<unsigned long long>(s_wait / n / 1000), static_cast<unsigned long long>(s_pack / n / 1000));
                    s_read = s_vic = s_wait = s_pack = 0; w_n = 0; w_t0 = wn; w_sent0 = sent;
                    DebugPumpLogStats("uvcraw");
                }
                /* hand the core back (M60b) */
                os::SleepThread(TimeSpan::FromMicroSeconds(500));
            }
            if (pending) { UvcWaitSent(); ++sent; }
            const u64 ms = (armTicksToNs(armGetSystemTick()) - loop_t0) / 1000000;
            LogLine("   uvcraw: stopped: %s", why);
            LogLine("   uvcraw: %u frames sent in %llu ms (%llu.%llu fps), %u presents skipped", sent, static_cast<unsigned long long>(ms),
                    static_cast<unsigned long long>(ms ? sent * 1000ull / ms : 0), static_cast<unsigned long long>(ms ? (sent * 10000ull / ms) % 10 : 0), dropped);
            UvcLogStats("uvcraw");
            return end;
        }

        StreamEnd TryNvencStream(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                                 u32 cmd_handle, u32 vsyncpt, u32 cfg_addr, bool live,
                                 const GameSurface *geo) {
            VicStage("ns:1");
            /* M86: live mode streams until the viewer or the game goes away */
            const u32 nframes = live ? ~0u : (g_nvstream_n > 36000 ? 36000 : g_nvstream_n);
            /* M95: live progress every ~20 s, with per-window timings, so a
             * mid-run change (a clock, a scene) shows up in the log */
            const u32 progress_every = live ? 1200 : 600;
            const u8 qp = static_cast<u8>(g_nvstream_qp < 10 ? 10 : (g_nvstream_qp > 40 ? 40 : g_nvstream_qp));
            u32 gop = g_nvstream_gop > 250 ? 250 : g_nvstream_gop;   /* frame_num and POC lsb wrap at 256 */
            if (gop == 1) { gop = 0; }
            if (gop != 0 && (g_ind_buf == nullptr || g_ind_size < NvfArenaBase + NvpArenaSize)) {
                LogLine("   nvstream: nvgop=%u needs %zu KB of capture region, have %zu KB - streaming IDR-only",
                        gop, (NvfArenaBase + NvpArenaSize) / 1024, g_ind_size / 1024);
                gop = 0;
            }
            if (live) {
                LogLine("   ---- LIVE H.264 STREAM (M86): until the viewer or the game goes, %s%u, QP %u ----",
                        gop != 0 ? "an IDR every " : "IDR-only", gop, qp);
            } else if (gop != 0) {
                LogLine("   ---- H.264 STREAM OVER USB (M85): %u frames, an IDR every %u then P frames, QP %u, BT.709 ----", nframes, gop, qp);
            } else {
                LogLine("   ---- H.264 STREAM OVER USB (M83): %u frames, IDR-only, QP %u, BT.709 ----", nframes, qp);
            }
            if (g_stream_stage[0] == nullptr || g_stream_stage[1] == nullptr) { LogLine("   nvstream: no stage buffers"); return StreamEnd::Failed; }
            /* v0.7: a viewer on the network takes this stream (docked, there is
             * no USB at all); the transport functions follow g_tx_net */
            g_tx_net = live && !g_uvc_mode && NetClientPresent();
            ON_SCOPE_EXIT { if (g_tx_net.exchange(false)) { NetLogStats("nvstream"); } };
            if (g_tx_net) {
                char ips[20];
                const u32 ip = NetIp();
                std::snprintf(ips, sizeof(ips), "%u.%u.%u.%u", ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, ip >> 24);
                LogLine("   nvstream: to the network viewer (the console is %s)", ips);
            }
            /* the receiver should already be running; give a late one 5 s */
            for (u32 t = 0; t < 50 && !g_tx_net && !UsbReady(); ++t) { os::SleepThread(TimeSpan::FromMilliSeconds(100)); }
            if (!g_tx_net && !UsbReady()) { LogLine("   nvstream: USB not Configured (no host, or \"usb\" absent from the arm file) - not streaming"); VicStage("ns:no_usb"); return StreamEnd::ViewerGone; }
            ON_SCOPE_EXIT { ClockWatchStop(); };
            NvfSession s;
            if (geo != nullptr && !s.SetGeometry(*geo, "nvstream")) { VicStage("ns:geometry"); return StreamEnd::Failed; }
            if (geo != nullptr) { s.PrepareSlots(dbg, slot_base, "nvstream"); }
            /* M93: the first frame decides the size. A 1280x720 picture in the
             * corner of the 1920x1080 surface (handheld) streams at 720p; full
             * 1920x1080 content (docked, or a game told it is docked) streams
             * at native 1080p - M92 Run S measured 10.5 ms of work per 1080p
             * frame. "cap720" in the arm file keeps the old downscale. */
            {
                u64 rn = 0; u32 sg = 0;
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nvstream: %s", SlotReadFailure()); return StreamEnd::GameGone; }
                s.Decide("nvstream");
            }
            /* v0.7.25 test: later frames converted where the game drew them */
            s.ip_ready = g_stream_inplace && !g_uvc_mode;   /* the webcams copy as before: in place is untested there */
            if (s.ip_ready) { LogLine("   nvstream: in place - the VIC reads the game's buffers, no copy"); }
            /* v0.1.1b: any 1920x1080 surface, not only MK8's layout.
             * v0.4: a webcam sends the size its host committed to, whatever
             * the game draws - the VIC scales either way (up, too) */
            const bool uvc = g_uvc_mode;
            s.dyn_vic = uvc;               /* v0.7.16: the viewer scales a dynamic crop itself */
            u32 uvc_w = 0, uvc_h = 0;
            if (uvc) { UvcFrameSize(std::addressof(uvc_w), std::addressof(uvc_h)); g_uvc_new_consumer.store(false, std::memory_order_relaxed); }
            const bool fits1080 = g_ind_size >= NvfArenaBase + Layout1080().arena_size_pipe;
            /* v0.7.13: a surface other than 1920x1080 stays at 720p even when
             * more than 1280x720 of it is shown - SMO docked (1600x900, dynamic
             * resolution below that) at 1080p looked no better than 720p at the
             * same bitrate, and cost fps and a frame of latency (Run v0713-smo2) */
            /* v0.7.20 (#65): scale_to_1080 - such a picture goes up to 1080p
             * instead, for a big screen; off by default for the reasons above */
            const bool up1080 = !uvc && g_scale1080.load(std::memory_order_relaxed) && !s.corner &&
                                s.src.w > 1280 && s.src.h > 720 && s.src.w <= 1920 && s.src.h <= 1080 && !(s.src.w == 1920 && s.src.h == 1080);
            const bool src1080 = !s.corner && ((s.src.w == 1920 && s.src.h == 1080) || up1080) && !g_cap720_armed;
            bool full1080 = uvc ? (uvc_w == 1920 && fits1080) : (src1080 && fits1080);
            /* v0.7.18: the viewer records - the size the recording started at,
             * the VIC scaling whatever is drawn to it (as for a webcam): the HOME
             * menu's 720p goes up to 1080p, a 1080p picture down to 720p, and the
             * MP4 stays one file (#44) */
            u32 lock = (live && !uvc) ? g_size_lock.load(std::memory_order_relaxed) : 0;
            if (lock == ~0u) {
                lock = full1080 ? (1920u << 16 | 1080u) : (1280u << 16 | 720u);
                g_size_lock.store(lock, std::memory_order_relaxed);
            }
            const bool lock1080 = lock != 0 && (lock >> 16) == 1920;
            /* v0.7.18: a 1080p picture (or a 1080p recording) on a donor taken
             * smaller beside the Album or System Settings, with the room back: one
             * more setup on the full one (about a second) rather than the whole
             * session at 720p */
            {
                const bool want1080 = uvc ? uvc_w == 1920
                                          : (lock != 0 ? lock1080 : src1080);
                if (live && want1080 && !fits1080 && g_donor_mode && DonorCanGrow()) {
                    g_donor_regrow.store(true, std::memory_order_relaxed);
                    return StreamEnd::Regrow;
                }
            }
            if (lock != 0) {
                if (lock1080 && !fits1080) { LogLine("   nvstream: the recording is 1080p but the capture region holds 720p only - 720p"); }
                if (full1080 != (lock1080 && fits1080)) {
                    LogLine("   nvstream: the viewer records at %ux%u - the picture is scaled to it", lock >> 16, lock & 0xFFFF);
                }
                full1080 = lock1080 && fits1080;
            }
            if (uvc && uvc_w == 1920 && !fits1080) { LogLine("   nvstream: webcam asked for 1080p but the capture region is too small - sending 720p"); }
            u32 uvc_drops = uvc ? UvcDroppedCount() : 0;
            s.lay = full1080 ? std::addressof(Layout1080()) : nullptr;
            const NvfLayout &L = s.Lay();
            /* M94: at 1080p one encode stays in flight while the next frame is
             * read and converted into the other picture (Run T2: read 12.4 +
             * VIC 2.2 + NVENC 5.6 ms, run one after another = 37 fps). It costs
             * about a frame of latency, so 720p (which fits 16.7 ms as it is)
             * keeps the sequential path. */
            /* v0.7.20: a picture larger than 720p streamed at 720p (the VIC
             * scales it down - Metroid Dread's 1600x900, a docked game with
             * max_resolution = 720) reads 6-9 MB a frame, 10-40 ms at stock
             * clocks, and its encode and send (2-4 ms) came after that read
             * every trip (logs/github-issues/50-beta4-dread). Pipelined like
             * 1080p, they overlap the next read; early and mid-read collection
             * send each frame as soon as it is encoded, so the frame of latency
             * M94 measured before early collection is not paid. */
            const bool big720 = !uvc && !full1080 && !s.corner && (s.src.w > 1280 || s.src.h > 720) &&
                                g_ind_size >= NvfArenaBase + Layout720().arena_size_pipe;
            const bool pipe = full1080 || big720;
            s.arena_size = pipe ? L.arena_size_pipe : (gop != 0 ? L.arena_size_p : L.arena_size);   /* same base: past both stream stages */
            LogLine("   nvstream: encoding %ux%u%s%s%s", L.w, L.h, uvc ? " for the webcam" : "",
                    full1080 ? (up1080 ? " (1920x1088 coded, SPS-cropped; the VIC scales the picture up - scale_to_1080)" : " (1920x1088 coded, SPS-cropped)")
                             : (s.corner ? " (the handheld picture, 1:1)" : " (the VIC scales the picture)"),
                    pipe ? "; pipelined: the next frame is read while this one encodes" : "");
            if (!s.Open(vfd, nvmap_fd, cmd_handle, vsyncpt, cfg_addr, "nvstream")) { VicStage("ns:open_FAILED"); return g_engine_wedged ? StreamEnd::EngineStall : StreamEnd::Failed; }
            if (live) {
                g_live_w.store(L.w, std::memory_order_relaxed);
                g_live_h.store(L.h, std::memory_order_relaxed);
                g_live_state.store(LiveState_Streaming, std::memory_order_relaxed);
                g_streaming_now.store(true, std::memory_order_relaxed);
                SetViewerReason(ViewerReason_None);
                if (g_memory_boost.load(std::memory_order_relaxed)) { MemoryBoost(true); }   /* v0.7.20 */
            }
            ON_SCOPE_EXIT { g_streaming_now.store(false, std::memory_order_relaxed); UsbByeStop(); MemoryBoost(false); };
            /* v0.6: the P setup, and the bitrate experiment's variants of it.
             * grc's P setup (ours since M85) searches motion only from the
             * zero vector and this frame's neighbours - no temporal hint (last
             * frame's vector here) - so fast motion falls back to intra (the
             * Run AK race: 40-45 % of each P frame). Variant bit 0: P frames
             * at QP+2 (both QP fields of the P setup; the IDR setup keeps qp).
             * Bit 1: the temporal hint on.
             *
             * Run AL (the experiment, 1080p MK8D racing, P size / I size per
             * 10 s window): B -25 %, C -4 % (intra 27 -> 21 %), D -13 %; the
             * temporal hint never stalled. x264 veryfast at the same QP 20 on
             * the same frames needs 89 % of our bits: the encoder is not the
             * problem, QP 20 is simply expensive. v0.6 streams with D. */
            static const char *const AbName[4] = { "A grc's (baseline)", "B P QP+2", "C temporal hint", "D P QP+2 + temporal hint" };
            constexpr u32 ProductionVariant = 3;
            u32 ab_variant = 0;
            /* v0.7: the QP this stream codes at now - the quality setting, or
             * higher while the network rate control needs it (below) */
            u8 cur_qp = qp;
            auto prep_p = [&](u32 v) {
                u8 *ps = s.x.a + L.off_setup_p;
                std::memcpy(ps, L.p_setup, 0x1000);
                const u8 pq = static_cast<u8>((v & 1) ? (cur_qp + 2 > 51 ? 51 : cur_qp + 2) : cur_qp);
                ps[SetupRcQpP] = pq;
                ps[SetupRcQpI] = pq;
                if (v & 2) {
                    const auto *pic = reinterpret_cast<const nvenc_h264_drv_pic_setup_s *>(ps);
                    const u32 mo = pic->pic_control.me_control_offset;
                    if (mo != 0 && mo + sizeof(nvenc_h264_me_control_s) <= 0x1000) {
                        auto *me = reinterpret_cast<nvenc_h264_me_control_s *>(ps + mo);
                        me->predsrc.self_temporal_enable = 1;
                        me->predsrc.self_temporal_search = 1;
                        me->predsrc.self_temporal_refine = 1;
                        me->predsrc.self_temporal_stamp_l0 = 1;    /* the 9-point shape around it */
                    }
                }
                armDCacheFlush(ps, 0x1000);
            };
            if (gop != 0) { prep_p(g_nvab_armed && live ? 0 : ProductionVariant); }
            u32 enc_hz = 0;
            if (!s.EnsureClock("nvstream", std::addressof(enc_hz))) {
                LogLine("   nvstream: NOT submitting - NVENC clock not established (%u Hz)", enc_hz);
                VicStage("ns:no_clock");
                return StreamEnd::Failed;
            }
            s.SetSetupByte(SetupRcQpI, qp);

            const size_t HdrsLen = L.hdrs_len;
            const u32 max_frame = static_cast<u32>(StreamStageSize - HdrsLen);   /* what a stage buffer holds */
            std::memcpy(g_stream_stage[0], L.hdrs, HdrsLen);
            std::memcpy(g_stream_stage[1], L.hdrs, HdrsLen);

            const u32 refs[2] = { L.off_ref_out, L.off_ref_b };
            const u32 mes[2]  = { L.off_me_a, L.off_me_b };
            u32 size_changes = 0;
            g_vic_quiet = true;
            u32 parity = 0, urb = 0, sent = 0, errs = 0, dropped = 0, done = 0, clock_fixes = 0;
            u32 audio_seq = 0;
            u64 audio_bytes = 0;
            /* v0.3: game audio rides along while this stream runs */
            if (live && !uvc) { AudioAttachRing(g_audio_ring); g_audio_active.store(g_audio_enabled.load(std::memory_order_relaxed), std::memory_order_relaxed); }
            ON_SCOPE_EXIT { g_audio_active.store(false, std::memory_order_relaxed); AudioDetachRing(); };
            u32 idrs = 0, pos = 0, n_i = 0, n_p = 0, last_sent = ~0u, last_vic = ~0u, last_pos = 0;
            bool pending = false, stalled = false, need_idr = true;
            bool said_long_gop = false;    /* v0.7.13 */
            u32 key_requests = 0;
            if (live) { g_viewer_key_request.store(false, std::memory_order_relaxed); UsbByeStop(); }   /* it starts with one anyway; v0.7.20: an old goodbye means nothing now */
            SizeCheck size_check(s.corner);   /* v0.7.8: the 720p/1080p check, shared with the webcam */
            /* v0.6: the experiment's window (one variant) */
            u64 ab_bytes_p = 0, ab_bytes_i = 0, ab_intra = 0, ab_inter = 0, ab_qp = 0, ab_t0 = armTicksToNs(armGetSystemTick());
            u32 ab_np = 0, ab_ni = 0, ab_frames = 0, ab_window = 0;
            /* v0.7: the network rate control's state, and what it did per window */
            u32 rc_frames = 0, rc_busy_sum = 0, rc_busy_n = 0;
            u8 rc_qp_min = 51, rc_qp_max = 0;
            const bool ab = live && g_nvab_armed && gop != 0;
            if (ab) { LogLine("   nvab: bitrate experiment - P-frame variants A/B/C/D, 600 frames each, repeating"); }
            const char *why = "all frames sent";
            StreamEnd end = StreamEnd::Done;
            u64 s_read = 0, s_vic = 0, s_enc = 0, s_copy = 0, s_usb = 0, s_bytes = 0, m_work = 0, m_bytes = 0;
            u64 s_bytes_i = 0, s_bytes_p = 0, s_age = 0, m_age = 0;
            /* M86: Run K had one 320 ms frame and no way to say where. Keep
             * each stage's maximum, and the breakdown of the first stalls
             * (work > 50 ms), logged with the progress lines, not in the loop. */
            u64 m_read = 0, m_vic = 0, m_enc = 0, m_copy = 0, m_usbw = 0;
            struct Stall { u32 frame; u32 read_us, vic_us, enc_us, usbw_us, copy_us; u64 at_ms; u32 wall_us, idle_us, ran_us; s32 core; };
            /* v0.7.24 (#57 #110 #112): a stall says whether this thread's core
             * sat idle (waiting on a lock or an engine) or was busy with other
             * threads (this one starved), and how long this one ran - per
             * frame, the current core's idle ticks and this thread's run ticks */
            u64 cpu_t_prev = armGetSystemTick(), cpu_idle_prev = 0, cpu_ran_prev = 0;
            s32 cpu_core_prev = -1;
            auto cpu_sample = [&](u32 *wall_us, u32 *idle_us, u32 *ran_us, s32 *core_out) {
                const s32 core = svc::GetCurrentProcessorNumber();
                u64 idle = 0, ran = 0;
                static_cast<void>(svc::GetInfo(std::addressof(idle), svc::InfoType_IdleTickCount, svc::InvalidHandle, static_cast<u64>(core)));
                static_cast<void>(svc::GetInfo(std::addressof(ran), svc::InfoType_ThreadTickCount, svc::PseudoHandle::CurrentThread, static_cast<u64>(-1)));
                const u64 t = armGetSystemTick();
                const bool same = core == cpu_core_prev;
                *wall_us = static_cast<u32>(armTicksToNs(t - cpu_t_prev) / 1000);
                *idle_us = same && idle >= cpu_idle_prev ? static_cast<u32>(armTicksToNs(idle - cpu_idle_prev) / 1000) : ~0u;
                *ran_us = ran >= cpu_ran_prev ? static_cast<u32>(armTicksToNs(ran - cpu_ran_prev) / 1000) : ~0u;
                *core_out = core;
                cpu_t_prev = t; cpu_idle_prev = idle; cpu_ran_prev = ran; cpu_core_prev = core;
            };
            Stall stalls[8] = {};
            u32 n_stalls = 0, n_stalls_logged = 0;
            u32 viewer_gaps = 0;   /* M86b: USB waits > 500 ms, each followed by an IDR */
            u32 pic = NvfPictureIndex + 0x100;
            const u32 q0 = g_queue_count.load(std::memory_order_relaxed);
            const u64 loop_t0 = armTicksToNs(armGetSystemTick());
            u32 q_window = q0;
            u64 t_window = loop_t0;
            /* One encode "in flight": submitted, not yet collected. Collecting
             * it waits for NVENC, then sends the frame exactly as before. */
            struct InFlight { bool active; u32 i; u32 pic; u32 fence; u64 t_submit; bool is_idr; u32 pos; u64 present_ns, rn, vic_ns, t0, t1, flush_ns; u32 crop = 0; bool center = false; };
            u64 w_read = 0, w_flush = 0, w_vic = 0, w_enc = 0, w_fence0 = 0;
            u64 w_u_wait = 0, w_u_audio = 0, w_u_hdr = 0, w_u_post = 0;   /* v0.7.21: where the USB time of a frame goes */
            u32 w_u_audio_n = 0, w_u_n = 0;
            u64 lp_cap = 0, lp_vic = 0, lp_col = 0, lp_sub = 0, lp_slp = 0, lp_poll0 = 0;   /* v0.7.21: where one trip round the loop goes */
            u32 lp_n = 0;
            u64 lt_cap = 0, lt_vic = 0, lt_col = 0, lt_sub = 0, lt_slp = 0, lt_n = 0;   /* the same over the session */
            const u64 lt_t0 = armTicksToNs(armGetSystemTick());
            u32 w_n = 0, w_sent0 = 0, w_fwait0 = 0, w_ready0 = 0, w_waited0 = 0, w_drop0 = 0;
            u64 w_t0 = armTicksToNs(armGetSystemTick());
            InFlight fl = {};
            /* The worker's own priority (53 for the kernel) is below the game's
             * threads and the file system's (44-47): every wake-up between the
             * engines and USB waited for them, 2-3 times as long in a busy game
             * as in a menu. Reading in place, a frame costs little CPU, so the
             * stream runs just below the threads that answer the game (40) - on
             * core 3 only, never in front of the game on its own cores. With the
             * frame copied it stays low: megabytes a frame up here would hold up
             * the file system. */
            constexpr s32 StreamThreadPriority = ServerThreadPriority + 1;
            const s32 low_prio = os::GetThreadPriority(os::GetCurrentThread());
            bool prio_up = false;
            auto stream_prio = [&](bool up) {
                if (up == prio_up) { return; }
                prio_up = up;
                if (up) {
                    if (g_stream_any_core) { os::SetThreadCoreMask(os::GetCurrentThread(), 3, 0x8); }
                    os::ChangeThreadPriority(os::GetCurrentThread(), StreamThreadPriority);
                } else {
                    os::ChangeThreadPriority(os::GetCurrentThread(), low_prio);
                    if (g_stream_any_core) { os::SetThreadCoreMask(os::GetCurrentThread(), 3, 0xF); }
                }
                LogLine("   nvstream: thread priority %s", up ? "raised (reading in place)" : "back to normal");
            };
            ON_SCOPE_EXIT { stream_prio(false); };
            const u32 curs[2]    = { L.off_cur, L.off_cur2 };
            const u32 curs_uv[2] = { L.off_cur_uv, L.off_cur2_uv };
            auto log_stalls = [&]() {
                const u32 upto = n_stalls < 8 ? n_stalls : 8;
                for (; n_stalls_logged < upto; ++n_stalls_logged) {
                    const Stall &k = stalls[n_stalls_logged];
                    LogLine("   nvstream: STALL at frame %u (+%llu ms): read %u us, VIC %u us, NVENC %u us, waiting for the previous USB transfer %u us, copy %u us; core %d idle %d us (-1: it changed cores), this thread ran %u us, of %u us",
                            k.frame, static_cast<unsigned long long>(k.at_ms), k.read_us, k.vic_us, k.enc_us, k.usbw_us, k.copy_us, k.core, static_cast<s32>(k.idle_us), k.ran_us, k.wall_us);
                }
            };
            /* v0.7.12: the console-side age of what was sent, per A/B half */
            u64 ab_age_sum = 0, ab_age_max = 0, ab_cp_sum = 0, ab_enc_sum = 0, ab_read_sum = 0;
            u32 ab_age_n = 0, early_collects = 0;
            /* v0.7.21: the same over the whole session, [0] the ON halves, [1] the
             * OFF ones - a release install keeps only the newest 8 KB of a
             * stream's lines, so the per-half lines of a long run are lost */
            struct AbTotal { u64 age, cp, enc, read, ns; u32 n, halves, mids; };
            AbTotal ab_tot[2] = {};
            u64 ec_t0 = armTicksToNs(armGetSystemTick());
            /* v0.7.12: where a frame's console age goes, per log window -
             * present -> copied (queue + GPU fence + the copy), -> submitted
             * (VIC, setup), -> noticed encoded, -> sent */
            u64 sp_copied = 0, sp_submit = 0, sp_enc = 0, sp_sent = 0;
            u32 sp_n = 0;
            /* v0.3: the game audio since the last time, as its own packet - only
             * with nothing else in flight on the endpoint. flags bit 3: 16-bit
             * stereo PCM; width = rate, height = channels. False: stop the loop
             * (why/end set). */
            auto send_audio = [&]() -> bool {
                if (!live || !g_audio_active.load(std::memory_order_relaxed)) { return true; }
                const size_t an = g_audio_stage != nullptr ? AudioTake(g_audio_stage, AudioStageSize) : 0;
                if (an == 0) { return true; }
                const u64 ta = armTicksToNs(armGetSystemTick());
                SftHdrWire ah = {};
                ah.magic = 0x52544653u;
                ah.version = 2;
                ah.flags = 8;
                ah.width = 48000; ah.height = 2;
                ah.length = static_cast<u32>(an);
                ah.kind = audio_seq++;
                std::memcpy(g_usb_hdr, std::addressof(ah), sizeof(ah));
                size_t as = 0;
                if (!UsbSendBuffer(g_usb_hdr, sizeof(SftHdrWire), std::addressof(as)) ||
                    !UsbSendBuffer(g_audio_stage, an, std::addressof(as))) {
                    why = "USB audio send failed (viewer gone?)"; end = StreamEnd::ViewerGone; return false;
                }
                audio_bytes += an;
                w_u_audio += armTicksToNs(armGetSystemTick()) - ta; ++w_u_audio_n;
                return true;
            };
            /* Over USB the audio goes out while NVENC works on the frame, not
             * between the finished frame and its send: there it held every
             * picture up by 0.4-1.2 ms. A network send can block for long, so
             * that keeps the audio in front of the frame. */
            const bool audio_early = live && !uvc && !g_tx_net;
            /* true: stop the loop (why/end set) */
            auto collect = [&](InFlight &f) -> bool {
                f.active = false;
                const u64 w0 = armTicksToNs(armGetSystemTick());
                nvenc_pic_stat_s st = {};
                u64 en = 0;
                const int r = NvfWaitDone(s.x, f.pic, f.fence, f.t_submit, std::addressof(st), std::addressof(en));
                if (r == 2) {
                    g_vic_quiet = false;
                    if (s.Stall("nvstream", f.is_idr ? "stream (IDR)" : "stream (P)")) { why = "NVENC was late - restarting"; end = StreamEnd::Failed; return true; }
                    stalled = true; why = "NVENC stalled"; end = StreamEnd::EngineStall; return true;
                }
                const u64 t3 = armTicksToNs(armGetSystemTick());
                const u64 enc_wait = t3 - w0;       /* what the encode cost us beyond the overlap */
                const u32 bytes = st.total_bit_count / 8;
                if (st.ucode_error_status != 0 || bytes == 0 || st.bitstream_start_pos != 0 || bytes > max_frame) {
                    ++errs;
                    need_idr = true;       /* never predict from a frame we did not send */
                    pos = 0;
                    return false;
                }
                if (f.is_idr) { ++idrs; need_idr = false; }
                if (ab) {
                    ++ab_frames;
                    if (f.is_idr) { ab_bytes_i += bytes; ++ab_ni; }
                    else { ab_bytes_p += bytes; ++ab_np; ab_intra += st.intra_mb_count; ab_inter += st.inter_mb_count; ab_qp += st.avgQP; }
                }
                last_pos = f.pos;
                pos = f.pos + 1;

                /* v0.4 webcam: the sender thread chunks the frame into UVC
                 * payloads; it takes one frame at a time, so waiting for the
                 * previous one also frees its stage buffer */
                if (uvc) {
                    const u64 t4u = armTicksToNs(armGetSystemTick());
                    if (pending) { UvcWaitSent(); ++sent; pending = false; }
                    if (!g_uvc_streaming.load(std::memory_order_relaxed)) { why = "the camera app closed (host detached)"; end = StreamEnd::ViewerGone; return true; }
                    armDCacheFlush(s.x.a + L.off_bits, bytes);
                    std::memcpy(g_stream_stage[parity] + HdrsLen, s.x.a + L.off_bits, bytes);
                    UvcQueueFrame(g_stream_stage[parity], HdrsLen + bytes);
                    pending = true;
                    parity ^= 1;
                    last_sent = f.i;
                    const u64 t6u = armTicksToNs(armGetSystemTick());
                    const u64 age = (f.present_ns != 0 && t6u > f.present_ns) ? t6u - f.present_ns : 0;
                    if (t4u - t3 > UINT64_C(500000000)) { ++viewer_gaps; }
                    ++done;
                    ++w_n; w_read += f.rn; w_flush += f.flush_ns; w_vic += f.vic_ns; w_enc += enc_wait; LiveFrameSent(f.rn, f.vic_ns);
                    s_read += f.rn; s_vic += f.vic_ns; s_enc += enc_wait; s_usb += t6u - t3;
                    s_bytes += bytes;
                    if (f.is_idr) { s_bytes_i += bytes; ++n_i; } else { s_bytes_p += bytes; ++n_p; }
                    s_age += age;
                    if (age > m_age) { m_age = age; }
                    if (bytes > m_bytes) { m_bytes = bytes; }
                    return false;
                }
                /* the previous transfer has had this whole frame to finish in */
                if (pending) {
                    size_t got = 0;
                    if (!UsbWaitAsync(urb, std::addressof(got))) { pending = false; why = "USB transfer did not complete (viewer gone?)"; end = StreamEnd::ViewerGone; return true; }
                    ++sent;
                    pending = false;
                }
                const u64 t3w = armTicksToNs(armGetSystemTick());
                w_u_wait += t3w - t3;
                if (!audio_early && !send_audio()) { return true; }
                /* v0.7.24: Report a problem - a piece of the log a frame, while asked */
                if (!ViewerReportPump(ReportLink::Stream, 1)) { why = "USB report send failed (viewer gone?)"; end = StreamEnd::ViewerGone; return true; }
                const u64 t4 = armTicksToNs(armGetSystemTick());
                armDCacheFlush(s.x.a + L.off_bits, bytes);
                std::memcpy(g_stream_stage[parity] + HdrsLen, s.x.a + L.off_bits, bytes);
                const u32 payload = static_cast<u32>(HdrsLen + bytes);
                const u64 t5 = armTicksToNs(armGetSystemTick());
                const u64 age = (f.present_ns != 0 && t5 > f.present_ns) ? t5 - f.present_ns : 0;
                if (age != 0) { ab_age_sum += age; ++ab_age_n; ab_read_sum += f.rn; if (age > ab_age_max) { ab_age_max = age; } }
                if (age != 0 && f.t1 > f.present_ns && f.t_submit >= f.t1 && w0 >= f.t_submit && t5 >= w0) {
                    sp_copied += f.t1 - f.present_ns; sp_submit += f.t_submit - f.t1; sp_enc += w0 - f.t_submit; sp_sent += t5 - w0; ++sp_n;
                    ab_cp_sum += f.t1 - f.present_ns; ab_enc_sum += w0 - f.t_submit;
                }
                SftHdrWire h = {};
                h.magic = 0x52544653u;        /* "SFTR" */
                h.version = 2;
                h.flags = static_cast<u16>(2 | (f.is_idr ? 4 : 0) | (f.crop != 0 ? 32 : 0) | (f.crop != 0 && f.center ? 64 : 0) | VPadHdrFlag());   /* bit 1: H.264 AU; bit 2: IDR; bit 5: crop; bit 6: it is centred; v0.7.20 bit 7: send the controller */
                h.width = L.w; h.height = L.h;
                h.stride = static_cast<u32>(age / 1000);               /* M85: console-side age, us */
                h.length = payload;
                h.block_h_log2 = f.crop;      /* v0.7.16: with bit 5, the part of the picture to show (w << 16 | h, from the top left) */
                h.kind = f.i;                 /* frame number */
                std::memcpy(g_usb_hdr, std::addressof(h), sizeof(h));
                size_t hs = 0;
                if (!UsbSendBuffer(g_usb_hdr, sizeof(SftHdrWire), std::addressof(hs))) { why = "USB header send failed (viewer gone?)"; end = StreamEnd::ViewerGone; return true; }
                const u64 t5h = armTicksToNs(armGetSystemTick());
                if (!UsbPostAsync(g_stream_stage[parity], payload, std::addressof(urb))) { why = "USB post failed"; end = StreamEnd::ViewerGone; return true; }
                w_u_hdr += t5h - t5; w_u_post += armTicksToNs(armGetSystemTick()) - t5h; ++w_u_n;
                pending = true;
                parity ^= 1;
                last_sent = f.i;
                const u64 t6 = armTicksToNs(armGetSystemTick());
                /* M86b: a USB wait this long means the reader changed (Run L:
                 * a viewer reopened inside the 5 s timeout and joined mid-GOP).
                 * Start the next frame from an IDR so it decodes at once. */
                if ((t4 - t3) > UINT64_C(500000000) || (t6 - t5) > UINT64_C(500000000)) { need_idr = true; ++viewer_gaps; }

                ++done;
                if (done == 1) { LogDefer(false); }   /* v0.7.14: the hand-over's lines, now the picture is back */
                ++w_n; w_read += f.rn; w_flush += f.flush_ns; w_vic += f.vic_ns; w_enc += enc_wait; LiveFrameSent(f.rn, f.vic_ns);
                s_read += f.rn; s_vic += f.vic_ns; s_enc += enc_wait; s_copy += t5 - t4; s_usb += (t4 - t3) + (t6 - t5);
                s_bytes += bytes;
                if (f.is_idr) { s_bytes_i += bytes; ++n_i; } else { s_bytes_p += bytes; ++n_p; }
                s_age += age;
                if (age > m_age) { m_age = age; }
                if (bytes > m_bytes) { m_bytes = bytes; }
                const u64 work = f.rn + f.vic_ns + enc_wait + (t6 - t3);
                if (work > m_work) { m_work = work; }
                u32 c_wall = 0, c_idle = 0, c_ran = 0;
                s32 c_core = -1;
                cpu_sample(std::addressof(c_wall), std::addressof(c_idle), std::addressof(c_ran), std::addressof(c_core));
                if (f.rn > m_read) { m_read = f.rn; }
                if (f.vic_ns > m_vic) { m_vic = f.vic_ns; }
                if (enc_wait > m_enc) { m_enc = enc_wait; }
                if (t4 - t3 > m_usbw) { m_usbw = t4 - t3; }
                if (t5 - t4 > m_copy) { m_copy = t5 - t4; }
                if (work > UINT64_C(50000000)) {
                    if (n_stalls < 8) {
                        stalls[n_stalls] = { f.i, static_cast<u32>(f.rn / 1000), static_cast<u32>(f.vic_ns / 1000),
                                             static_cast<u32>(enc_wait / 1000), static_cast<u32>((t4 - t3) / 1000),
                                             static_cast<u32>((t5 - t4) / 1000), (f.t0 - loop_t0) / 1000000, c_wall, c_idle, c_ran, c_core };
                    }
                    ++n_stalls;
                }
                return false;
            };

            /* M95: while Capture waits for the GPU to finish the next frame,
             * collect and send the previous one as soon as its encode is done
             * (Run U: fences avg 4.7 ms of otherwise idle waiting) */
            bool hook_stop = false;
            auto hook = [&]() -> bool {
                if (!fl.active || !NvfPollDone(s.x, fl.pic, fl.fence)) { return false; }
                if (collect(fl)) { hook_stop = true; }
                ++early_collects;
                return true;
            };
            /* M97: the overlay's fps readout, refreshed about once a second */
            u64 o_t0 = loop_t0;
            u32 o_sent0 = 0, o_q0 = q0;
            for (u32 i = 0; i < nframes; ++i) {
                u64 rn = 0; u32 sg = 0;
                const u64 t0 = armTicksToNs(armGetSystemTick());
                if (live && !g_stream_enabled.load(std::memory_order_relaxed)) { why = "turned off from the overlay"; end = StreamEnd::Disabled; break; }
                if (live && g_applet_needs_memory.load(std::memory_order_relaxed)) { why = "an applet needs the memory"; end = StreamEnd::Disabled; break; }
                if (live && g_reconfig_request.exchange(false, std::memory_order_relaxed)) { why = "new settings from the manager app"; end = StreamEnd::Reconfigure; break; }
                if (live && g_app_excluded.load(std::memory_order_relaxed)) { why = "this app was excluded"; end = StreamEnd::Disabled; break; }
                if (live && (i & 7) == 0 && UsbViewerSaidBye()) { why = "the viewer closed"; end = StreamEnd::ViewerGone; break; }   /* v0.7.12 */
                /* exp/detach-on-home: present stall is a probe only - loads also
                 * pause queueBuffer. Detach when HOME button / Album / applet
                 * confirms, or after home_fallback_ms (5 s, same as v0.7.16). */
                /* v0.7.14: streaming the HOME menu and a game comes to the front */
                if (live && g_ui_session_active.load(std::memory_order_relaxed) && g_game_presented_in_ui.load(std::memory_order_relaxed)) {
                    why = "a game is on screen"; end = StreamEnd::GameGone; break;
                }
                if (live && g_detach_on_home && !g_ui_session_active.load(std::memory_order_relaxed)) {
                    if (g_ui_stream_armed && GameIsBackground(g_live_pid.load(std::memory_order_relaxed))) {
                        LogLine("home: AM background - switching to UI capture");
                        why = "AM background"; end = StreamEnd::GameGone; break;
                    }
                    const u64 qt = g_queue_tick.load(std::memory_order_relaxed);
                    if (qt != 0) {
                        const u64 age_ms = armTicksToNs(armGetSystemTick() - qt) / UINT64_C(1000000);
                        const char *home_why = nullptr;
                        /* v0.7.17: 0.5 s with a web applet's menu over the game.
                         * Not while am says the game is in front: Super Mario
                         * 64 (3D All-Stars) stands still ~0.55 s between two
                         * areas with OfflineWeb open as always, and each door
                         * cost ~6 s of black picture */
                        const bool web_fast = age_ms >= 500 && !GameIsInFront(g_live_pid.load(std::memory_order_relaxed)) && WebMenuUp();
                        if (web_fast || HomeDetachShouldFire(age_ms, g_home_detach_ms, g_home_fallback_ms, std::addressof(home_why))) {
                            why = "HOME / game stopped presenting";
                            if (web_fast && home_why == nullptr) { home_why = "web menu over game"; }
                            LogLine("home: detach (%s) after present stall %llu ms (probe %u, fallback %u)",
                                    home_why != nullptr ? home_why : "?",
                                    static_cast<unsigned long long>(age_ms), g_home_detach_ms, g_home_fallback_ms);
                            if (HomeDetachKeepsEngines(home_why, web_fast)) {
                                LogLine("home: the HOME menu is streamed - the engines stay for its session");
                            } else {
                                /* Free the 42 MB donor before SwitchU Album inits,
                                 * and hold re-setup so a connected viewer does not
                                 * remount it mid-handoff. */
                                PrepareForHomeMenu();
                            }
                            end = StreamEnd::GameGone;
                            break;
                        }
                    }
                }
                /* v0.7.1: the game made new frame buffers (Minecraft loading a
                 * world): the ones we read are gone - start over on the new set */
                if (live && geo != nullptr && g_session_surface->generation != geo->generation) { why = "the game made new frame buffers"; end = StreamEnd::Reconfigure; break; }
                /* v0.4 webcam: a new commit starts from an IDR - or restarts the
                 * stream at the new size; a dropped frame breaks the P chain */
                if (uvc) {
                    if (g_uvc_new_consumer.exchange(false, std::memory_order_relaxed)) {
                        u32 nw = 0, nh = 0;
                        UvcFrameSize(std::addressof(nw), std::addressof(nh));
                        if (nw != uvc_w) { why = "the camera app asked for another size"; end = StreamEnd::Reconfigure; break; }
                        need_idr = true;
                    }
                    const u32 nd = UvcDroppedCount();
                    if (nd != uvc_drops) { uvc_drops = nd; need_idr = true; }
                    if (UvcHostStalled()) { why = "the camera app stopped reading"; end = StreamEnd::ViewerGone; break; }
                }
                if (live && t0 - o_t0 >= UINT64_C(1000000000)) {
                    const u32 qn = g_queue_count.load(std::memory_order_relaxed);
                    g_live_fps_x10.store(static_cast<u32>(static_cast<u64>(sent - o_sent0) * UINT64_C(10000000000) / (t0 - o_t0)), std::memory_order_relaxed);
                    g_live_game_fps_x10.store(static_cast<u32>(static_cast<u64>(qn - o_q0) * UINT64_C(10000000000) / (t0 - o_t0)), std::memory_order_relaxed);
                    o_t0 = t0; o_sent0 = sent; o_q0 = qn;
                }
                /* v0.7.12: early collection (PR #12), or A/B: on for the even
                 * 600-frame halves, off for the odd ones */
                const bool early = pipe && (g_early_collect == 1 || (g_early_collect == 2 && ((i / 600) & 1) == 0));
                /* v0.7.21: collecting between the pieces of a long read, on top of early collection */
                const u32 mid_mode = g_mid_collect.load(std::memory_order_relaxed);
                const bool mid = early && (mid_mode == 1 || (mid_mode == 2 && ((i / 600) & 1) == 0));
                if (pipe && (g_early_collect == 2 || mid_mode == 2) && i % 600 == 599) {
                    const u64 ab_dt = t0 > ec_t0 ? t0 - ec_t0 : 1;
                    const u64 ab_fps_x10 = static_cast<u64>(ab_age_n) * UINT64_C(10000000000) / ab_dt;
                    const u32 abn = ab_age_n ? ab_age_n : 1;
                    LogLine("   A/B early-collect %s, mid-read collect %s: console age avg %llu us (copied %llu, encoded %llu), max %llu us; read avg %llu us; %u frames sent, %llu.%llu fps; collected while idle %u, inside a read %u",
                            early ? "ON " : "OFF", mid ? "ON " : "OFF", static_cast<unsigned long long>(ab_age_sum / abn / 1000),
                            static_cast<unsigned long long>(ab_cp_sum / abn / 1000), static_cast<unsigned long long>(ab_enc_sum / abn / 1000),
                            static_cast<unsigned long long>(ab_age_max / 1000), static_cast<unsigned long long>(ab_read_sum / abn / 1000), ab_age_n,
                            static_cast<unsigned long long>(ab_fps_x10 / 10), static_cast<unsigned long long>(ab_fps_x10 % 10), early_collects, s.mid_collects);
                    {
                        AbTotal &tt = ab_tot[(early && (mid_mode != 2 || mid)) ? 0 : 1];
                        tt.age += ab_age_sum; tt.cp += ab_cp_sum; tt.enc += ab_enc_sum; tt.read += ab_read_sum; tt.ns += ab_dt;
                        tt.n += ab_age_n; ++tt.halves; tt.mids += s.mid_collects;
                    }
                    ab_age_sum = ab_age_max = ab_cp_sum = ab_enc_sum = ab_read_sum = 0; ab_age_n = 0; early_collects = 0; s.mid_collects = 0; ec_t0 = t0;
                }
                s.early_poll = early;
                s.mid_poll = mid;
                if (pipe && fl.active) {
                    s.idle_work = { [](void *p) -> bool { return (*static_cast<decltype(hook) *>(p))(); }, std::addressof(hook) };
                }
                s.ip_hold = live && ShotRequestPending();   /* a screenshot needs the copy */
                stream_prio(live && s.ip_ready && !s.ip_hold);
                s.early_ok = live && !uvc && s.ip_ready && !s.ip_hold;
                const bool got = s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg), std::addressof(dropped));
                if (got && early) { s.idle_work.Poll(); }   /* NVENC done during the copy: send before the VIC */
                s.idle_work = {};
                s.early_poll = false;
                s.mid_poll = false;
                if (hook_stop) { break; }
                if (!got) { why = SlotReadFailure(); if (live) { GameLeft(); } end = StreamEnd::GameGone; break; }
                const u64 present_ns = armTicksToNs(s.present_tick);
                const u64 t1 = armTicksToNs(armGetSystemTick());
                /* pipelined, frame i goes to the picture frame i-1 is NOT being encoded from */
                const u32 k = pipe ? (i & 1) : 0;
                {
                    const bool ev = s.early_taken && s.ip_slot >= 0;
                    const s32 ev_slot = s.ip_slot;
                    VicEarly ve = { s.early_fn, { s.early_fence[0], s.early_fence[1], s.early_fence[2], s.early_fence[3] }, false };
                    EncodeIdleWork vic_idle = {};
                    if (early && fl.active) { vic_idle = { [](void *p) -> bool { return (*static_cast<decltype(hook) *>(p))(); }, std::addressof(hook) }; }
                    if (ev) { g_vic_early = std::addressof(ve); ++s.early_jobs; }
                    else if (s.early_taken) { s.early_taken = false; s.WaitPresentFence(s.early_fn, s.early_fence); }   /* not in place after all */
                    g_vic_wait_idle = std::addressof(vic_idle);
                    bool vic_ok = s.Vic("ns:vic", curs[k]);
                    g_vic_early = nullptr;
                    if (vic_ok && ev && !ve.proven) {
                        /* it may have read a picture the GPU was still drawing: again, once it is whole */
                        s.EarlyFailed();
                        s.WaitPresentFence(ve.fence_n, ve.fence);
                        s.ip_slot = s.ip_ready ? ev_slot : -1;
                        vic_ok = s.Vic("ns:vic", curs[k]);
                    } else if (ev) {
                        s.early_bad_run = 0;
                    }
                    g_vic_wait_idle = nullptr;
                    s.early_taken = false;
                    if (!vic_ok) { why = "VIC did not complete"; end = StreamEnd::Failed; break; }
                    if (hook_stop) { break; }
                    s.vic_was_slow = !ev && armTicksToNs(armGetSystemTick()) - t1 > UINT64_C(8000000);
                }
                last_vic = i;
                /* M99: a screenshot from the frame just read (the stream
                 * pauses while the PNG is written, ~0.5 s) */
                if (live && TakeShotRequest()) { stream_prio(false); static_cast<void>(ShotFromSession(s)); }
                const u64 t2 = armTicksToNs(armGetSystemTick());

                /* collect frame i-1 before touching the setups or the bitstream */
                if (fl.active && collect(fl)) { break; }
                const u64 t2c = armTicksToNs(armGetSystemTick());

                /* this frame's place in the GOP: 0 is an IDR */
                /* v0.6: the experiment - every 600 frames, log the window and
                 * move to the next variant, from an IDR (the previous frame's
                 * encode was collected above: the P setup is free) */
                /* v0.7: network rate control. Run AO (docked 1080p on Wi-Fi):
                 * the link carried 20-29 Mbps; a fast race at Medium wants
                 * ~40, so frames queued - 7-30 fps and 100-350 ms of delay.
                 * Every 12 frames: the sender busy most of the time means the
                 * link is full - code coarser (QP up, faster the fuller);
                 * mostly idle, step back towards the chosen quality. Both
                 * setups change only here, between encodes. */
                if (g_tx_net && ++rc_frames >= 12) {
                    rc_frames = 0;
                    const u32 busy = NetBusyPercent();
                    u8 nq = cur_qp;
                    if (busy > 97 && nq < 44) { nq = static_cast<u8>(nq + 3 > 44 ? 44 : nq + 3); }
                    else if (busy > 85 && nq < 44) { nq = static_cast<u8>(nq + 1); }
                    else if (busy < 55 && nq > qp) { nq = static_cast<u8>(nq - 1); }
                    rc_busy_sum += busy; ++rc_busy_n;
                    if (nq < rc_qp_min) { rc_qp_min = nq; }
                    if (nq > rc_qp_max) { rc_qp_max = nq; }
                    if (nq != cur_qp) {
                        cur_qp = nq;
                        s.SetSetupByte(SetupRcQpI, cur_qp);
                        if (gop != 0) { prep_p(g_nvab_armed ? ab_variant : ProductionVariant); }
                    }
                }
                if (ab && ab_frames >= 600) {
                    const u64 now_ab = armTicksToNs(armGetSystemTick());
                    const u64 mbs = ab_intra + ab_inter;
                    const u64 fps_x10 = now_ab > ab_t0 ? static_cast<u64>(ab_frames) * UINT64_C(10000000000) / (now_ab - ab_t0) : 0;
                    LogLine("   nvab #%u %s: %u P avg %llu KB, %u I avg %llu KB, P intra %llu.%llu%%, P avgQP %llu, %llu.%llu fps -> %llu Mbps at 60",
                            ab_window, AbName[ab_variant],
                            ab_np, static_cast<unsigned long long>(ab_np ? ab_bytes_p / ab_np / 1024 : 0),
                            ab_ni, static_cast<unsigned long long>(ab_ni ? ab_bytes_i / ab_ni / 1024 : 0),
                            static_cast<unsigned long long>(mbs ? ab_intra * 1000 / mbs / 10 : 0), static_cast<unsigned long long>(mbs ? ab_intra * 1000 / mbs % 10 : 0),
                            static_cast<unsigned long long>(ab_np ? ab_qp / ab_np : 0),
                            static_cast<unsigned long long>(fps_x10 / 10), static_cast<unsigned long long>(fps_x10 % 10),
                            static_cast<unsigned long long>((ab_bytes_p + ab_bytes_i) * 8 * 60 / ab_frames / 1000000));
                    ab_bytes_p = ab_bytes_i = ab_intra = ab_inter = ab_qp = 0;
                    ab_np = ab_ni = ab_frames = 0;
                    ab_t0 = now_ab;
                    ++ab_window;
                    ab_variant = (ab_variant + 1) & 3;
                    prep_p(ab_variant);
                    need_idr = true;
                }
                /* v0.7.13: the viewer asked for one (a new decoder, a recording
                 * starting). Over TCP nothing is lost, so a keyframe is only
                 * for such a start: to a viewer that asks, the network sends
                 * one every 240 frames on Wi-Fi - each is up to ~20 P frames'
                 * worth, and on a busy link it held the stream up ~0.2 s every
                 * second (creeper3010, #7) - the P frames get those bits instead.
                 * exp/net-ethernet: wired uses 60 so mid-join / seek recovers
                 * faster without the Wi-Fi stall risk. */
                if (live && g_viewer_key_request.exchange(false, std::memory_order_relaxed)) { need_idr = true; ++key_requests; }
                /* Over USB nothing is lost either, and a viewer that needs a
                 * keyframe asks for one (SFTK) or gets one from the >500 ms
                 * gap when it (re)joins. A 720p IDR is ~15-20 P frames' worth
                 * (Run AG: 207 KB vs 10.5 KB): every 60 frames it was a
                 * once-a-second spike in encode, transfer and decode time -
                 * live USB uses usb_keyframe_interval (applet_mitm_gop.hpp) */
                const bool wired = g_net_wired.load(std::memory_order_relaxed);
                const u32 gop_now = keyframe::Choose(g_tx_net, live, uvc, gop, g_viewer_can_ask.load(std::memory_order_relaxed), wired,
                                                     g_usb_gop.load(std::memory_order_relaxed));
                if (gop_now != gop && !said_long_gop) {
                    said_long_gop = true;
                    if (g_tx_net) {
                        LogLine("   nvstream: network keyframes on demand + every %u frames (%s; setting: %u)",
                                gop_now, wired ? "wired" : "wifi", gop);
                    } else {
                        LogLine("   nvstream: USB keyframes on demand + every %u frames (setting: %u; usb_keyframe_interval = 0 turns this off)",
                                gop_now, gop);
                    }
                }
                if (gop == 0 || need_idr || pos >= gop_now) { pos = 0; }
                NvfJob j;
                j.setup = L.off_setup;
                j.ref_out = refs[pos & 1];
                j.cur = curs[k];
                j.cur_uv = curs_uv[k];
                if (pos == 0) {
                    s.SetSetupByte(SetupIdrPicId, static_cast<u8>(idrs & 1));
                } else {
                    const u16 fn = static_cast<u16>(pos % nvenc_grc_p::MaxFrameNum);
                    const u16 poc = static_cast<u16>((2 * pos) % nvenc_grc_p::MaxPocLsb);
                    std::memcpy(s.x.a + L.off_setup_p + SetupFrameNum, std::addressof(fn), 2);
                    std::memcpy(s.x.a + L.off_setup_p + SetupFrameNum + 2, std::addressof(poc), 2);
                    armDCacheFlush(s.x.a + L.off_setup_p + (SetupFrameNum & ~0x3Fu), 0x40);
                    j.setup  = L.off_setup_p;
                    j.ref_in = refs[(pos - 1) & 1];
                    j.me_in  = mes[(pos - 1) & 1];
                    j.me_out = mes[pos & 1];
                }
                fl = InFlight{ true, i, pic++, 0, 0, pos == 0, pos, present_ns, rn, t2 - t1, t0, t1, s.last_flush_ns, s.dyn_out, s.dyn_center };
                if (NvfSubmit(s.x, fl.pic, j, std::addressof(fl.fence), std::addressof(fl.t_submit)) != 0) {
                    fl.active = false; why = "NVENC submit rejected"; end = StreamEnd::Failed; break;
                }
                if (audio_early) {
                    const u64 te = armTicksToNs(armGetSystemTick());
                    if (pending) {
                        size_t got_prev = 0;
                        pending = false;
                        if (!UsbWaitAsync(urb, std::addressof(got_prev))) { why = "USB transfer did not complete (viewer gone?)"; end = StreamEnd::ViewerGone; break; }
                        ++sent;
                        w_u_wait += armTicksToNs(armGetSystemTick()) - te;
                    }
                    if (!send_audio()) { break; }
                    if (armTicksToNs(armGetSystemTick()) - te > UINT64_C(500000000)) { need_idr = true; ++viewer_gaps; }   /* M86b, as in collect */
                }
                if (!pipe && collect(fl)) { break; }
                const u64 t3s = armTicksToNs(armGetSystemTick());
                lp_cap += t1 - t0; lp_vic += t2 - t1; lp_col += t2c - t2; lp_sub += t3s - t2c; ++lp_n;
                lt_cap += t1 - t0; lt_vic += t2 - t1; lt_col += t2c - t2; lt_sub += t3s - t2c; ++lt_n;

                /* M93/v0.7.1-v0.7.8: has the game switched between a 720p and a
                 * 1080p picture (docked/undocked, ReverseNX)? SizeCheck: a few
                 * 4-byte reads around the 720p corner and the game's crop, every
                 * 250 ms. */
                if (live && s.size_check_ok) {
                    const s32 sl = g_queue_slot.load(std::memory_order_relaxed);
                    if (const char *r = size_check.Step(dbg, s.SlotAddr(slot_base, sl), sl, s.src.stride_px, s.src.blk_h_log2)) {
                        ++size_changes;
                        g_size_restart_gen = g_game_surface.generation;
                        why = r;
                        end = StreamEnd::Reconfigure;
                        break;
                    }
                }
                /* every ~10 s (~60 s live): the clock (re-ensured if it fell)
                 * and a progress line, so a stream that dies midway says how
                 * far it got */
                if ((i + 1) % progress_every == 0) {
                    log_stalls();
                    {
                        const u64 wn = armTicksToNs(armGetSystemTick());
                        const u32 wd = w_n ? w_n : 1;
                        const u32 fw = s.fence_waits - w_fwait0;
                        const u64 wfps = wn > w_t0 ? static_cast<u64>(sent - w_sent0) * UINT64_C(10000000000) / (wn - w_t0) : 0;
                        {
                            u32 cpu_hz = 0, emc_hz = 0;
                            static_cast<void>(ClockRateOf(0x40000001u /* CPU */, std::addressof(cpu_hz)));
                            static_cast<void>(ClockRateOf(0x40000039u /* EMC */, std::addressof(emc_hz)));
                            const u32 sn = sp_n ? sp_n : 1;
                            LogLine("   nvstream age split avg us: present->copied %llu, ->submitted %llu, ->encoded %llu, ->sent %llu (%u frames); CPU %u MHz, memory %u MHz",
                                    static_cast<unsigned long long>(sp_copied / sn / 1000), static_cast<unsigned long long>(sp_submit / sn / 1000),
                                    static_cast<unsigned long long>(sp_enc / sn / 1000), static_cast<unsigned long long>(sp_sent / sn / 1000), sp_n,
                                    cpu_hz / 1000000, emc_hz / 1000000);
                            sp_copied = sp_submit = sp_enc = sp_sent = 0; sp_n = 0;
                        }
                        if (w_u_n != 0) {
                            LogLine("   nvstream USB per frame avg us: wait for the previous transfer %llu, audio %llu (%u sends), header %llu, post %llu",
                                    static_cast<unsigned long long>(w_u_wait / w_u_n / 1000), static_cast<unsigned long long>(w_u_audio / w_u_n / 1000), w_u_audio_n,
                                    static_cast<unsigned long long>(w_u_hdr / w_u_n / 1000), static_cast<unsigned long long>(w_u_post / w_u_n / 1000));
                            w_u_wait = w_u_audio = w_u_hdr = w_u_post = 0; w_u_audio_n = w_u_n = 0;
                        }
                        if (lp_n != 0) {
                            const u64 per = wn > w_t0 ? (wn - w_t0) / lp_n : 0;
                            const u64 polls = s.mid_poll_sum - lp_poll0;
                            LogLine("   nvstream loop split per trip avg us (%u trips, %llu in all): get the picture %llu (mid-read polls %llu of it), VIC %llu, collect the last frame %llu, build+submit %llu, sleep %llu; the rest (logging, checks) %lld",
                                    lp_n, static_cast<unsigned long long>(per / 1000), static_cast<unsigned long long>(lp_cap / lp_n / 1000),
                                    static_cast<unsigned long long>(polls / lp_n / 1000), static_cast<unsigned long long>(lp_vic / lp_n / 1000),
                                    static_cast<unsigned long long>(lp_col / lp_n / 1000), static_cast<unsigned long long>(lp_sub / lp_n / 1000),
                                    static_cast<unsigned long long>(lp_slp / lp_n / 1000),
                                    static_cast<long long>((static_cast<long long>(per) - static_cast<long long>((lp_cap + lp_vic + lp_col + lp_sub + lp_slp) / lp_n)) / 1000));
                            lp_cap = lp_vic = lp_col = lp_sub = lp_slp = 0; lp_n = 0; lp_poll0 = s.mid_poll_sum;
                        }
                        LogLine("   nvstream window: %llu.%llu fps sent; per frame avg us: read %llu (flush %llu of it)  VIC %llu  NVENC wait %llu  GPU fence %llu; "
                                "presents: %u already drawn, %u waited for, %u skipped",
                                static_cast<unsigned long long>(wfps / 10), static_cast<unsigned long long>(wfps % 10),
                                static_cast<unsigned long long>(w_read / wd / 1000), static_cast<unsigned long long>(w_flush / wd / 1000),
                                static_cast<unsigned long long>(w_vic / wd / 1000), static_cast<unsigned long long>(w_enc / wd / 1000),
                                static_cast<unsigned long long>(fw ? (s.fence_wait_sum - w_fence0) / fw / 1000 : 0),
                                s.pick_ready - w_ready0, s.pick_waited - w_waited0, dropped - w_drop0);
                        if (s.early_jobs != 0) {
                            LogLine("   nvstream early VIC (session so far): %u job(s) handed in before the game's GPU was done, %u redone, %u present(s) skipped to get ahead",
                                    s.early_jobs, s.early_redone, s.early_skips);
                        }
#if SFT_FILTER_AB_PROBE
                        if (g_enlarged_window.exchange(false, std::memory_order_relaxed)) {
                            const bool two = g_enlarge_2tap.load(std::memory_order_relaxed);
                            LogLine("   filter A/B: that window enlarged with the %s filter - the next one uses the %s", two ? "2-tap" : "1-tap", two ? "1-tap" : "2-tap");
                            g_enlarge_2tap.store(!two, std::memory_order_relaxed);
                        }
#endif
                        w_n = 0; w_read = w_flush = w_vic = w_enc = 0; w_t0 = wn; w_sent0 = sent;
                        w_fwait0 = s.fence_waits; w_fence0 = s.fence_wait_sum;
                        w_ready0 = s.pick_ready; w_waited0 = s.pick_waited; w_drop0 = dropped;
                    }
                    u32 hz = 0;
                    if (!ClockRateOf(PcvModule_NVENC, std::addressof(hz)) || hz < 400000000u) {
                        ++clock_fixes;
                        static_cast<void>(s.EnsureClock("nvstream", std::addressof(hz), false));   /* a frame may be encoding */
                    }
                    const u64 now = armTicksToNs(armGetSystemTick());
                    const u32 qn = g_queue_count.load(std::memory_order_relaxed);
                    /* M84: the game's own present rate over this window - Run I
                     * streamed a frozen game at 36 fps and only the end-of-run
                     * line said so */
                    const u64 gw_x10 = now > t_window ? static_cast<u64>(qn - q_window) * UINT64_C(10000000000) / (now - t_window) : 0;
                    q_window = qn; t_window = now;
                    LogLine("   nvstream: %u frames in %llu ms, %u sent, avg %llu B/frame (IDR %llu, P %llu), NVENC %u Hz; game presented %llu.%llu fps this window",
                            i + 1, static_cast<unsigned long long>((now - loop_t0) / 1000000), sent,
                            static_cast<unsigned long long>(done ? s_bytes / done : 0),
                            static_cast<unsigned long long>(n_i ? s_bytes_i / n_i : 0),
                            static_cast<unsigned long long>(n_p ? s_bytes_p / n_p : 0), hz,
                            static_cast<unsigned long long>(gw_x10 / 10), static_cast<unsigned long long>(gw_x10 % 10));
                    DebugPumpLogStats("nvstream");
                    if (g_tx_net && rc_busy_n) {
                        LogLine("   nvstream: network rate control - QP %u now, %u-%u this window (quality setting %u), sender busy %u%% on average",
                                cur_qp, rc_qp_min, rc_qp_max, qp, rc_busy_sum / rc_busy_n);
                        rc_busy_sum = rc_busy_n = 0; rc_qp_min = 51; rc_qp_max = 0;
                    }
                }
                /* hand the core back: every thread in this process shares core 3
                 * with the IPC thread that answers the game (M60b) */
                const u64 tsl0 = armTicksToNs(armGetSystemTick());
                os::SleepThread(TimeSpan::FromMicroSeconds(500));
                {
                    const u64 sl = armTicksToNs(armGetSystemTick()) - tsl0;
                    lp_slp += sl; lt_slp += sl;
                }
            }
            /* never leave the channel with a job in flight (M74): collect it,
             * and send it too if the stream is still healthy */
            if (fl.active) {
                if (end == StreamEnd::Done || end == StreamEnd::Reconfigure || end == StreamEnd::GameGone || end == StreamEnd::Disabled) {
                    static_cast<void>(collect(fl));
                } else {
                    nvenc_pic_stat_s st = {};
                    u64 en = 0;
                    fl.active = false;
                    if (NvfWaitDone(s.x, fl.pic, fl.fence, fl.t_submit, std::addressof(st), std::addressof(en)) == 2) {
                        if (!s.Stall("nvstream", "the last frame in flight")) { stalled = true; }
                    }
                }
            }
            if (uvc) {
                if (pending) { UvcWaitSent(); ++sent; pending = false; }
                UvcLogStats("nvstream");
            }
            if (pending && end != StreamEnd::ViewerGone) {   /* a gone viewer's transfer was cancelled */
                size_t got = 0;
                if (UsbWaitAsync(urb, std::addressof(got))) { ++sent; }
            }
            g_vic_quiet = false;
            const u64 wall = armTicksToNs(armGetSystemTick()) - loop_t0;
            const u32 presented = g_queue_count.load(std::memory_order_relaxed) - q0;
            const u32 nd = done ? done : 1;
            const u64 fps_x10 = wall ? static_cast<u64>(sent) * UINT64_C(10000000000) / wall : 0;
            const u64 game_x10 = wall ? static_cast<u64>(presented) * UINT64_C(10000000000) / wall : 0;
            g_streaming_now.store(false, std::memory_order_relaxed);   /* the screen comes back now (screen_off) */
            /* v0.7.14: a hand-over (the HOME menu to a game, a game to the HOME
             * menu, a new picture size) - each log line is an SD-card flush
             * (~40 ms on a full card), and the ~25 lines between this stream
             * and the next made the viewer wait ~1.4 s (ovl3c). They are held
             * until the next stream's first frame is out. */
            if (end == StreamEnd::GameGone || end == StreamEnd::Reconfigure) { LogDefer(true); }
            LogLine("   nvstream: stopped: %s", why);
            if (end == StreamEnd::ViewerGone) { ViewerUsbDisconnected(); g_viewer_crop.store(false, std::memory_order_relaxed); g_size_lock.store(0, std::memory_order_relaxed); }   /* v0.7.16: the next viewer says again */
            if (s.center_frames != 0) {   /* v0.7.16 */
                LogLine("   nvstream: a centred crop in %u frames (the viewer showed only the middle)", s.center_frames);
            }
            if (s.dyn_frames != 0) {      /* v0.7.15 */
                LogLine("   nvstream: dynamic resolution in %u frames, %ux%u to %ux%u", s.dyn_frames,
                        s.dyn_min >> 16, s.dyn_min & 0xFFFF, s.dyn_max >> 16, s.dyn_max & 0xFFFF);
            }
            if (audio_bytes != 0) {
                LogLine("   nvstream: game audio %llu KB in %u packets (%llu ms of sound)", static_cast<unsigned long long>(audio_bytes / 1024), audio_seq,
                        static_cast<unsigned long long>(audio_bytes / 192));
            }
            if (lt_n != 0) {
                const u64 per = (armTicksToNs(armGetSystemTick()) - lt_t0) / lt_n;
                LogLine("   nvstream loop split, session avg us per trip (%llu trips): get the picture %llu (mid-read polls %llu), VIC %llu, collect %llu, build+submit %llu, sleep %llu; trip %llu",
                        static_cast<unsigned long long>(lt_n), static_cast<unsigned long long>(lt_cap / lt_n / 1000),
                        static_cast<unsigned long long>(s.mid_poll_sum / lt_n / 1000), static_cast<unsigned long long>(lt_vic / lt_n / 1000),
                        static_cast<unsigned long long>(lt_col / lt_n / 1000), static_cast<unsigned long long>(lt_sub / lt_n / 1000),
                        static_cast<unsigned long long>(lt_slp / lt_n / 1000), static_cast<unsigned long long>(per / 1000));
            }
            for (u32 h = 0; h < 2; ++h) {
                const AbTotal &tt = ab_tot[h];
                if (tt.halves == 0) { continue; }
                const u32 tn = tt.n ? tt.n : 1;
                const u64 tfps = tt.ns ? static_cast<u64>(tt.n) * UINT64_C(10000000000) / tt.ns : 0;
                LogLine("   A/B session total, %s halves (%u): console age avg %llu us (copied %llu, encoded %llu); read avg %llu us; %u frames, %llu.%llu fps; collected inside a read %u",
                        h == 0 ? "ON " : "OFF", tt.halves, static_cast<unsigned long long>(tt.age / tn / 1000),
                        static_cast<unsigned long long>(tt.cp / tn / 1000), static_cast<unsigned long long>(tt.enc / tn / 1000),
                        static_cast<unsigned long long>(tt.read / tn / 1000), tt.n,
                        static_cast<unsigned long long>(tfps / 10), static_cast<unsigned long long>(tfps % 10), tt.mids);
            }
            LogLine("   nvstream: %u frames sent in %llu ms -> %llu.%llu fps (game presented %llu.%llu fps, %u presents skipped), %u encodes with errors",
                    sent, static_cast<unsigned long long>(wall / 1000000),
                    static_cast<unsigned long long>(fps_x10 / 10), static_cast<unsigned long long>(fps_x10 % 10),
                    static_cast<unsigned long long>(game_x10 / 10), static_cast<unsigned long long>(game_x10 % 10),
                    dropped, errs);
            LogLine("   nvstream: per frame avg us: read+flush %llu  VIC %llu  NVENC %llu  copy %llu  usb %llu; worst work %llu us",
                    static_cast<unsigned long long>(s_read / nd / 1000), static_cast<unsigned long long>(s_vic / nd / 1000),
                    static_cast<unsigned long long>(s_enc / nd / 1000), static_cast<unsigned long long>(s_copy / nd / 1000),
                    static_cast<unsigned long long>(s_usb / nd / 1000), static_cast<unsigned long long>(m_work / 1000));
            if (g_stream_inplace) { LogLine("   nvstream: in place: %u frames, %u pin failures", s.ip_frames, s.ip_fails); }
            LogLine("   nvstream: avg %llu B/frame (max %llu) -> %llu Mbps at the achieved rate; %u IDR avg %llu B, %u P avg %llu B; clock re-ensured %u time(s)",
                    static_cast<unsigned long long>(s_bytes / nd), static_cast<unsigned long long>(m_bytes),
                    static_cast<unsigned long long>(wall ? s_bytes * 8 * 1000 / wall : 0),
                    n_i, static_cast<unsigned long long>(n_i ? s_bytes_i / n_i : 0),
                    n_p, static_cast<unsigned long long>(n_p ? s_bytes_p / n_p : 0), clock_fixes);
            LogLine("   nvstream: console latency, the game's present -> header sent: avg %llu us, max %llu us",
                    static_cast<unsigned long long>(s_age / nd / 1000), static_cast<unsigned long long>(m_age / 1000));
            LogLine("   nvstream: present fences: %u waited, avg %llu us, max %llu us, %u timed out (250 ms), %u presents without a readable fence; %u read(s) redone (the slot may have been reused while it was read)",
                    s.fence_waits, static_cast<unsigned long long>(s.fence_waits ? s.fence_wait_sum / s.fence_waits / 1000 : 0),
                    static_cast<unsigned long long>(s.fence_wait_max / 1000), s.fence_timeouts, s.fence_unknown, s.reread);
            LogLine("   nvstream: presents taken (M96): %u already drawn, %u waited for (the oldest not yet drawn), %u by the old latest-present rule, %u by seed content-sync (%u re-read, %u torn dropped)",
                    s.pick_ready, s.pick_waited, s.pick_legacy, s.pick_seeded, s.seed_reread, s.seed_dropped);
            /* v0.7.24 (#98): a session that ended before the slots matched or
             * the matcher gave up (Dragon Quest XI: 9-13 s sessions, a guess
             * shown throughout) - how far it got, and what it read */
            if (s.sep && !s.sep_locked) {
                char why[320];
                s.matcher.Describe(why, sizeof(why));
                LogLine("   nvstream: slots not matched when it ended: %s streamed c%u c%u c%u of %u; %s", s.still_guessed ? "a still-picture guess," : "the first guess,",
                        s.slot_cand[0], s.nslots > 1 ? s.slot_cand[1] : 0, s.nslots > 2 ? s.slot_cand[2] : 0, s.ncand, why);
            }
            LogLine("   nvstream: per-stage max us: read %llu  VIC %llu  NVENC %llu  USB wait %llu  copy %llu; %u frame(s) over 50 ms of work; %u USB wait(s) over 500 ms (IDR forced after each)",
                    static_cast<unsigned long long>(m_read / 1000), static_cast<unsigned long long>(m_vic / 1000),
                    static_cast<unsigned long long>(m_enc / 1000), static_cast<unsigned long long>(m_usbw / 1000),
                    static_cast<unsigned long long>(m_copy / 1000), n_stalls, viewer_gaps);
            for (u32 k = n_stalls_logged; k < (n_stalls < 8 ? n_stalls : 8); ++k) {
                LogLine("   nvstream: STALL at frame %u (+%llu ms): read %u us, VIC %u us, NVENC %u us, waiting for the previous USB transfer %u us, copy %u us; core %d idle %d us (-1: it changed cores), this thread ran %u us, of %u us",
                        stalls[k].frame, static_cast<unsigned long long>(stalls[k].at_ms), stalls[k].read_us, stalls[k].vic_us,
                        stalls[k].enc_us, stalls[k].usbw_us, stalls[k].copy_us, stalls[k].core, stalls[k].idle_us, stalls[k].ran_us, stalls[k].wall_us);
            }
            DebugPumpLogStats("nvstream");
            if (size_changes != 0) { LogLine("   nvstream: ended to restart at the game's new picture size"); }
            if (key_requests != 0) { LogLine("   nvstream: %u keyframe(s) the viewer asked for (a new decoder, a recording)", key_requests); }
            /* M85: the drift test's reference - the VIC's picture of the last
             * frame that went out, and which frame that was. Only when that
             * frame is also the last one the VIC converted. */
            if (!live && !stalled && last_sent != ~0u && last_sent == last_vic) {
                LogLine("   nvstream: last frame sent #%u, %s, %u frame(s) after its IDR", last_sent, last_pos == 0 ? "IDR" : "P", last_pos);
                /* M94: pipelined, the last frame's picture is in the buffer its
                 * frame number picked */
                const u32 kk = pipe ? (last_sent & 1) : 0;
                armDCacheFlush(s.x.a + curs[kk], L.luma);
                armDCacheFlush(s.x.a + curs_uv[kk], L.chroma);
                WriteEngineOutputToSd("sdmc:/nvstream-last-y.bin", s.x.a + curs[kk], L.luma, nullptr);
                WriteEngineOutputToSd("sdmc:/nvstream-last-uv.bin", s.x.a + curs_uv[kk], L.chroma, nullptr);
            }
            VicStage(stalled ? "ns:STALLED_left_open" : (sent == nframes ? "ns:DONE" : "ns:stopped"));
            return end;
        }

        /* ---- M83: P frames, an opt-in probe ("nvp") ---------------------------
         *
         * One IDR then N-1 P frames of real game frames, with grc's own P setup
         * (nvenc_grc_p.h, generated from Run E's setup_2 and checked to differ
         * from the IDR setup in exactly the 23 bytes grc's P setups do) and
         * grc's P job: the IDR job's methods plus SET_IN_MEPRED_DATA,
         * SET_OUT_MEPRED_DATA and SET_IN_REF_PIC0_LUMA, in grc's order. The
         * references ping-pong as grc's do (Run E: each job's OUT_REF_PIC is the
         * next job's IN_REF_PIC0; the MEPRED buffers swap). Per P frame only
         * frame_num (0x17C) and POC lsb (0x17E, = 2 x frame_num) change, as in
         * grc's setups 2, 6 and 5 (frame_num 1, 2, 3).
         *
         * It runs LAST: a P job is the first job since M71 whose setup is not an
         * IDR, and a stall ends engine work for the boot. The frames go to the
         * SD (not USB): tools/nvp_check.py decodes the GOP, checks every frame
         * decoded, and compares the last one - a P frame predicted from a chain
         * of P frames - with the VIC's own picture, which is the drift test. */
        void TryNvencPFrames(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                             u32 cmd_handle, u32 vsyncpt, u32 cfg_addr) {
            VicStage("np:1");
            const u32 n = g_nvp_n < 2 ? 2 : (g_nvp_n > 60 ? 60 : g_nvp_n);
            constexpr u8 Qp = 20;
            LogLine("   ---- P FRAMES (M83 nvp): 1 IDR + %u P from real frames, QP %u, grc's P setup and P job ----", n - 1, Qp);
            if (g_ind_buf == nullptr || g_ind_size < NvpAccBase + 0x100000) {
                LogLine("   nvp: capture region %zu KB, need %zu KB - not running", g_ind_size / 1024, (NvpAccBase + 0x100000) / 1024);
                return;
            }
            ON_SCOPE_EXIT { ClockWatchStop(); };
            NvfSession s;
            s.arena_base = NvpArenaBase;
            s.arena_size = NvpArenaSize;
            if (!s.Open(vfd, nvmap_fd, cmd_handle, vsyncpt, cfg_addr, "nvp")) { VicStage("np:open_FAILED"); return; }
            std::memcpy(s.x.a + NvpOffSetupP, nvenc_grc_p::Setup, sizeof(nvenc_grc_p::Setup));
            s.x.a[NvpOffSetupP + SetupRcQpP] = Qp;
            s.x.a[NvpOffSetupP + SetupRcQpI] = Qp;
            armDCacheFlush(s.x.a + NvpOffSetupP, 0x1000);
            s.SetSetupByte(SetupRcQpI, Qp);
            u32 hz = 0;
            if (!s.EnsureClock("nvp", std::addressof(hz))) { LogLine("   nvp: NOT submitting - NVENC clock not established"); VicStage("np:no_clock"); return; }
            {
                u64 rn = 0; u32 sg = 0;
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nvp: %s", SlotReadFailure()); return; }
                s.Decide("nvp");
            }

            u8 *const acc = g_ind_buf + NvpAccBase;
            const size_t acc_cap = g_ind_size - NvpAccBase;
            u32 lens[64] = {};
            size_t acc_len = 0;
            u32 done = 0, errs = 0;
            u64 s_enc_i = 0, s_enc_p = 0;
            const u32 refs[2] = { NvfOffRefOut, NvpOffRefB };
            const u32 mes[2]  = { NvpOffMeA, NvpOffMeB };
            u32 pic = NvfPictureIndex + 0x200;
            g_vic_quiet = true;
            for (u32 i = 0; i < n; ++i) {
                /* M85: stop BEFORE encoding a frame that might not fit. Run J
                 * encoded frame 20, found no room, and saved its VIC planes as
                 * "the last frame" against a GOP that ended at 19 - a one-frame
                 * offset that read as 19.2 dB of drift. 0x80000 is past the
                 * largest frame seen (314 KB). */
                if (acc_cap - acc_len < 0x80000) { LogLine("   nvp: accumulator full after %u frames (%zu KB)", i, acc_len / 1024); break; }
                u64 rn = 0; u32 sg = 0;
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nvp: %s at frame %u", SlotReadFailure(), i); break; }
                if (!s.Vic("np:vic")) { LogLine("   nvp: VIC did not complete at frame %u", i); break; }
                NvfJob j;                          /* frame 0: the IDR job */
                j.ref_out = refs[i & 1];
                if (i != 0) {
                    const u16 fn = static_cast<u16>(i % nvenc_grc_p::MaxFrameNum);
                    const u16 poc = static_cast<u16>((2 * i) % nvenc_grc_p::MaxPocLsb);
                    std::memcpy(s.x.a + NvpOffSetupP + SetupFrameNum, std::addressof(fn), 2);
                    std::memcpy(s.x.a + NvpOffSetupP + SetupFrameNum + 2, std::addressof(poc), 2);
                    armDCacheFlush(s.x.a + NvpOffSetupP + (SetupFrameNum & ~0x3Fu), 0x40);
                    j.setup  = NvpOffSetupP;
                    j.ref_in = refs[(i - 1) & 1];
                    j.me_in  = mes[(i - 1) & 1];
                    j.me_out = mes[i & 1];
                }
                nvenc_pic_stat_s st = {};
                u64 en = 0;
                const int r = NvfEncode(s.x, pic++, std::addressof(st), std::addressof(en), j);
                if (r == 1) { LogLine("   nvp: submit REJECTED at frame %u", i); break; }
                if (r == 2) { g_vic_quiet = false; s.Stall("nvp", i == 0 ? "the IDR" : "a P frame"); VicStage("np:STALLED_left_open"); break; }
                const u32 bytes = st.total_bit_count / 8;
                const bool bad = st.ucode_error_status != 0 || bytes == 0 || st.bitstream_start_pos != 0;
                if (bad) { ++errs; }
                LogLine("   nvp[%2u]: %s pic_type %u  %6u B  intra/inter MBs %4u/%4u  avgQP %u  ucode %#x  %llu us",
                        i, i == 0 ? "IDR" : "P  ", st.pic_type, bytes, st.intra_mb_count, st.inter_mb_count, st.avgQP,
                        st.ucode_error_status, static_cast<unsigned long long>(en / 1000));
                if (i == 0) { s_enc_i += en; } else { s_enc_p += en; }
                if (bad || acc_len + bytes > acc_cap) { break; }
                armDCacheFlush(s.x.a + NvfOffBits, bytes);
                std::memcpy(acc + acc_len, s.x.a + NvfOffBits, bytes);
                acc_len += bytes;
                lens[i] = bytes;
                ++done;
            }
            g_vic_quiet = false;
            if (s.keep_open) { return; }
            LogLine("   nvp: %u of %u frames encoded, %u with errors; IDR %u B, P avg %llu B; NVENC IDR %llu us, P avg %llu us",
                    done, n, errs, lens[0], static_cast<unsigned long long>(done > 1 ? (acc_len - lens[0]) / (done - 1) : 0),
                    static_cast<unsigned long long>(s_enc_i / 1000),
                    static_cast<unsigned long long>(done > 1 ? s_enc_p / (done - 1) / 1000 : 0));
            if (done == 0) { VicStage("np:nothing"); return; }

            /* the GOP, as one Annex-B stream split into <= 1 MB files, an index
             * of frame lengths, and the last frame's VIC planes */
            u32 index[1 + 64] = { done };
            for (u32 i = 0; i < done; ++i) { index[1 + i] = lens[i]; }
            std::memcpy(g_stage_buf + 0x10000, index, sizeof(index));
            WriteSdVerified("sdmc:/nvp-index.bin", g_stage_buf + 0x10000, 4 * (1 + done), g_stage_buf + 0x20000, nullptr);
            char path[48];
            for (size_t off = 0, k = 0; off < acc_len; off += 0x100000, ++k) {
                const size_t len = (acc_len - off < 0x100000) ? acc_len - off : 0x100000;
                std::snprintf(path, sizeof(path), "sdmc:/nvp-stream-%u.bin", static_cast<u32>(k));
                std::memcpy(g_stage_buf, acc + off, len);
                WriteSdVerified(path, g_stage_buf, len, g_stage_buf + ((len + 0xFFF) & ~static_cast<size_t>(0xFFF)), nullptr);
            }
            armDCacheFlush(s.x.a + NvfOffCur, NvfLuma + NvfChroma);
            WriteEngineOutputToSd("sdmc:/nvp-last-y.bin", s.x.a + NvfOffCur, NvfLuma, nullptr);
            WriteEngineOutputToSd("sdmc:/nvp-last-uv.bin", s.x.a + NvfOffCurUV, NvfChroma, nullptr);
            VicStage(done == n ? "np:DONE" : "np:partial");
        }

        /* ---- M90: 1080p on the encoder ("nv1080[=N]") -----------------------
         *
         * The final goal is docked 1080p60, and grc never builds a 1080p job
         * (its clips are 720p). This probe runs grc's setups resized to
         * 1920x1080 (Layout1080, nvenc_1080p.h) on real game frames, in three
         * parts, each saved or logged:
         *
         *   frame 0  - one capture, the VIC to 1920x1080 BT.709 NV12, IDR at
         *              QP 16/20/24: status, bits and the VIC's planes to the
         *              SD (nv1080-*); docked, also the game's top 128 rows for
         *              the colour check
         *   GOP      - IDR + 9 P frames at QP 20, the bitstreams and the last
         *              frame's VIC planes (nv1080-gop-*): the drift test
         *   timed    - N frames, an IDR every 60, nothing saved: read, VIC and
         *              NVENC per frame, sizes, and our rate against the game's
         *
         * Docked, MK8 renders 1920x1080 into the swapchain and the VIC converts
         * it 1:1. Handheld it renders 1280x720 into the corner; the VIC then
         * scales that UP, which tests the encoder at 1080p but not a native
         * picture - the log says which. Nothing here needs USB. */
        void TryNvenc1080(::ams::svc::Handle dbg, u64 slot_base, u32 vfd, u32 nvmap_fd,
                          u32 cmd_handle, u32 vsyncpt, u32 cfg_addr) {
            VicStage("n1:1");
            const NvfLayout &L = Layout1080();
            const u32 nframes = g_nv1080_n < 10 ? 10 : (g_nv1080_n > 1200 ? 1200 : g_nv1080_n);
            LogLine("   ---- 1080p NVENC (M90): grc's setups resized to 1920x1080 on real frames; GOP of 10; %u timed frames ----", nframes);
            ON_SCOPE_EXIT { ClockWatchStop(); };
            NvfSession s;
            s.lay = std::addressof(L);
            s.arena_size = L.arena_size_p;
            if (!s.Open(vfd, nvmap_fd, cmd_handle, vsyncpt, cfg_addr, "nv1080")) { VicStage("n1:open_FAILED"); return; }
            std::memcpy(s.x.a + L.off_setup_p, L.p_setup, 0x1000);
            constexpr u8 Qp = 20;
            s.x.a[L.off_setup_p + SetupRcQpP] = Qp;
            s.x.a[L.off_setup_p + SetupRcQpI] = Qp;
            armDCacheFlush(s.x.a + L.off_setup_p, 0x1000);
            u32 hz = 0;
            if (!s.EnsureClock("nv1080", std::addressof(hz))) { LogLine("   nv1080: NOT submitting - NVENC clock not established"); VicStage("n1:no_clock"); return; }

            /* every file goes through WriteSdVerified with the capture buffer
             * (8.8 MB, free between captures) as its read-back buffer */
            auto save = [&](const char *path, const u8 *src, size_t len) {
                armDCacheFlush(const_cast<u8 *>(src), len);
                WriteSdVerified(path, src, len, g_ind_buf, nullptr);
            };
            auto bits_len = [&](const nvenc_pic_stat_s &st) -> u32 {
                u32 len = st.total_bit_count / 8 + st.bitstream_start_pos + 16;
                return len > L.bits_size ? L.bits_size : len;
            };

            /* ---- frame 0 ---- */
            u64 rn = 0; u32 sg = 0;
            if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nv1080: %s", SlotReadFailure()); VicStage("n1:read_FAILED"); return; }
            s.Decide("nv1080");
            const bool upscaled = s.corner;
            if (upscaled) {
                LogLine("   nv1080: HANDHELD content - the VIC scales the 1280x720 picture UP to 1920x1080: a real 1080p encode, not a native 1080p picture (dock the console for that)");
            } else {
                LogLine("   nv1080: DOCKED content - the VIC converts the game's 1920x1080 picture 1:1");
                WriteSdVerified("sdmc:/nv1080-0-src.bin", g_ind_buf, FbBlockRow, g_stage_buf, nullptr);
            }
            /* M91 Run R's size ladder: 1280x720 at level 3.2 and 4.2, 1920x720
             * and 1920x1088 all encode and decode (42.9-43.7 dB); 1920x1080
             * never completes. M92 encodes 1920x1088 surfaces (the setups in
             * nvenc_1080p.h) from a 1080-row VIC picture - the planes are 1088
             * rows anyway, the last 8 stay zero - and the SPS crops them. */
            u32 pic = NvfPictureIndex + 0x300;
            char path[48];

            g_vic_quiet = false;
            const u64 v0 = armTicksToNs(armGetSystemTick());
            if (!s.Vic("n1:vic0")) { LogLine("   nv1080: VIC did not complete"); VicStage("n1:vic_FAILED"); return; }
            LogLine("   nv1080[0]: slot read %llu us, VIC -> 1920x1080 BT.709 NV12 in %llu us incl. logging (NVENC %u Hz)",
                    static_cast<unsigned long long>(rn / 1000), static_cast<unsigned long long>((armTicksToNs(armGetSystemTick()) - v0) / 1000), hz);
            for (const u8 q : { static_cast<u8>(16), static_cast<u8>(20), static_cast<u8>(24) }) {
                s.SetSetupByte(SetupRcQpI, q);
                NvfJob j;
                j.setup = L.off_setup;
                j.ref_out = L.off_ref_out;
                nvenc_pic_stat_s st = {};
                u64 en = 0;
                const int r = NvfEncode(s.x, pic++, std::addressof(st), std::addressof(en), j);
                if (r == 1) { LogLine("   nv1080[0] QP %u: submit REJECTED", q); VicStage("n1:rejected"); return; }
                if (r == 2) { s.Stall("nv1080", "frame 0"); VicStage("n1:STALLED_left_open"); return; }
                LogLine("   nv1080[0] QP %2u: %u B in %llu us (status: error %u ucode %#x pic_type %u avgQP %u intra %u)",
                        q, st.total_bit_count / 8, static_cast<unsigned long long>(en / 1000),
                        st.error_status, st.ucode_error_status, st.pic_type, st.avgQP, st.intra_mb_count);
                std::snprintf(path, sizeof(path), "sdmc:/nv1080-q%u-status.bin", q);
                save(path, s.x.a + L.off_status, 0x1000);
                std::snprintf(path, sizeof(path), "sdmc:/nv1080-q%u-bits.bin", q);
                save(path, s.x.a + L.off_bits, bits_len(st));
            }
            save("sdmc:/nv1080-0-y.bin",  s.x.a + L.off_cur,    L.luma);
            save("sdmc:/nv1080-0-uv.bin", s.x.a + L.off_cur_uv, L.chroma);

            /* one job: an IDR at pos 0, else a P predicted from the last frame */
            const u32 refs[2] = { L.off_ref_out, L.off_ref_b };
            const u32 mes[2]  = { L.off_me_a, L.off_me_b };
            s.SetSetupByte(SetupRcQpI, Qp);
            u32 idrs = 0;
            auto encode_at = [&](u32 pos, nvenc_pic_stat_s *st, u64 *en) -> int {
                NvfJob j;
                j.setup = L.off_setup;
                j.ref_out = refs[pos & 1];
                if (pos == 0) {
                    s.SetSetupByte(SetupIdrPicId, static_cast<u8>(idrs & 1));
                } else {
                    const u16 fn = static_cast<u16>(pos % nvenc_grc_p::MaxFrameNum);
                    const u16 poc = static_cast<u16>((2 * pos) % nvenc_grc_p::MaxPocLsb);
                    std::memcpy(s.x.a + L.off_setup_p + SetupFrameNum, std::addressof(fn), 2);
                    std::memcpy(s.x.a + L.off_setup_p + SetupFrameNum + 2, std::addressof(poc), 2);
                    armDCacheFlush(s.x.a + L.off_setup_p + (SetupFrameNum & ~0x3Fu), 0x40);
                    j.setup  = L.off_setup_p;
                    j.ref_in = refs[(pos - 1) & 1];
                    j.me_in  = mes[(pos - 1) & 1];
                    j.me_out = mes[pos & 1];
                }
                const int r = NvfEncode(s.x, pic++, st, en, j);
                if (r == 0 && pos == 0) { ++idrs; }
                return r;
            };

            /* ---- GOP: IDR + 9 P, kept for the drift test ---- */
            constexpr u32 GopN = 10;
            u8 *const acc = g_stage_buf;                       /* the stream stages are idle here */
            const size_t acc_cap = 3 * StreamStageSize;
            u32 lens[GopN] = {};
            size_t acc_len = 0;
            u32 gop_done = 0;
            g_vic_quiet = true;
            for (u32 i = 0; i < GopN; ++i) {
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nv1080 GOP: %s at frame %u", SlotReadFailure(), i); break; }
                if (!s.Vic("n1:gop")) { LogLine("   nv1080 GOP: VIC did not complete at frame %u", i); break; }
                nvenc_pic_stat_s st = {};
                u64 en = 0;
                const int r = encode_at(i, std::addressof(st), std::addressof(en));
                if (r == 1) { LogLine("   nv1080 GOP: submit REJECTED at frame %u", i); break; }
                if (r == 2) { g_vic_quiet = false; s.Stall("nv1080", i == 0 ? "the GOP's IDR" : "a GOP P frame"); VicStage("n1:STALLED_left_open"); return; }
                const u32 bytes = st.total_bit_count / 8;
                LogLine("   nv1080 GOP[%u]: %s pic_type %u  %7u B  intra/inter MBs %4u/%4u  avgQP %u  ucode %#x  %llu us",
                        i, i == 0 ? "IDR" : "P  ", st.pic_type, bytes, st.intra_mb_count, st.inter_mb_count, st.avgQP,
                        st.ucode_error_status, static_cast<unsigned long long>(en / 1000));
                if (st.ucode_error_status != 0 || bytes == 0 || st.bitstream_start_pos != 0 || acc_len + bytes > acc_cap) { break; }
                armDCacheFlush(s.x.a + L.off_bits, bytes);
                std::memcpy(acc + acc_len, s.x.a + L.off_bits, bytes);
                acc_len += bytes;
                lens[i] = bytes;
                ++gop_done;
            }
            g_vic_quiet = false;
            if (gop_done != 0) {
                u32 index[1 + GopN] = { gop_done };
                for (u32 i = 0; i < gop_done; ++i) { index[1 + i] = lens[i]; }
                /* the index goes through the capture buffer's tail: acc holds the GOP */
                std::memcpy(g_ind_buf + FbSlotSize - 0x1000, index, sizeof(index));
                WriteSdVerified("sdmc:/nv1080-gop-index.bin", g_ind_buf + FbSlotSize - 0x1000, 4 * (1 + gop_done), g_ind_buf, nullptr);
                WriteSdVerified("sdmc:/nv1080-gop.bin", acc, acc_len, g_ind_buf, nullptr);
                /* the last GOP frame is the one in the arena: its planes are the drift reference */
                if (gop_done == GopN) {
                    save("sdmc:/nv1080-gop-last-y.bin",  s.x.a + L.off_cur,    L.luma);
                    save("sdmc:/nv1080-gop-last-uv.bin", s.x.a + L.off_cur_uv, L.chroma);
                }
            }
            LogLine("   nv1080 GOP: %u of %u frames kept (%zu B)", gop_done, GopN, acc_len);

            /* ---- timed: can 1080p keep up? ---- */
            u64 s_read = 0, s_vic = 0, s_enc = 0, m_read = 0, m_vic = 0, m_enc = 0, m_work = 0, s_work = 0, s_wait = 0;
            u64 b_i = 0, b_p = 0;
            u32 n_i = 0, n_p = 0, done = 0, errs = 0, pos = 0;
            const u32 q0 = g_queue_count.load(std::memory_order_relaxed);
            const u64 loop_t0 = armTicksToNs(armGetSystemTick());
            g_vic_quiet = true;
            for (u32 i = 0; i < nframes; ++i) {
                const u64 t0 = armTicksToNs(armGetSystemTick());
                if (!s.Capture(dbg, slot_base, std::addressof(rn), std::addressof(sg))) { LogLine("   nv1080: %s at timed frame %u", SlotReadFailure(), i); break; }
                const u64 t1 = armTicksToNs(armGetSystemTick());
                if (!s.Vic("n1:vic")) { LogLine("   nv1080: VIC did not complete at timed frame %u", i); break; }
                const u64 t2 = armTicksToNs(armGetSystemTick());
                if (pos >= 60) { pos = 0; }
                nvenc_pic_stat_s st = {};
                u64 en = 0;
                const int r = encode_at(pos, std::addressof(st), std::addressof(en));
                if (r == 1) { LogLine("   nv1080: submit REJECTED at timed frame %u", i); break; }
                if (r == 2) { g_vic_quiet = false; s.Stall("nv1080", "the timed loop"); VicStage("n1:STALLED_left_open"); return; }
                const u64 t3 = armTicksToNs(armGetSystemTick());
                const u32 bytes = st.total_bit_count / 8;
                if (st.ucode_error_status != 0 || bytes == 0) { ++errs; pos = 0; continue; }
                if (pos == 0) { b_i += bytes; ++n_i; } else { b_p += bytes; ++n_p; }
                ++pos;
                const u64 dr = rn, dv = t2 - t1, de = t3 - t2, dw = dr + dv + de;
                s_read += dr; s_vic += dv; s_enc += de; s_work += dw; s_wait += (t1 - t0) - dr;
                if (dr > m_read) { m_read = dr; }
                if (dv > m_vic) { m_vic = dv; }
                if (de > m_enc) { m_enc = de; }
                if (dw > m_work) { m_work = dw; }
                ++done;
                os::SleepThread(TimeSpan::FromMicroSeconds(500));   /* core 3 is shared with IPC */
            }
            g_vic_quiet = false;
            const u64 wall = armTicksToNs(armGetSystemTick()) - loop_t0;
            const u32 presented = g_queue_count.load(std::memory_order_relaxed) - q0;
            const u32 nd = done ? done : 1;
            const u64 fps_x10 = wall ? static_cast<u64>(done) * UINT64_C(10000000000) / wall : 0;
            const u64 game_x10 = wall ? static_cast<u64>(presented) * UINT64_C(10000000000) / wall : 0;
            LogLine("   nv1080: %u of %u timed frames in %llu ms -> %llu.%llu fps (game presented %llu.%llu fps), %u with errors, content %s",
                    done, nframes, static_cast<unsigned long long>(wall / 1000000),
                    static_cast<unsigned long long>(fps_x10 / 10), static_cast<unsigned long long>(fps_x10 % 10),
                    static_cast<unsigned long long>(game_x10 / 10), static_cast<unsigned long long>(game_x10 % 10),
                    errs, upscaled ? "UPSCALED from handheld 720p" : "native 1080p (docked)");
            LogLine("   nv1080: per frame avg/max us: read+flush %llu/%llu  VIC %llu/%llu  NVENC %llu/%llu  work %llu/%llu  (60 fps budget 16667); waiting for presents + fences avg %llu",
                    static_cast<unsigned long long>(s_read / nd / 1000), static_cast<unsigned long long>(m_read / 1000),
                    static_cast<unsigned long long>(s_vic / nd / 1000), static_cast<unsigned long long>(m_vic / 1000),
                    static_cast<unsigned long long>(s_enc / nd / 1000), static_cast<unsigned long long>(m_enc / 1000),
                    static_cast<unsigned long long>(s_work / nd / 1000), static_cast<unsigned long long>(m_work / 1000),
                    static_cast<unsigned long long>(s_wait / nd / 1000));
            LogLine("   nv1080: %u IDR avg %llu B, %u P avg %llu B -> %llu Mbps at 60 fps",
                    n_i, static_cast<unsigned long long>(n_i ? b_i / n_i : 0), n_p, static_cast<unsigned long long>(n_p ? b_p / n_p : 0),
                    static_cast<unsigned long long>(done ? (b_i + b_p) / nd * 8 * 60 / 1000000 : 0));
            DebugPumpLogStats("nv1080");
            VicStage(done == nframes ? "n1:DONE" : "n1:partial");
        }

        /* ---- M75: the grc observer ---------------------------------------
         *
         * M72-M74 cost three forced power-offs. Every one came from the same
         * mechanism: we opened a channel to an engine, submitted work that
         * never completed, and the teardown took the compositor with it.
         * host1x is shared and nvnflinger is on the other side of it.
         *
         * So this observes and submits nothing at all. No channel, no cmdbuf,
         * no engine contact of any kind. It attaches to grc - the system's own
         * recorder, the one client known to drive NVENC successfully on this
         * firmware - resumes it immediately, reads its memory, and detaches.
         *
         * That is exactly the mechanism already used on the game's framebuffer
         * at 60 fps without incident, pointed at a different process. The one
         * thing at risk is grc itself, not the display.
         *
         * What we are looking for is grc's nvenc_h264_drv_pic_setup_s. Its
         * first word is a magic constant, which makes it findable by scanning,
         * and it is the single most valuable artifact available: the exact
         * configuration a working client hands this engine. Also searched for
         * is a host1x SETCL to class 0x21, which would give the real method
         * sequence - including any method we never emit. */
        constexpr u64 GrcProgramIdValue = 0x0100000000000035ull;

        struct ScanHit { u64 addr; u32 kind; u32 word0, word1, word2, word3; };

        void TryGrcScan() {
            VicStage("grcscan:1");
            LogLine("   ---- GRC OBSERVER (read-only; no channel, no submit) ----");

            os::ProcessId pid = {};
            {
                const Result r = ::ams::pm::dmnt::GetProcessId(std::addressof(pid), ncm::ProgramId{GrcProgramIdValue});
                LogLine("   pm:dmnt GetProcessId(%016llx) rc=0x%x -> pid=%llu",
                        static_cast<unsigned long long>(GrcProgramIdValue), r.GetValue(),
                        static_cast<unsigned long long>(pid.value));
                if (R_FAILED(r) || pid.value == 0) {
                    LogLine("   grc is not running - nothing to observe");
                    VicStage("grcscan:no_proc");
                    return;
                }
            }

            ::ams::svc::Handle dbg = ::ams::svc::InvalidHandle;
            const Result r_attach = ::ams::svc::DebugActiveProcess(std::addressof(dbg), pid.value);
            LogLine("   DebugActiveProcess rc=0x%x", r_attach.GetValue());
            if (R_FAILED(r_attach)) { VicStage("grcscan:no_attach"); return; }

            /* Resume grc at once. Attaching stops it, and a stopped recorder
             * is the only thing this run can plausibly disturb - so the window
             * is made as short as the API allows, before any scanning. */
            u32 nev = 0;
            {
                ::ams::svc::DebugEventInfo ev;
                while (nev < 256 && R_SUCCEEDED(::ams::svc::GetDebugEvent(std::addressof(ev), dbg))) { ++nev; }
                const Result rc = ::ams::svc::ContinueDebugEvent(dbg,
                                      ::ams::svc::ContinueFlag_ExceptionHandled | ::ams::svc::ContinueFlag_ContinueAll,
                                      nullptr, 0);
                LogLine("   drained %u events; ContinueDebugEvent rc=0x%x -> grc %s",
                        nev, rc.GetValue(), R_SUCCEEDED(rc) ? "RESUMED" : "STILL HALTED");
            }

            static constexpr u32 NvencMagics[4] = { 0xd0b70006u, 0xc1b70006u, 0xc0b70006u, 0xa0b70006u };
            /* SETCL word: opcode 0, offset 0, class in bits 15:6. */
            const u32 setcl_nvenc = vic::Host1xOpcodeSetClass(0, 0x21, 0);
            const u32 setcl_nvjpg = vic::Host1xOpcodeSetClass(0, 0xC0, 0);
            /* M79: SET_IN_DRV_PIC_SETUP as a method-offset value. Run D found
             * grc's setups and not one NVENC SETCL - like oss-nvjpg on Horizon,
             * grc evidently leaves the class to nvservices - so its command
             * buffers are found by the write that points the engine at a
             * setup, whichever opcode carries it. */
            constexpr u32 MethodDrvPicSetup = 0x710u >> 2;

            /* g_ind_buf is the scratch this scan reads into; it only exists
             * once the VIC heap is up, so "vic" must be armed alongside. */
            if (g_ind_buf == nullptr || g_ind_size < 64 * 1024) {
                LogLine("   no scratch buffer (arm \"vic\" too) - skipping the scan");
                static_cast<void>(::ams::svc::CloseHandle(dbg));
                VicStage("grcscan:no_scratch");
                return;
            }

            enum : u32 { Hit_SetclEnc = 5, Hit_SetclJpg = 6, Hit_Method = 7, Hit_SetclVic = 8, Hit_Status = 9, NumKinds = 10 };
            const u32 setcl_vic = vic::Host1xOpcodeSetClass(0, 0x5D, 0);
            /* M81: grc's own NVENC status blocks, found by content. Run F's
             * job came back with error_status = 2 and an otherwise perfect
             * encode; if grc's frames - which record and play back fine -
             * carry the same flag, it is benign. */
            u32 status_err_hist[4] = {}, status_ucode_nonzero = 0;
            u32 nvic_dumps = 0;
            static constexpr u32 MaxVicDumps = 4;
            static constexpr u32 MaxLogged = 32;
            ScanHit hits[MaxLogged] = {};
            u32 nlogged = 0, nkind[NumKinds] = {};
            u32 nregions = 0, nskipped = 0;
            u64 scanned = 0, skipped_bytes = 0;
            /* M79: M78 stopped at a 96 MB cap in address order and may never
             * have reached grc's command buffers. Command buffers and setups
             * live in small allocations, so every region up to 8 MB is scanned
             * in full and only larger ones (frame and bitstream storage) are
             * skipped - each one noted, so nothing is silently left out. */
            constexpr u64 MaxRegion = 8ull * 1024 * 1024;
            constexpr u64 ScanCap   = 256ull * 1024 * 1024;
            constexpr u64 ChunkSize = 64 * 1024;

            /* M78: every hit is dumped, not just located, as records in the
             * M72 recorder's format (tools/nvrec.py, tools/nvsetup-dump),
             * built in the cached stage buffer and written with
             * WriteSdVerified after detaching. M79: a CMDBUF record's `rq`
             * field carries the offset of the hit inside its payload. */
            constexpr size_t RecCap = 0x40000;
            u8 *const rec = g_stage_buf;
            size_t rec_len = 0;
            const bool can_dump = rec != nullptr && 2 * RecCap <= StreamStageSize && g_ind_size >= FbBlockRowStage + 2 * RecCap;
            auto rec_put = [&](u16 kind, u32 rq, u32 a, u32 b, const void *payload, u32 len) -> u8 * {
                if (!can_dump || rec_len + 32 + len > RecCap) { return nullptr; }
                const u32 ms = static_cast<u32>(armTicksToNs(armGetSystemTick()) / UINT64_C(1000000));
                const u32 hdr[8] = { 0x4352564Eu, static_cast<u32>(kind) | (32u << 16), 0, rq, a, b, len, ms };
                std::memcpy(rec + rec_len, hdr, sizeof(hdr));
                u8 *body = rec + rec_len + 32;
                if (payload != nullptr) { std::memcpy(body, payload, len); }
                rec_len += 32 + len;
                return body;
            };
            char note[160];
            auto rec_note = [&](int n) {
                if (n > 0) { rec_put(9, 0, 0, 0, note, static_cast<u32>(n < static_cast<int>(sizeof(note)) ? n : sizeof(note) - 1)); }
            };
            /* read `len` bytes of grc at `va` straight into a new record */
            u32 ndumped = 0;
            auto dump = [&](u16 kind, u32 rq, u64 va, u32 len) -> u8 * {
                u8 *body = rec_put(kind, rq, static_cast<u32>(va >> 32), static_cast<u32>(va), nullptr, len);
                if (body == nullptr) { return nullptr; }
                if (!DbgRead(dbg, body, va, len)) {
                    std::memset(body, 0, len);
                    rec_note(std::snprintf(note, sizeof(note), "dump @ %#llx: DbgRead failed - payload zeroed",
                                           static_cast<unsigned long long>(va)));
                    return nullptr;
                }
                ++ndumped;
                return body;
            };

            /* setups worth watching: magic, and a picture size and profile that
             * make sense (Run D's two heap hits were some other object) */
            static constexpr u32 MaxSetups = 6;
            u64 setup_va[MaxSetups] = {};
            u32 nsetups = 0;
            auto plausible = [](const u8 *p) {
                nvenc_h264_drv_pic_setup_s st;
                std::memcpy(std::addressof(st), p, sizeof(st));
                const u32 w = st.input_cfg.frame_width_minus1 + 1u, h = st.input_cfg.frame_height_minus1 + 1u;
                return st.sps_data.profile_idc != 0 && w >= 16 && w <= 4096 && h >= 16 && h <= 4096;
            };

            /* command-buffer windows: 2 KB from 0x200 before each hit, at most
             * two per region and twelve in all */
            struct Win { u64 va; u32 len; u32 hit_off; };
            static constexpr u32 MaxWins = 12;
            Win wins[MaxWins] = {};
            u32 nwins = 0;
            /* scan-time dump budgets, so a process full of magic-bearing
             * objects cannot use up the record buffer before the command
             * buffers and the watch get their turn */
            u32 nmagic_dumps = 0, nsetcl_dumps = 0;
            static constexpr u32 MaxMagicDumps = 8, MaxSetclDumps = 4;

            u64 addr = 0;
            for (u32 steps = 0; steps < 8000; ++steps) {
                ::ams::svc::MemoryInfo mi = {};
                ::ams::svc::PageInfo   pi = {};
                if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr)) { break; }
                if (mi.size == 0) { break; }

                const u32 perm  = static_cast<u32>(mi.permission);
                const u32 state = static_cast<u32>(mi.state);
                const bool readable = (perm & ::ams::svc::MemoryPermission_Read) != 0;
                /* Code and stack are not where a driver config struct lives. */
                const bool interesting = readable && mi.size >= 0x1000 &&
                                         state != static_cast<u32>(::ams::svc::MemoryState_Free) &&
                                         state != static_cast<u32>(::ams::svc::MemoryState_Code) &&
                                         state != static_cast<u32>(::ams::svc::MemoryState_AliasCode);

                if (interesting && mi.size > MaxRegion) {
                    ++nskipped;
                    skipped_bytes += mi.size;
                    rec_note(std::snprintf(note, sizeof(note), "skipped region %#llx+%#llx state %#x perm %#x (over 8 MB)",
                                           static_cast<unsigned long long>(mi.base_address),
                                           static_cast<unsigned long long>(mi.size), state, perm));
                } else if (interesting && scanned < ScanCap) {
                    ++nregions;
                    u32 region_wins = 0;
                    const u64 region_end = mi.base_address + mi.size;
                    for (u64 off = 0; off < mi.size && scanned < ScanCap; off += ChunkSize) {
                        const u64 n = (mi.size - off < ChunkSize) ? (mi.size - off) : ChunkSize;
                        if (!DbgRead(dbg, g_ind_buf, mi.base_address + off, n)) { break; }
                        scanned += n;
                        const u32 *w = reinterpret_cast<const u32 *>(g_ind_buf);
                        const u64 nw = n / 4;
                        for (u64 i = 0; i + 4 < nw; ++i) {
                            u32 kind = 0;
                            for (u32 m = 0; m < 4; ++m) { if (w[i] == NvencMagics[m]) { kind = 1 + m; } }
                            /* M78: a SETCL counts only if the next word writes the
                             * method-offset register (0x10) with INCR, NONINCR or
                             * MASK. */
                            const u32 nx = w[i + 1] >> 16;
                            /* M81: or a write to THI register 0x0B, which is what
                             * grc's NVENC jobs do right after SETCL (Run E) */
                            const bool method_next = nx == 0x1010 || nx == 0x2010 || nx == 0x3010 || nx == 0x100b;
                            if (kind == 0 && w[i] == setcl_nvenc && method_next) { kind = Hit_SetclEnc; }
                            if (kind == 0 && w[i] == setcl_nvjpg && method_next) { kind = Hit_SetclJpg; }
                            if (kind == 0 && w[i] == setcl_vic   && method_next) { kind = Hit_SetclVic; }
                            if (kind == 0 && i + 11 < nw) {
                                /* nvenc_pic_stat_s: 3600 MBs (720p), pic_type 0-3,
                                 * 1-64 slices, a bit count that fits the buffer */
                                const u32 mbs = (w[i + 10] & 0xFFFF) + (w[i + 10] >> 16);
                                const u32 pt = w[i + 4] & 0xFFFF, ns = w[i + 4] >> 16;
                                if (mbs == 3600 && pt <= 3 && ns >= 1 && ns <= 64 &&
                                    w[i + 2] != 0 && w[i + 2] <= 1382400u * 8 && w[i + 9] <= 1382400u) {
                                    kind = Hit_Status;
                                    ++status_err_hist[w[i + 1] & 3];
                                    if ((w[i + 1] >> 2) != 0) { ++status_ucode_nonzero; }
                                    if (nkind[Hit_Status] < 32) rec_note(std::snprintf(note, sizeof(note),
                                             "grc status @ %#llx: picture_index %#x error_status %u ucode %#x bits %u pic_type %u slices %u avgQP %u intra/inter %u/%u",
                                             static_cast<unsigned long long>(mi.base_address + off + i * 4),
                                             w[i], w[i + 1] & 3, w[i + 1] >> 2, w[i + 2], pt, ns, w[i + 5] >> 16,
                                             w[i + 10] & 0xFFFF, w[i + 10] >> 16));
                                }
                            }
                            const u32 op = w[i] >> 16;
                            if (kind == 0 && (((op == 0x1010 || op == 0x2010 || op == 0x3010) && w[i + 1] == MethodDrvPicSetup) ||
                                              w[i] == (0x40100000u | MethodDrvPicSetup))) {
                                kind = Hit_Method;
                            }
                            if (kind == 0) { continue; }
                            ++nkind[kind];
                            const u64 hit_addr = mi.base_address + off + i * 4;
                            /* Run E had 326 method writes; list only the first 8 so
                             * the other kinds still get a line each */
                            const bool list_it = kind != Hit_Method || nkind[Hit_Method] <= 8;
                            if (list_it && nlogged < MaxLogged) { hits[nlogged++] = { hit_addr, kind, w[i], w[i+1], w[i+2], w[i+3] }; }

                            if (kind <= 4 && nmagic_dumps < MaxMagicDumps) {
                                ++nmagic_dumps;
                                /* 4 KB of setup: the 512-byte header plus the
                                 * control arrays pic_control points into */
                                u32 want = 0x1000u;
                                if (hit_addr + want > region_end) { want = static_cast<u32>(region_end - hit_addr) & ~3u; }
                                rec_note(std::snprintf(note, sizeof(note), "setup magic @ %#llx in region %#llx+%#llx state %#x perm %#x",
                                                       static_cast<unsigned long long>(hit_addr),
                                                       static_cast<unsigned long long>(mi.base_address),
                                                       static_cast<unsigned long long>(mi.size), state, perm));
                                const u8 *body = dump(8, 0, hit_addr, want);
                                if (body != nullptr && want >= sizeof(nvenc_h264_drv_pic_setup_s) && plausible(body) && nsetups < MaxSetups) {
                                    setup_va[nsetups++] = hit_addr;
                                }
                            } else if (kind == Hit_SetclEnc && nsetcl_dumps < MaxSetclDumps) {
                                ++nsetcl_dumps;
                                u32 want = 0x400u;
                                if (hit_addr + want > region_end) { want = static_cast<u32>(region_end - hit_addr) & ~3u; }
                                rec_note(std::snprintf(note, sizeof(note), "NVENC SETCL @ %#llx", static_cast<unsigned long long>(hit_addr)));
                                dump(7, 0, hit_addr, want);
                            } else if (kind == Hit_SetclVic && nvic_dumps < MaxVicDumps) {
                                /* M81: does grc drive the VIC too? A working VIC job
                                 * would show how the RGB -> YUV matrix is really set */
                                ++nvic_dumps;
                                u32 want = 0x400u;
                                if (hit_addr + want > region_end) { want = static_cast<u32>(region_end - hit_addr) & ~3u; }
                                rec_note(std::snprintf(note, sizeof(note), "VIC SETCL @ %#llx in region %#llx+%#llx state %#x",
                                                       static_cast<unsigned long long>(hit_addr),
                                                       static_cast<unsigned long long>(mi.base_address),
                                                       static_cast<unsigned long long>(mi.size), state));
                                dump(7, 0, hit_addr, want);
                            } else if (kind == Hit_Method && region_wins < 2 && nwins < MaxWins) {
                                bool covered = false;
                                for (u32 k = 0; k < nwins; ++k) {
                                    if (hit_addr >= wins[k].va && hit_addr < wins[k].va + wins[k].len) { covered = true; }
                                }
                                if (!covered) {
                                    const u64 ws = (hit_addr - mi.base_address > 0x200) ? hit_addr - 0x200 : mi.base_address;
                                    u32 wl = 0x800u;
                                    if (ws + wl > region_end) { wl = static_cast<u32>(region_end - ws) & ~3u; }
                                    wins[nwins] = { ws, wl, static_cast<u32>(hit_addr - ws) };
                                    rec_note(std::snprintf(note, sizeof(note), "SET_IN_DRV_PIC_SETUP write @ %#llx (+%#x in the dump) in region %#llx+%#llx state %#x",
                                                           static_cast<unsigned long long>(hit_addr), wins[nwins].hit_off,
                                                           static_cast<unsigned long long>(mi.base_address),
                                                           static_cast<unsigned long long>(mi.size), state));
                                    dump(7, wins[nwins].hit_off, ws, wl);
                                    ++nwins;
                                    ++region_wins;
                                }
                            }
                        }
                    }
                }

                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { break; }
                addr = next;
            }

            /* ---- M79: watch grc's setup ring --------------------------------
             * Run D caught three P-frame setups (frame_num 1 and 2). The first
             * job we replay should be an intra frame, which needs no reference
             * picture, so poll the plausible setups for up to three seconds and
             * dump each new (slot, frame_num, pic_type), always keeping intra
             * ones. At 30 fps and a GOP of 15 an intra frame comes every
             * 0.5 s. When the first one shows up, the command-buffer windows
             * are dumped again at that same moment. grc runs throughout; each
             * pass drains any debug event so nothing is left halted. */
            u32 polls = 0, extra_setups = 0, extra_nonintra = 0, nev_watch = 0;
            bool intra_seen = false, cmd_redumped = false;
            u32 seen_n = 0;
            struct Seen { u32 slot; u32 frame_num; u32 pic_type; };
            Seen seen[48] = {};
            const u64 w0 = armTicksToNs(armGetSystemTick());
            if (nsetups > 0) {
                alignas(8) u8 hdr_buf[sizeof(nvenc_h264_drv_pic_setup_s)];
                while (armTicksToNs(armGetSystemTick()) - w0 < UINT64_C(3000000000)) {
                    ++polls;
                    {
                        ::ams::svc::DebugEventInfo ev;
                        u32 n = 0;
                        while (n < 64 && R_SUCCEEDED(::ams::svc::GetDebugEvent(std::addressof(ev), dbg))) { ++n; }
                        if (n != 0) {
                            nev_watch += n;
                            static_cast<void>(::ams::svc::ContinueDebugEvent(dbg,
                                ::ams::svc::ContinueFlag_ExceptionHandled | ::ams::svc::ContinueFlag_ContinueAll, nullptr, 0));
                        }
                    }
                    for (u32 k = 0; k < nsetups; ++k) {
                        if (!DbgRead(dbg, hdr_buf, setup_va[k], sizeof(hdr_buf))) { continue; }
                        nvenc_h264_drv_pic_setup_s st;
                        std::memcpy(std::addressof(st), hdr_buf, sizeof(st));
                        const u32 fn = st.pic_control.frame_num, pt = st.pic_control.pic_type;
                        bool known = false;
                        for (u32 j = 0; j < seen_n; ++j) {
                            if (seen[j].slot == k && seen[j].frame_num == fn && seen[j].pic_type == pt) { known = true; }
                        }
                        if (known) { continue; }
                        if (seen_n < 48) { seen[seen_n++] = { k, fn, pt }; }
                        const bool intra = pt >= 2;   /* 2 = I, 3 = IDR */
                        if (extra_setups >= 8 || (!intra && extra_nonintra >= 3)) { continue; }
                        rec_note(std::snprintf(note, sizeof(note), "watch +%llu ms: slot %u @ %#llx frame_num %u pic_type %u%s",
                                               static_cast<unsigned long long>((armTicksToNs(armGetSystemTick()) - w0) / 1000000),
                                               k, static_cast<unsigned long long>(setup_va[k]), fn, pt, intra ? " (INTRA)" : ""));
                        if (dump(8, 0, setup_va[k], 0x1000) != nullptr) {
                            ++extra_setups;
                            if (!intra) { ++extra_nonintra; }
                        }
                        if (intra && !cmd_redumped) {
                            rec_note(std::snprintf(note, sizeof(note), "intra frame seen: command-buffer windows dumped again now"));
                            for (u32 j = 0; j < nwins; ++j) { dump(7, wins[j].hit_off, wins[j].va, wins[j].len); }
                            cmd_redumped = true;
                        }
                        intra_seen = intra_seen || intra;
                    }
                    if (intra_seen && extra_nonintra >= 2) { break; }
                    os::SleepThread(TimeSpan::FromMilliSeconds(5));
                }
            }
            const u64 watch_ms = (armTicksToNs(armGetSystemTick()) - w0) / 1000000;

            static_cast<void>(::ams::svc::CloseHandle(dbg));
            LogLine("   scanned %llu KB across %u regions; skipped %u region(s) over 8 MB (%llu KB)%s",
                    static_cast<unsigned long long>(scanned / 1024), nregions, nskipped,
                    static_cast<unsigned long long>(skipped_bytes / 1024),
                    scanned >= ScanCap ? "  (hit the 256 MB cap)" : "");
            LogLine("   hits: setup magic %u, NVENC SETCL %u, NVJPG SETCL %u, VIC SETCL %u, SET_IN_DRV_PIC_SETUP writes %u, NVENC status blocks %u",
                    nkind[1] + nkind[2] + nkind[3] + nkind[4], nkind[Hit_SetclEnc], nkind[Hit_SetclJpg],
                    nkind[Hit_SetclVic], nkind[Hit_Method], nkind[Hit_Status]);
            LogLine("   grc's own NVENC status blocks: error_status 0:%u 1:%u 2:%u 3:%u, ucode_error_status non-zero in %u",
                    status_err_hist[0], status_err_hist[1], status_err_hist[2], status_err_hist[3], status_ucode_nonzero);

            static const char *KindName[NumKinds] = { "?", "NVENC magic 5.0", "NVENC magic 6.0",
                                                      "NVENC magic 1.0", "MSENC magic 2.0",
                                                      "SETCL class 0x21 (NVENC)", "SETCL class 0xC0 (NVJPG)",
                                                      "SET_IN_DRV_PIC_SETUP write", "SETCL class 0x5D (VIC)",
                                                      "NVENC status block" };
            for (u32 i = 0; i < nlogged; ++i) {
                LogLine("   hit %2u @ %#llx  %-26s  %08x %08x %08x %08x", i,
                        static_cast<unsigned long long>(hits[i].addr),
                        KindName[hits[i].kind < NumKinds ? hits[i].kind : 0],
                        hits[i].word0, hits[i].word1, hits[i].word2, hits[i].word3);
            }
            LogLine("   plausible setups %u, command-buffer windows %u; watch: %u polls in %llu ms, %u new setups dumped, intra %s, %u debug events",
                    nsetups, nwins, polls, static_cast<unsigned long long>(watch_ms), extra_setups,
                    intra_seen ? "CAPTURED" : "not seen", nev_watch);
            if (nkind[1] + nkind[2] + nkind[3] + nkind[4] + nkind[Hit_Method] == 0) {
                LogLine("   nothing found. Either grc is idle and has not allocated its encoder");
                LogLine("   buffers, or they are in memory this process cannot read.");
            }
            if (!can_dump) {
                LogLine("   no cached stage buffer - hits logged above, nothing dumped");
            } else if (rec_len != 0) {
                LogLine("   dumped %u block(s) into %zu B of records -> sdmc:/grc-scan.bin (decode: tools/nvrec.py)", ndumped, rec_len);
                WriteSdVerified("sdmc:/grc-scan.bin", rec, rec_len, rec + RecCap, nullptr);
            }
            VicStage("grcscan:done");
        }

        void TryNvencPhaseA(u32 nvmap_fd, u32 cmd_handle) {
            if (g_engine_wedged) { LogLine("   nvenc-phaseA: skipped - an engine job is stuck this boot"); return; }
            if (g_clk_armed) { ClocksHoldForEngines("nvenc-phaseA"); }
            VicStage("nv:1_open_msenc");
            u32 efd = 0, nverr = 0;
            if (R_FAILED(NvOpen("/dev/nvhost-msenc", std::addressof(efd), std::addressof(nverr))) || nverr != 0) {
                LogLine("   NVENC: /dev/nvhost-msenc open FAILED nverr=%u", nverr);
                VicStage("nv:1_FAILED");
                return;
            }
            LogLine("   ---- NVENC phase A ----");
            LogLine("   /dev/nvhost-msenc open fd=%u", efd);

            u32 esyncpt = 0;
            {
                struct { u32 module_id; u32 syncpt; } gs = { 0, 0 };
                nverr = 0;
                const auto rc = NvIoctl(efd, NvHostIocChannelGetSyncpoint, std::addressof(gs), sizeof(gs), std::addressof(nverr));
                esyncpt = gs.syncpt;
                LogLine("   GET_SYNCPOINT rc=0x%x nverr=%u -> syncpt=%u  (VIC uses 12)", rc, nverr, esyncpt);
                if (R_FAILED(rc) || nverr != 0) { NvClose(efd); VicStage("nv:2_FAILED"); return; }
            }
            {
                struct { u32 fd; } sn = { nvmap_fd };
                nverr = 0;
                const auto rc = NvIoctl(efd, NvHostIocChannelSetNvmapFd, std::addressof(sn), sizeof(sn), std::addressof(nverr));
                LogLine("   SET_NVMAP_FD(%u) rc=0x%x nverr=%u", nvmap_fd, rc, nverr);
            }

            VicStage("nv:3_submit");
            auto *w = reinterpret_cast<u32 *>(g_vic_cmd_buf);
            u32 words = AppendIncrSyncpt(w, 0, esyncpt, false);   /* IMMEDIATE, no engine op */
            armDCacheFlush(g_vic_cmd_buf, VicCmdSize);

            alignas(8) u8 sb[16 + 12 + 20 + 4] = {};
            u32 off = 0;
            auto put = [&](u32 v) { std::memcpy(sb + off, std::addressof(v), 4); off += 4; };
            put(1); put(0); put(1); put(1);
            put(cmd_handle); put(0); put(words);
            put(esyncpt); put(1); put(0); put(0); put(0);
            const u32 fence_off = off; put(0);
            const u32 sz = off;

            const u32 req = (UINT32_C(3) << 30) | (sz << 16) | (0x00u << 8) | 0x01u;
            u32 fence_val = 0;
            nverr = 0;
            const auto rc = NvIoctl(efd, req, sb, sz, std::addressof(nverr));
            std::memcpy(std::addressof(fence_val), sb + fence_off, 4);
            LogLine("   CHANNEL_SUBMIT req=0x%08x sz=%u words=%u rc=0x%x nverr=%u -> fence=%u",
                    req, sz, words, rc, nverr, fence_val);

            if (R_SUCCEEDED(rc) && nverr == 0) {
                u32 cfd = 0, ce = 0;
                if (R_SUCCEEDED(NvOpen("/dev/nvhost-ctrl", std::addressof(cfd), std::addressof(ce))) && ce == 0) {
                    struct { u32 id; u32 thresh; u32 timeout; } a = { esyncpt, fence_val, 100 };
                    u32 we = 0;
                    NvIoctl(cfd, NvHostIocCtrlSyncptWait, std::addressof(a), sizeof(a), std::addressof(we));
                    struct { u32 id; u32 value; } r = { esyncpt, 0 };
                    u32 re = 0;
                    NvIoctl(cfd, NvHostIocCtrlSyncptRead, std::addressof(r), sizeof(r), std::addressof(re));
                    const bool ok = r.value >= fence_val;
                    LogLine("   WAIT nverr=%u syncpt=%u (want >= %u)  %s", we, r.value, fence_val,
                            ok ? "*** NVENC CHANNEL USABLE ***" : "fence did not advance");
                    NvClose(cfd);
                    VicStage(ok ? "nv:PHASE_A_OK" : "nv:fence_stuck");
                }
            } else {
                LogLine("   submit rejected - the msenc channel does not take this ABI");
                VicStage("nv:submit_rejected");
            }
            NvClose(efd);
        }

        void VicWorkerThread(void *) {
            bool ui_started = false;
            if (g_stream_any_core) {
                /* ideal core 3 as before; cores 0-2 when one of them is idle */
                os::SetThreadCoreMask(os::GetCurrentThread(), 3, 0xF);
                LogLine("VIC worker: may run on any core");
            }
            for (;;) {
                os::SleepThread(TimeSpan::FromMilliSeconds(200));
                UsbFollowStreamSwitch();
                /* v0.7.14: with home_menu = 1 the engines do not wait for the
                 * first game's present - the HOME menu streams from boot
                 * (test2: nothing until a game was opened) */
                if (!ui_started && g_ui_stream_armed && g_live_armed && g_vic_pending.load(std::memory_order_acquire) < 0 &&
                    armTicksToNs(armGetSystemTick()) >= static_cast<u64>(g_probe_delay_s) * UINT64_C(1000000000)) {
                    ui_started = true;
                    LogLine("live: home_menu - starting without waiting for a game");
                    g_last_slot = 0;
                    RunVicBlit(0);
                    while (g_rearm.exchange(false)) { RunVicBlit(g_last_slot); }
                }
                const s32 slot = g_vic_pending.exchange(-1, std::memory_order_acq_rel);
                if (slot >= 0) {
                    g_last_slot = slot;
                    RunVicBlit(slot);
                }
                while (g_rearm.exchange(false)) { RunVicBlit(g_last_slot); }
            }
        }

    }

    void StartVicWorker() {
        if (!g_vic_armed) { return; }
        /* M60b: deliberately LOWER priority than main/IPC (higher number is
         * lower priority on Horizon). All our threads share core 3, so a worker
         * at equal priority round-robins against the IPC thread and the game
         * blocks on binder calls we never get scheduled to answer. Below it,
         * IPC preempts us the moment a request arrives and the worker simply
         * uses what is left. */
        const s32 worker_prio = ThreadBasePriority() + 4;
        SFT_ABORT_UNLESS(os::CreateThread(std::addressof(g_vic_thread), VicWorkerThread, nullptr,
                                        g_vic_stack, sizeof(g_vic_stack), worker_prio));
        os::SetThreadNamePointer(std::addressof(g_vic_thread), "applet-mitm.VIC");
        os::StartThread(std::addressof(g_vic_thread));
        NoteThread(std::addressof(g_vic_thread));
        g_vic_stage.store("waiting", std::memory_order_relaxed);
        LogLine("VIC worker started (execute=%s)", g_vic_execute ? "PhaseB-full-blit" : "PhaseA-noop-cmdbuf");
    }

    void RequestVicBlit(s32 slot) {
        /* binder thread: hand off and get out. */
        g_vic_pending.store(slot, std::memory_order_release);
    }

}
