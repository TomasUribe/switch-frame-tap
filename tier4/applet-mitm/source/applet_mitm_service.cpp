#include "applet_mitm_service.hpp"
#include <cstdio>
#include <cstring>
#include "applet_mitm_sm.hpp"
#include "applet_mitm_clk.hpp"
#include "applet_mitm_log.hpp"
#include "applet_mitm_gbuf.hpp"
#include "applet_mitm_nv.hpp"
#include "applet_mitm_am.hpp"
#include "applet_mitm_control.hpp"
#include "applet_mitm_uibinder.hpp"
#include "applet_mitm_dockclk.hpp"
#include "applet_mitm_auto1080.hpp"
#include "applet_mitm_front.hpp"
#include "applet_mitm_uisource.hpp"
#include <atomic>

namespace ams::mitm::applet {

    namespace {

        /* queueBuffer runs at up to 60 Hz; one open/append/close per line would
         * hammer the SD card. Log the first few of each transaction code, then
         * only a periodic heartbeat. */
        constinit std::atomic<u32> g_txn_total{0};
        constinit std::atomic<u32> g_txn_per_code[32] = {};
        /* the VIC blit fires exactly once, ever - never per-frame */
        constinit std::atomic<bool> g_blit_attempted{false};

        /* queueBuffer's parcel begins with writeInterfaceToken, not with the
         * arguments: [u32 strict_mode_policy][u32 len][UTF-16 name, len+1 units,
         * padded to 4]. Reading the first word gave 0x100 - that is
         * STRICT_MODE_PENALTY_GATHER, which is why the slot came back as 256.
         * For "android.gui.IGraphicBufferProducer" (34 units) the slot lands at
         * payload+80, i.e. parcel offset 96. Parsed rather than hardcoded. */
        s32 ParseQueueBufferSlot(const u8 *p, size_t sz) {
            if (p == nullptr || sz < 24) { return -1; }
            u32 data_off = 0;
            std::memcpy(std::addressof(data_off), p + 4, sizeof(data_off));
            if (static_cast<size_t>(data_off) + 8 > sz) { return -1; }

            u32 len = 0;
            std::memcpy(std::addressof(len), p + data_off + 4, sizeof(len));
            if (len == 0 || len > 128) { return -1; }

            size_t off = static_cast<size_t>(data_off) + 8 + (static_cast<size_t>(len) + 1) * 2;
            off = (off + 3) & ~static_cast<size_t>(3);
            if (off + 4 > sz) { return -1; }

            s32 slot = 0;
            std::memcpy(std::addressof(slot), p + off, sizeof(slot));
            return slot;
        }

        /* M88: queueBuffer's input after the slot is a flattened
         * BqBufferInput (libnx buffer_producer.h): int32 length, int32 fd
         * count, then { s64 timestamp; s32 isAutoTimestamp; rect crop;
         * s32 scalingMode; u32 transform, stickyTransform, unk, swapInterval;
         * NvMultiFence fence } - the fence at +48: u32 count, then up to four
         * { u32 syncpt id; u32 value }. */
        bool ParseQueueBufferFence(const u8 *p, size_t sz, u32 *n, u64 out[4], u32 *transform, s32 crop[4]) {
            if (p == nullptr || sz < 24) { return false; }
            u32 data_off = 0, len = 0;
            std::memcpy(std::addressof(data_off), p + 4, sizeof(data_off));
            if (static_cast<size_t>(data_off) + 8 > sz) { return false; }
            std::memcpy(std::addressof(len), p + data_off + 4, sizeof(len));
            if (len == 0 || len > 128) { return false; }
            size_t off = static_cast<size_t>(data_off) + 8 + (static_cast<size_t>(len) + 1) * 2;
            off = (off + 3) & ~static_cast<size_t>(3);
            off += 4;                                   /* the slot */
            if (off + 8 + 84 > sz) { return false; }
            u32 flen = 0;
            std::memcpy(std::addressof(flen), p + off, sizeof(flen));
            if (flen < 84 || flen > 0x100) { return false; }
            const u8 *in = p + off + 8;
            /* v0.4.1: the transform the compositor applies (+32) and the
             * crop rectangle (+12: left, top, right, bottom) */
            std::memcpy(transform, in + 32, 4);
            std::memcpy(crop, in + 12, 16);
            u32 cnt = 0;
            std::memcpy(std::addressof(cnt), in + 48, sizeof(cnt));
            if (cnt > 4) { return false; }
            for (u32 k = 0; k < 4; ++k) {
                u32 id = 0, v = 0;
                std::memcpy(std::addressof(id), in + 52 + 8 * k, 4);
                std::memcpy(std::addressof(v), in + 56 + 8 * k, 4);
                out[k] = (static_cast<u64>(id) << 32) | v;
            }
            *n = cnt;
            return true;
        }

        const char *TxnName(u32 code) {
            switch (code) {
                case 1:  return "requestBuffer";
                case 2:  return "setBufferCount";
                case 3:  return "dequeueBuffer";
                case 4:  return "detachBuffer";
                case 5:  return "detachNextBuffer";
                case 6:  return "attachBuffer";
                case 7:  return "queueBuffer";
                case 8:  return "cancelBuffer";
                case 9:  return "query";
                case 10: return "connect";
                case 11: return "disconnect";
                case 12: return "setSidebandStream";
                case 13: return "allocateBuffers";
                case 14: return "setPreallocatedBuffer";
                default: return "?";
            }
        }

    }

    /* v0.7.14 probe2: the same readers for the HOME menu's and applets' dispdrv traffic */
    s32 ParseParcelSlot(const u8 *p, size_t sz) { return ParseQueueBufferSlot(p, sz); }
    bool ParseParcelQueueInput(const u8 *p, size_t sz, u32 *n, u64 out[4], u32 *transform, s32 crop[4]) {
        return ParseQueueBufferFence(p, sz, n, out, transform, crop);
    }

    /* ---- the present records the capture reads (the game's queueBuffer,
     * or v0.7.14's HOME-menu feeder) ------------------------------------- */
    constinit std::atomic<bool> g_ui_session_active{false};
    constinit std::atomic<bool> g_game_presented_in_ui{false};

    /* v0.7.16: a crop in the middle of the game's surface (2 px either way), w << 16 | h; 0: not */
    static u32 CenteredCrop(const s32 crop[4]) {
        const s32 cw = crop[2] - crop[0], chh = crop[3] - crop[1];
        const s32 sw = static_cast<s32>(g_game_surface.width), sh = static_cast<s32>(g_game_surface.height);
        if (cw <= 0 || chh <= 0 || sw <= 0 || sh <= 0 || (crop[0] == 0 && crop[1] == 0)) { return 0; }
        const s32 dx = 2 * crop[0] + cw - sw, dy = 2 * crop[1] + chh - sh;
        if (dx < -2 || dx > 2 || dy < -2 || dy > 2) { return 0; }
        return static_cast<u32>(cw) << 16 | static_cast<u32>(chh);
    }

    /* v0.7.20: a crop that starts elsewhere than (0,0) and is not centred -
     * Final Fantasy XII handheld presents its 1280x720 picture at (0,360) of
     * a 1920x1080 surface (jmk8899, GBAtemp: a small picture in the stream);
     * out: x << 16 | y, returns w << 16 | h (0: not such a crop) */
    static u32 OffsetCrop(const s32 crop[4], u32 *xy) {
        *xy = 0;
        const s32 cw = crop[2] - crop[0], chh = crop[3] - crop[1];
        const s32 sw = static_cast<s32>(g_game_surface.width), sh = static_cast<s32>(g_game_surface.height);
        if (cw <= 0 || chh <= 0 || sw <= 0 || sh <= 0 || crop[0] < 0 || crop[1] < 0) { return 0; }
        if ((crop[0] == 0 && crop[1] == 0) || CenteredCrop(crop) != 0 || crop[2] > sw || crop[3] > sh) { return 0; }
        *xy = static_cast<u32>(crop[0]) << 16 | static_cast<u32>(crop[1]);
        return static_cast<u32>(cw) << 16 | static_cast<u32>(chh);
    }

    void RecordPresent(s32 qs, bool have_fence, u32 fn, const u64 fv[4], u32 xf, const s32 crop[4]) {
        static constinit os::SdkMutex s_record_lock;   /* the vi server threads and the UI feeder */
        std::scoped_lock lk(s_record_lock);
        g_queue_transform.store(xf, std::memory_order_relaxed);
        {
            const s32 cw = crop[2] - crop[0], chh = crop[3] - crop[1];
            g_queue_crop_wh.store((cw > 0 && chh > 0) ? (static_cast<u32>(cw) << 16 | static_cast<u32>(chh)) : 0, std::memory_order_relaxed);
            g_queue_crop_origin0.store(crop[0] == 0 && crop[1] == 0, std::memory_order_relaxed);
            g_queue_crop_c.store(CenteredCrop(crop), std::memory_order_relaxed);
            {
                u32 xy = 0;
                const u32 owh = OffsetCrop(crop, std::addressof(xy));
                g_queue_crop_o.store(xy, std::memory_order_relaxed);
                g_queue_crop_ow.store(owh, std::memory_order_relaxed);
            }
            /* v0.7.9: this game's crop follows its mode (it has shown a
             * whole 1920x1080 picture) - the size check trusts it */
            if (cw >= 1920 && chh >= 1080) { g_crop_full_pid.store(g_app_pid.load(std::memory_order_relaxed), std::memory_order_relaxed); }
        }
        /* M89: seqlock - odd while slot, fence, tick and count change
         * together, so the capture never pairs one present's slot with
         * another's fence */
        g_queue_seq.fetch_add(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        if (qs >= 0 && qs < 8) { g_queue_slot.store(qs, std::memory_order_relaxed); }
        if (have_fence) {
            for (u32 k = 0; k < 4; ++k) { g_queue_fence[k].store(fv[k], std::memory_order_relaxed); }
            g_queue_fence_n.store(fn, std::memory_order_relaxed);
        } else {
            g_queue_fence_n.store(0, std::memory_order_relaxed);
        }
        const u64 qtick = armGetSystemTick();
        g_queue_tick.store(qtick, std::memory_order_relaxed);
        {
            /* M96: this present's record, complete before the count moves */
            const u32 c = g_queue_count.load(std::memory_order_relaxed) + 1;
            PresentRec &r = g_present_ring[c % PresentRingSize];
            r.seq.fetch_add(1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
            r.count.store(c, std::memory_order_relaxed);
            r.slot.store((qs >= 0 && qs < 8) ? qs : -1, std::memory_order_relaxed);
            r.fence_n.store(have_fence ? fn : 0, std::memory_order_relaxed);
            for (u32 k = 0; k < 4; ++k) { r.fence[k].store(have_fence ? fv[k] : 0, std::memory_order_relaxed); }
            r.tick.store(qtick, std::memory_order_relaxed);
            r.transform.store(xf, std::memory_order_relaxed);
            {
                const s32 cw = crop[2] - crop[0], chh = crop[3] - crop[1];
                r.crop.store((cw > 0 && chh > 0 && crop[0] == 0 && crop[1] == 0) ? (static_cast<u32>(cw) << 16 | static_cast<u32>(chh)) : 0, std::memory_order_relaxed);
                r.crop_c.store(CenteredCrop(crop), std::memory_order_relaxed);
                u32 xy = 0;
                const u32 owh = OffsetCrop(crop, std::addressof(xy));
                r.crop_o.store(xy, std::memory_order_relaxed);
                r.crop_ow.store(owh, std::memory_order_relaxed);
            }
            r.seq.fetch_add(1, std::memory_order_release);
        }
        g_queue_count.fetch_add(1, std::memory_order_release);
        g_queue_seq.fetch_add(1, std::memory_order_release);
    }

    /* ---- IHOSBinderDriver: the frame pipeline -------------------------- */

    Result BinderMitm::TransactParcelAuto(s32 session_id, u32 code, u32 flags, const sf::InAutoSelectBuffer &parcel_in, const sf::OutAutoSelectBuffer &parcel_out) {
        R_RETURN(this->Transact(session_id, code, flags, parcel_in.GetPointer(), parcel_in.GetSize(), parcel_out.GetSize()));
    }

    /* v0.7.17: the same transaction with map-alias buffers - what games built
     * before firmware 3.0.0 send (TransactParcelAuto came with it). Fast RMX's
     * presents all went through here, unseen: the stream sat on the HOME menu
     * with "the game is not on screen" (#41). */
    Result BinderMitm::TransactParcel(s32 session_id, u32 code, u32 flags, const sf::InBuffer &parcel_in, const sf::OutBuffer &parcel_out) {
        static bool said = false;
        if (!said) { said = true; LogLine("binder: program %016llx uses TransactParcel (command 0, before firmware 3.0.0)", static_cast<unsigned long long>(m_client_info.program_id.value)); }
        R_RETURN(this->Transact(session_id, code, flags, parcel_in.GetPointer(), parcel_in.GetSize(), parcel_out.GetSize()));
    }

    Result BinderMitm::Transact(s32 session_id, u32 code, u32 flags, const void *in, size_t in_size, size_t out_size) {
        /* v0.7.14: Tesla's layer - its presents for the overlays, never the game's capture */
        if (m_client_info.program_id.value == TeslaProgramId) {
            OvlNoteTeslaTransaction(code, in, in_size);
            /* v0.7.24 (#79): the size and format of the overlay's buffers - the
             * capture expects Ultrahand's 448x720 RGBA4444; Status Monitor's
             * Mini/Micro (docked) may draw others, and then never shows */
            if (code == 14) {
                static u32 said = 0;
                if (said < 6) {
                    if (const auto *gb = FindGraphicBuffer(in, in_size); gb != nullptr) { ++said; LogGraphicBuffer("Tesla setPreallocatedBuffer", gb); }
                }
            }
            R_RETURN(sm::mitm::ResultShouldForwardToSession());
        }
        /* v0.7.14 probe4: a library applet's relay - logged, never the game's capture */
        if (IsLibraryApplet(m_client_info.program_id.value)) {
            UiNoteTransaction(m_client_info.program_id.value, session_id, code, in, in_size);
            R_RETURN(sm::mitm::ResultShouldForwardToSession());
        }
        GameBinderTransaction(m_client_info, session_id, code, flags, in, in_size, out_size);
        R_RETURN(sm::mitm::ResultShouldForwardToSession());
    }

    /* v0.7.14: a game's binder transaction - through vi:u's relay, vi:m's (homebrew,
     * hbmenu) or dispdrv (the Album) */
    void GameBinderTransaction(const sm::MitmProcessInfo &ci, s32 session_id, u32 code, u32 flags, const void *in_ptr, size_t in_size, size_t out_size) {
        struct InView { const void *p; size_t n; const void *GetPointer() const { return p; } size_t GetSize() const { return n; } };
        const InView parcel_in{ in_ptr, in_size };
        const struct { size_t n; size_t GetSize() const { return n; } } parcel_out{ out_size };
        const bool album = IsAlbumProgram(ci.program_id.value);
        const u32 total = g_txn_total.fetch_add(1) + 1;
        const u32 per   = (code < std::size(g_txn_per_code)) ? (g_txn_per_code[code].fetch_add(1) + 1) : 0;
        g_stats.txns.store(total, std::memory_order_relaxed);

        /* first 3 of each code, then a heartbeat every 600 transactions */
        if ((per != 0 && per <= 3) || (total % 600) == 0) {
            LogLine("*** binder txn #%u  program=%016llx  session=%d  code=%u(%s) x%u  flags=0x%x  in=%zu out=%zu",
                    total,
                    static_cast<unsigned long long>(ci.program_id.value),
                    session_id, code, TxnName(code), per, flags,
                    parcel_in.GetSize(), parcel_out.GetSize());
        }
        if (total == 1) { LogMark("binder:first_txn"); }

        /* v0.1.1: only the running application's frames feed the capture.
         * With vi:m wrapped too, anything else that slipped through is passed
         * on untouched (0 = the watcher has not seen an application yet). */
        {
            const u64 ap = g_app_pid.load(std::memory_order_relaxed);
            /* v0.7.14: and the Album / hbmenu, in front of a suspended game */
            if (ap != 0 && ap != ci.process_id.value && !album) { return; }
        }

        /* SET_PREALLOCATED_BUFFER (14) carries a flattened NvGraphicBuffer in
         * its INPUT parcel - the full description of one frame's memory.
         * Games register one per swapchain slot at startup (MK8: 3 = triple
         * buffered). This is the descriptor we need to import and read pixels. */
        /* M87: every registration, not just the first 8 of the boot (a third
         * game launch registered nothing before), with the slot the parcel
         * names - the int32 after the interface token, as in queueBuffer */
        if (code == 14) {
            LogMark("binder:parse_preallocated");
            if (const auto *gb = FindGraphicBuffer(parcel_in.GetPointer(), parcel_in.GetSize()); gb != nullptr) {
                const s32 pslot = ParseQueueBufferSlot(static_cast<const u8 *>(parcel_in.GetPointer()), parcel_in.GetSize());
                char tag[48];
                std::snprintf(tag, sizeof(tag), "setPreallocatedBuffer#%u slot %d", per, pslot);
                LogGraphicBuffer(tag, gb);
                if (album) { CaptureAppletSurface(gb, pslot); } else { CaptureGameSurface(gb, pslot); }
            } else {
                LogLine("    (no NvGraphicBuffer magic found in %zu-byte parcel)", parcel_in.GetSize());
            }
        }

        /* queueBuffer (7): the frame is now rendered and its swapchain slot is
         * the first int32 of the parcel payload. Once the game has presented a
         * few hundred frames (real content on screen), run the one-shot VIC
         * blit against that slot. */
        /* Per-frame bookkeeping for the capture loop: a cheap parse and two
         * relaxed stores. The worker thread polls these to know when a new frame
         * has been presented and which slot holds it. */
        if (code == 7) {
            /* v0.7.1: the vi server runs on several threads now - one present's
             * bookkeeping at a time */
            static constinit os::SdkMutex s_present_lock;
            std::scoped_lock present_lk(s_present_lock);
            const s32 qs = ParseQueueBufferSlot(static_cast<const u8 *>(parcel_in.GetPointer()), parcel_in.GetSize());
            u32 fn = 0, xf = 0;
            u64 fv[4] = {};
            s32 crop[4] = {};
            const bool have_fence = ParseQueueBufferFence(static_cast<const u8 *>(parcel_in.GetPointer()), parcel_in.GetSize(), std::addressof(fn), fv, std::addressof(xf), crop);
            if (!have_fence) { xf = 0; }
            /* v0.4.1: say when a game's transform changes (rare: once per swapchain).
             * v0.7.1: and its crop - does a docked/handheld switch show in it?
             * (at most 60 lines a boot) */
            {
                static constinit u32 s_last_xf = ~0u;
                static constinit s32 s_last_crop[4] = { -1, -1, -1, -1 };
                static constinit u32 s_crop_logs = 0;
                const bool crop_changed = crop[0] != s_last_crop[0] || crop[1] != s_last_crop[1] || crop[2] != s_last_crop[2] || crop[3] != s_last_crop[3];
                if ((xf != s_last_xf || crop_changed) && s_crop_logs < 60) {
                    ++s_crop_logs;
                    for (u32 k = 0; k < 4; ++k) { s_last_crop[k] = crop[k]; }
                    s_last_xf = xf;
                    LogLine("   present transform 0x%x%s%s%s, crop (%d,%d)-(%d,%d)", xf,
                            (xf & 1) ? " flip-H" : "", (xf & 2) ? " flip-V" : "", (xf & 4) ? " rot-90 (not handled)" : "",
                            crop[0], crop[1], crop[2], crop[3]);
                }
            }
            /* v0.7.14: while the HOME menu streams, a game's presents only
             * say that the game is back (the UI session ends on that) */
            if (album) { g_applet_target_pid.store(ci.process_id.value, std::memory_order_relaxed); }
            else if (ci.process_id.value == g_app_pid.load(std::memory_order_relaxed)) {
                g_app_present_tick.store(armGetSystemTick(), std::memory_order_relaxed);
                g_app_shown_pid.store(ci.process_id.value, std::memory_order_relaxed);
            }
            if (g_ui_session_active.load(std::memory_order_relaxed)) {
                const bool ui_quiet = armTicksToNs(armGetSystemTick()) - g_ui_drawn_ns.load(std::memory_order_relaxed) >= UINT64_C(150000000);
                if (ui_quiet && !GameIsBackground(ci.process_id.value)) { g_game_presented_in_ui.store(true, std::memory_order_relaxed); }
            } else {
                g_present_pid.store(ci.process_id.value, std::memory_order_relaxed);
                RecordPresent(qs, have_fence, fn, fv, xf, crop);
            }
        }

        /* Fire on elapsed time, not transaction count. "total > 300" landed at
         * ~50 s, which is still the title screen - too early to be holding a
         * controller in a race. g_probe_delay_s comes from "wait=N" in the arm
         * file and defaults to 120 s. */
        const u64 uptime_s = armTicksToNs(armGetSystemTick()) / UINT64_C(1000000000);
        if (code == 7 && g_vic_armed && uptime_s >= g_probe_delay_s && g_game_surface.armed) {
            bool ex = false;
            if (g_blit_attempted.compare_exchange_strong(ex, true)) {
                const auto *p  = static_cast<const u8 *>(parcel_in.GetPointer());
                const size_t psz = parcel_in.GetSize();
                const s32 qslot  = ParseQueueBufferSlot(p, psz);
                LogMark("binder:vic_blit_requested");
                LogLine("   queueBuffer txn#%u parcel=%zu slot=%d -> handed to VIC worker", total, psz, qslot);
                RequestVicBlit(qslot);
            }
        }
    }

    /* v0.7.13: the forward service, closed with its last reference. These
     * were make_shared<::Service> - a C struct with no destructor - so every
     * app left its display service and binder relay open in vi: ~3 sessions
     * a launch, and around the 15th vi aborted on the next one (a black
     * screen, BigBro030 on GBAtemp; vi crash reports, test12). am's wrappers
     * had it right (MakeForward). */
    std::shared_ptr<::Service> MakeForwardService(const ::Service &s) {
        return std::shared_ptr<::Service>(new ::Service(s), [](::Service *p) { serviceClose(p); delete p; });
    }

    /* ---- IApplicationDisplayService ----------------------------------- */

    Result ViDisplaySvcMitm::GetRelayService(sf::Out<sf::SharedPointer<IBinderMitm>> out) {
        g_stats.relay.fetch_add(1);
        LogMark("GetRelayService:enter");

        ::Service binder_svc = {};
        const Result rc = serviceDispatch(m_forward_service.get(), 100,
            .out_num_objects = 1,
            .out_objects     = std::addressof(binder_svc),
        );
        if (R_FAILED(rc)) {
            LogMark("GetRelayService:forward_FAILED");
            LogLine("   rc=0x%x", rc.GetValue());
            R_RETURN(rc);
        }

        auto shared_srv = MakeForwardService(binder_svc);
        const sf::cmif::DomainObjectId target_object_id{ serviceGetObjectId(std::addressof(binder_svc)) };

        ::ams::sf::impl::g_tier4_pending_mitm_forward = shared_srv;
        out.SetValue(sf::CreateSharedObjectEmplaced<IBinderMitm, BinderMitm>(std::shared_ptr<::Service>(shared_srv), m_client_info), target_object_id);

        LogMark("GetRelayService:wrapped");

        /* (v0.7.1: the M-era indirect-layer probe that ran here once per boot,
         * on the first app's display service, is gone - research, not release) */

        R_SUCCEED();
    }

    Result ViDisplaySvcMitm::GetSystemDisplayService(sf::Out<sf::SharedPointer<IUiSysDisplayMitm>> out) {
        if (!IsLibraryApplet(m_client_info.program_id.value)) { R_RETURN(sm::mitm::ResultShouldForwardToSession()); }
        ::Service sys_svc = {};
        const Result rc = serviceDispatch(m_forward_service.get(), 101,
            .out_num_objects = 1,
            .out_objects     = std::addressof(sys_svc),
        );
        LogLine("   %016llx: GetSystemDisplayService rc=0x%x - wrapped (shared-layer presents logged)",
                static_cast<unsigned long long>(m_client_info.program_id.value), rc.GetValue());
        R_TRY(rc);
        auto shared_srv = MakeForwardService(sys_svc);
        const sf::cmif::DomainObjectId target_object_id{ serviceGetObjectId(std::addressof(sys_svc)) };
        ::ams::sf::impl::g_tier4_pending_mitm_forward = shared_srv;
        out.SetValue(sf::CreateSharedObjectEmplaced<IUiSysDisplayMitm, UiSysDisplayMitm>(std::shared_ptr<::Service>(shared_srv), m_client_info), target_object_id);
        R_SUCCEED();
    }

    Result ViDisplaySvcMitm::OpenDisplay(const DisplayName &display_name, sf::Out<u64> out_display_id) {
        LogMark("OpenDisplay:enter");
        u64 display_id = 0;
        const Result rc = serviceDispatchInOut(m_forward_service.get(), 1010, display_name, display_id);
        if (R_SUCCEEDED(rc)) {
            out_display_id.SetValue(display_id);
            LogLine("   OpenDisplay \"%.32s\" -> display_id=%llu",
                    display_name.data, static_cast<unsigned long long>(display_id));
        } else {
            LogMark("OpenDisplay:forward_FAILED");
            LogLine("   rc=0x%x", rc.GetValue());
        }
        R_RETURN(rc);
    }

    /* ---- v0.7.1: session pairs through sm ------------------------------
     * Every wrapped sub-object (display service, binder) needs a session
     * pair, and svcCreateSession charges the calling process's resource
     * limit. Ours is the Applet group's (application_type 2, kept for the
     * capture memory), whose session limit is 6 for every applet together
     * (Atmosphere pm_spec.cpp). Two per wrapped app left the keyboard applet
     * none: it aborted with 2001-0132 (LimitReached) - kingboxnt's report,
     * and Minecraft's keyboard too. A connection to a port is charged to the
     * process that connects, and through sm that is sm (System group). So:
     * our own port, registered with sm, and sm connects to it for us. */
    namespace {
        constinit os::SdkMutex g_sess_lock;
        constinit os::NativeHandle g_sess_port = os::InvalidNativeHandle;
        constinit u32 g_sess_made = 0, g_sess_fail = 0;
        constexpr sm::ServiceName SessServiceName = sm::ServiceName::Encode("sftap:s");
    }

    u32 SessionsMadeViaSm() { return g_sess_made; }

    Result CreateSessionViaSm(os::NativeHandle *out_server, os::NativeHandle *out_client) {
        std::scoped_lock lk(g_sess_lock);
        /* v0.7.10: this runs inside the game's request, on the thread that
         * will write its reply, and our sm IPC goes through the same TLS
         * message buffer. Opening sm (RegisterClient) and detaching are larger
         * messages than GetServiceHandle alone and overwrote what the reply
         * still needed: the game's next call never arrived and nn::vi aborted
         * (v0.7.10-test5..7; likely also v0.7.1's broken first pair, which
         * sent RegisterService). Restore the buffer on the way out. */
        struct TlsSave {
            u8 buf[0x100];
            TlsSave()  { std::memcpy(buf, armGetTls(), sizeof(buf)); }
            ~TlsSave() { std::memcpy(armGetTls(), buf, sizeof(buf)); }
        } tls_save;
        SmUse sm_use;   /* v0.7.10: sm only while needed (closed before tls_save restores) */
        if (g_sess_port == os::InvalidNativeHandle) {
            if (const Result rc = sm::RegisterService(std::addressof(g_sess_port), SessServiceName, 64, false); R_FAILED(rc)) {
                g_sess_port = os::InvalidNativeHandle;
                if (g_sess_fail++ < 4) { LogLine("sessions: could not register sftap:s rc=0x%x - creating them ourselves", rc.GetValue()); }
                R_RETURN(rc);
            }
        }
        os::NativeHandle client = os::InvalidNativeHandle;
        if (const Result rc = sm::GetServiceHandle(std::addressof(client), SessServiceName); R_FAILED(rc)) {
            if (g_sess_fail++ < 4) { LogLine("sessions: sm connect failed rc=0x%x - creating one ourselves", rc.GetValue()); }
            R_RETURN(rc);
        }
        ::ams::svc::Handle server = ::ams::svc::InvalidHandle;
        if (const Result rc = ::ams::svc::AcceptSession(std::addressof(server), g_sess_port); R_FAILED(rc)) {
            ::ams::svc::CloseHandle(client);
            if (g_sess_fail++ < 4) { LogLine("sessions: accept failed rc=0x%x - creating one ourselves", rc.GetValue()); }
            R_RETURN(rc);
        }
        if (g_sess_made++ == 0) { LogLine("sessions: wrapped objects get their sessions through sm (sftap:s), not from the Applet group's 6"); }
        *out_server = server;
        *out_client = client;
        R_SUCCEED();
    }

    /* ---- vi:u root ---------------------------------------------------- */

    constinit std::atomic<u64> g_app_pid{0};
    constinit std::atomic<u64> g_front_applet_pid{0};
    constinit std::atomic<u64> g_app_shown_pid{0};
    constinit std::atomic<u64> g_docked_mode_pid{0};
    constinit std::atomic<u64> g_crop_full_pid{0};

    namespace {
        alignas(os::ThreadStackAlignment) constinit u8 g_app_watch_stack[8_KB];
        constinit os::ThreadType g_app_watch_thread;

        /* v0.7.13 diagnostic (#15): every non-application process's memory at
         * each app start and exit, as changes from the first look. A slow
         * leak inside one - a session forwarded for each app and never
         * closed - fills its heap without moving the System group, until the
         * heap grows by 2 MB at once: the black screen after ~15 launches,
         * which did not happen with the module not started (test10). */
        struct ProcMem { u64 tid; u64 base; u64 last; };
        constinit ProcMem g_procmem[48] = {};
        constinit u32 g_procmem_n = 0;

        const char *ProcName(u64 tid) {
            switch (tid) {
                case 0x0100000000000000: return "fs";
                case 0x0100000000000003: return "pm";
                case 0x0100000000000004: return "sm";
                case 0x0100000000000012: return "bsdsockets";
                case 0x0100000000000013: return "hid";
                case 0x0100000000000019: return "nvservices";
                case 0x010000000000001F: return "ns";
                case 0x0100000000000022: return "capsrv";
                case 0x0100000000000023: return "am";
                case 0x0100000000000024: return "ssl";
                case 0x010000000000002D: return "vi";
                case 0x0100000000000036: return "grc";
                case 0x0100000000000C20: return "SFT";
                case 0x0100000000000C21: return "SFT-donor";
                default: return nullptr;
            }
        }

        void LogProcessMemory(u64 app_pid) {
            static u64 pids[96];
            s32 n = 0;
            if (R_FAILED(::svcGetProcessList(&n, pids, 96))) { return; }
            const bool first = g_procmem_n == 0;
            char line[480];
            int len = 0;
            u64 total = 0;
            for (s32 i = 0; i < n; ++i) {
                if (pids[i] == app_pid) { continue; }
                os::NativeHandle h = os::InvalidNativeHandle;
                ncm::ProgramLocation loc = {};
                cfg::OverrideStatus st = {};
                if (R_FAILED(::ams::pm::dmnt::AtmosphereGetProcessInfo(std::addressof(h), std::addressof(loc), std::addressof(st), os::ProcessId{pids[i]}))) { continue; }
                u64 used = 0;
                const bool ok = R_SUCCEEDED(::svcGetInfo(&used, InfoType_UsedMemorySize, h, 0));
                os::CloseNativeHandle(h);
                const u64 tid = loc.program_id.value;
                if (!ok || (tid >= 0x0100000000001000ull && tid < 0x0100000000002000ull)) { continue; }   /* applets */
                total += used;
                ProcMem *e = nullptr;
                for (u32 k = 0; k < g_procmem_n; ++k) { if (g_procmem[k].tid == tid) { e = std::addressof(g_procmem[k]); break; } }
                if (e == nullptr) {
                    if (g_procmem_n >= 48) { continue; }
                    e = std::addressof(g_procmem[g_procmem_n++]);
                    *e = { tid, used, used };
                    /* the same room check as below: snprintf returns the length
                     * it wanted, so without it len could pass the end and the
                     * next size (sizeof - len) wrap to a huge number */
                    if (!first && len < static_cast<int>(sizeof(line)) - 64) { len += std::snprintf(line + len, sizeof(line) - len, " new %016llx %llu KB;", static_cast<unsigned long long>(tid), static_cast<unsigned long long>(used / 1024)); }
                    continue;
                }
                if (used != e->last && len < static_cast<int>(sizeof(line)) - 64) {
                    const char *nm = ProcName(tid);
                    char idb[20];
                    if (nm == nullptr) { std::snprintf(idb, sizeof(idb), "%llx", static_cast<unsigned long long>(tid)); nm = idb; }
                    len += std::snprintf(line + len, sizeof(line) - len, " %s %llu KB (%+lld);", nm, static_cast<unsigned long long>(used / 1024),
                                         static_cast<long long>((static_cast<s64>(used) - static_cast<s64>(e->base)) / 1024));
                    e->last = used;
                }
            }
            if (first) { LogLine("process memory: %u processes besides the game, %llu KB - changes from here on are logged", g_procmem_n, static_cast<unsigned long long>(total / 1024)); }
            else if (len > 0) { LogLine("process memory (KB, change since the first look):%s", line); }
        }

        /* v0.7.16: what an application left behind. pm starts the next one
         * only once every resource of the Application group is back to 0 and
         * its memory is 0 (or the 96 MB of gameplay recording) - it waits in
         * a loop, and every pm call waits with it (Kingdom Hearts' launcher
         * quitting into the game hung the console there). The memory comes
         * from the kernel (no pm, so it cannot hang); the group's counters
         * from pm, once, right away. Then the memory every 250 ms for 3 s. */
        void LogAppLeftovers() {
            u64 mem = 0;
            static_cast<void>(svc::GetSystemInfo(std::addressof(mem), svc::SystemInfoType_UsedPhysicalMemorySize, svc::InvalidHandle, svc::PhysicalMemorySystemInfo_Application));
            LogLine("app left: Application memory in use %llu KB (pm starts the next app at 0 or 98304 KB)", static_cast<unsigned long long>(mem / 1024));
            static constexpr struct { svc::LimitableResource r; const char *name; } Res[] = {
                { svc::LimitableResource_PhysicalMemoryMax, "memory" }, { svc::LimitableResource_ThreadCountMax, "threads" },
                { svc::LimitableResource_EventCountMax, "events" }, { svc::LimitableResource_TransferMemoryCountMax, "transfer memories" },
                { svc::LimitableResource_SessionCountMax, "sessions" },
            };
            char line[256];
            int len = 0;
            for (const auto &e : Res) {
                u64 cur = 0, lim = 0;
                const Result rc = ::ams::pm::dmnt::AtmosphereGetCurrentLimitInfo(std::addressof(cur), std::addressof(lim), ::ams::pm::ResourceLimitGroup_Application, e.r);
                if (len < static_cast<int>(sizeof(line)) - 48) {
                    if (R_SUCCEEDED(rc)) { len += std::snprintf(line + len, sizeof(line) - len, " %s %llu;", e.name, static_cast<unsigned long long>(e.r == svc::LimitableResource_PhysicalMemoryMax ? cur / 1024 : cur)); }
                    else { len += std::snprintf(line + len, sizeof(line) - len, " %s rc=0x%x;", e.name, rc.GetValue()); }
                }
            }
            LogLine("app left: Application group still holds (memory in KB):%s", line);
            u64 prev = mem;
            for (u32 i = 0; i < 12; ++i) {
                os::SleepThread(TimeSpan::FromMilliSeconds(250));
                static_cast<void>(svc::GetSystemInfo(std::addressof(mem), svc::SystemInfoType_UsedPhysicalMemorySize, svc::InvalidHandle, svc::PhysicalMemorySystemInfo_Application));
                if (mem != prev) {
                    LogLine("app left: +%u ms Application memory %llu KB", (i + 1) * 250, static_cast<unsigned long long>(mem / 1024));
                    prev = mem;
                }
            }
            LogLine("app left: after 3 s Application memory %llu KB", static_cast<unsigned long long>(mem / 1024));
        }

        /* "1080p by itself" (applet_mitm_auto1080.hpp): SaltyNX's shared
         * memory, asked for once, as our overlay does (SaltySD
         * command 7) and kept mapped. Its port takes one session at a time -
         * a starting game waits for ours to end, so it is over at once. */
        constinit SharedMemory g_salty_shmem = {};
        constinit bool g_salty_mapped = false;
        constinit char g_auto1080_txt[4_KB];

        Result SaltyCall(::Handle port, u32 cmd, u32 payload, ::Handle *out) {
            void *tls = armGetTls();
            CmifRequestFormat fmt = {};
            fmt.request_id = cmd;
            fmt.data_size  = payload;
            fmt.send_pid   = 1;
            CmifRequest req = cmifMakeRequest(tls, fmt);
            std::memset(req.data, 0, payload);
            const ::Result rc = svcSendSyncRequest(port);
            if (R_FAILED(rc)) { return rc; }
            HipcResponse resp = hipcParseResponse(tls);
            const auto *hdr = reinterpret_cast<const CmifOutHeader *>((reinterpret_cast<uintptr_t>(resp.data_words) + 15) & ~uintptr_t(15));
            if (hdr->magic != CMIF_OUT_HEADER_MAGIC) { return MAKERESULT(Module_Libnx, LibnxError_InvalidCmifOutHeader); }
            if (hdr->result != 0) { return hdr->result; }
            if (out != nullptr) {
                if (resp.num_copy_handles == 0) { return MAKERESULT(Module_Libnx, LibnxError_BadInput); }
                *out = resp.copy_handles[0];
            }
            return ResultSuccess();
        }

        bool MapSaltyShared() {
            if (g_salty_mapped) { return true; }
            ::Handle port = INVALID_HANDLE, sh = INVALID_HANDLE;
            if (R_FAILED(svcConnectToNamedPort(std::addressof(port), "SaltySD"))) { return false; }   /* not installed, or busy with a game */
            const Result rc = SaltyCall(port, 7, 16, std::addressof(sh));
            static_cast<void>(SaltyCall(port, 0, 24, nullptr));   /* Term: it closes the session */
            svcCloseHandle(port);
            if (R_FAILED(rc)) { LogLine("auto 1080p: SaltyNX gave no shared memory, rc=0x%x", rc.GetValue()); return false; }
            shmemLoadRemote(std::addressof(g_salty_shmem), sh, auto1080::SharedSize, Perm_Rw);
            const Result rc_map = shmemMap(std::addressof(g_salty_shmem));
            if (R_FAILED(rc_map)) {
                shmemClose(std::addressof(g_salty_shmem));
                LogLine("auto 1080p: mapping SaltyNX's shared memory failed, rc=0x%x", rc_map.GetValue());
                return false;
            }
            g_salty_mapped = true;
            LogLine("auto 1080p: SaltyNX found");
            return true;
        }

        /* the overlay's file into g_auto1080_txt; its size, 0 = none */
        size_t ReadAuto1080File() {
            fs::FileHandle f;
            if (R_FAILED(fs::OpenFile(std::addressof(f), "sdmc:/config/switch-frame-tap/auto-1080p.txt", fs::OpenMode_Read))) { return 0; }
            ON_SCOPE_EXIT { fs::CloseFile(f); };
            s64 sz = 0;
            if (R_FAILED(fs::GetFileSize(std::addressof(sz), f)) || sz <= 0) { return 0; }
            const size_t n = std::min<size_t>(static_cast<size_t>(sz), sizeof(g_auto1080_txt));
            return R_SUCCEEDED(fs::ReadFile(f, 0, g_auto1080_txt, n)) ? n : 0;
        }

        bool Auto1080Wanted(u64 tid) { return auto1080::Wanted(g_auto1080_txt, ReadAuto1080File(), tid); }

        /* the running app's switch; true while it wants to be called often
         * (a game that is starting: switched before it asks for its mode, it
         * draws 1080p from its first frame) */
        bool Auto1080Step(u64 pid, u64 tid) {
            static constinit u64 s_pid = 0, s_start_ns = 0, s_try_ns = 0;
            static constinit bool s_wanted = false;
            static constinit auto1080::Switcher s_switch;
            const u64 now = armTicksToNs(armGetSystemTick());
            if (pid != s_pid) {
                s_pid = pid;
                s_start_ns = now;
                s_try_ns = 0;
                s_switch = {};
                s_wanted = tid != 0 && Auto1080Wanted(tid);
                if (s_wanted) { LogLine("auto 1080p: wanted for %016llx", static_cast<unsigned long long>(tid)); }
            }
            /* only for a stream: without a viewer it would cost battery for nothing */
            if (!s_wanted || s_switch.Done() || g_app_excluded.load(std::memory_order_relaxed) || !ViewerSessionActive()) { return false; }
            if (!g_salty_mapped) {
                if (s_try_ns != 0 && now - s_try_ns < UINT64_C(1000000000)) { return false; }
                s_try_ns = now;
                if (!MapSaltyShared()) { return false; }
            }
            if (s_switch.Step(auto1080::Find(shmemGetAddr(std::addressof(g_salty_shmem))), now, now - s_start_ns)) {
                LogLine("auto 1080p: %016llx put in docked mode, %llu ms after its start", static_cast<unsigned long long>(tid),
                        static_cast<unsigned long long>((now - s_start_ns) / 1000000));
            }
            return now - s_start_ns < UINT64_C(20000000000);
        }

        /* the docked GPU clock (applet_mitm_dockclk.hpp), twice a second.
         * apm:sys 7 GetCurrentPerformanceConfiguration */
        void DockClocksStep(u64 pid) {
            static constinit dockclk::Holder s_holder;
            static constinit Service s_sys = {};
            static constinit u64 s_pid = 0, s_start_ns = 0, s_next_ns = 0, s_try_ns = 0, s_file_ns = 0;
            static constinit bool s_on = true, s_failed = false, s_open = false;
            static constinit u32 s_said = 0;
            const u64 now = armTicksToNs(armGetSystemTick());
            if (s_failed || now < s_next_ns) { return; }
            s_next_ns = now + UINT64_C(500000000);
            if (pid != s_pid) { s_pid = pid; s_start_ns = now; }

            bool docked = false;
            if (pid != 0 && ViewerSessionActive() && !g_app_excluded.load(std::memory_order_relaxed)) {
                /* mode picked by hand in ReverseNX-RT: nobody asked SaltyNX yet
                 * (not while a game starts: its port serves one at a time) */
                if (!g_salty_mapped && now - s_start_ns > UINT64_C(15000000000) && now - s_try_ns > UINT64_C(5000000000)) {
                    s_try_ns = now;
                    static_cast<void>(MapSaltyShared());
                }
                if (g_salty_mapped) {
                    const volatile auto1080::Block *b = auto1080::Find(shmemGetAddr(std::addressof(g_salty_shmem)));
                    docked = b != nullptr && b->def == 0 && b->docked == 1;
                }
            }
            g_docked_mode_pid.store(docked ? pid : 0, std::memory_order_relaxed);
            if (docked && now - s_file_ns >= UINT64_C(2000000000)) {   /* the overlay's switch, on unless it says 0 */
                s_file_ns = now;
                char v[8];
                s_on = !(armfile::IniValue(g_auto1080_txt, ReadAuto1080File(), "clocks", v, sizeof(v)) && std::strcmp(v, "0") == 0);
            }
            const bool want = docked && s_on;
            if (!want && !s_holder.Held()) { return; }

            if (!s_open) {
                SmUse sm_clk;
                ::Result rc = smGetService(std::addressof(s_sys), "apm:sys");
                if (R_SUCCEEDED(rc)) { rc = ::psmInitialize(); }
                if (R_FAILED(rc)) { LogLine("dock clock: apm:sys or psm unavailable, rc=0x%x", rc); s_failed = true; return; }
                s_open = true;
            }
            u32 cfg = 0, gpu = 0;
            PsmChargerType charger = PsmChargerType_Unconnected;
            static_cast<void>(serviceDispatchOut(std::addressof(s_sys), 7, cfg));
            static_cast<void>(::psmGetChargerType(std::addressof(charger)));
            static_cast<void>(ClockRateOf(PcvModule_GPU, std::addressof(gpu)));
            const u32 hz = s_holder.Step(want, charger != PsmChargerType_Unconnected, gpu, dockclk::ConfigGpuHz(cfg), now);
            if (hz == 0) { return; }
            const u32 rc = ClockRateSet(PcvModule_GPU, hz);
            if (s_said++ < 40) {
                u32 after = 0, cpu = 0, mem = 0;
                static_cast<void>(ClockRateOf(PcvModule_GPU, std::addressof(after)));
                static_cast<void>(ClockRateOf(PcvModule_CPU, std::addressof(cpu)));
                static_cast<void>(ClockRateOf(PcvModule_EMC, std::addressof(mem)));
                LogLine("dock clock: GPU %u -> %u MHz (rc=0x%x, now %u); %s, charger %u, configuration %08x, CPU %u, memory %u MHz", gpu / 1000000, hz / 1000000, rc,
                        after / 1000000, want ? "the game is in docked mode" : "given back", static_cast<u32>(charger), cfg, cpu / 1000000, mem / 1000000);
            }
        }

        /* the system applet in front (applet_mitm_front.hpp), for its sound */
        void FrontAppletLook() {
            static constinit u64 s_pids[128] = {};
            static constinit front::Tracker s_tracker;
            s32 n = 0;
            if (R_FAILED(::svcGetProcessList(std::addressof(n), s_pids, util::size(s_pids)))) { return; }
            n = std::min<s32>(n, util::size(s_pids));
            const u64 pid = s_tracker.Look(s_pids, static_cast<size_t>(n), [](u64 p) {
                u64 tid = 0;
                return R_SUCCEEDED(::pminfoGetProgramId(std::addressof(tid), p)) ? tid : UINT64_C(0);
            });
            g_front_applet_pid.store(pid, std::memory_order_relaxed);
        }

        void AppWatchThread(void *) {
            u64 last = ~UINT64_C(0);
            const bool info_ok = [] { SmUse sm_pm; return R_SUCCEEDED(::pminfoInitialize()); }();
            for (;;) {
                os::ProcessId pid{};
                const u64 now = R_SUCCEEDED(::ams::pm::dmnt::GetApplicationProcessId(std::addressof(pid))) ? pid.value : 0;
                g_app_pid.store(now, std::memory_order_relaxed);
                if (now != last) {
                    /* v0.1.1b: which program it is, and whether it is excluded */
                    u64 tid = 0;
                    if (now != 0 && info_ok && R_FAILED(::pminfoGetProgramId(&tid, now))) { tid = 0; }
                    g_app_tid.store(tid, std::memory_order_relaxed);
                    g_app_excluded.store(tid != 0 && IsExcluded(tid), std::memory_order_relaxed);
                    /* v0.7.16: a new game has its own 5 s before it counts as not
                     * presenting (LongNotPresenting) - the launcher's last present
                     * made Mario 3D All-Stars' games look gone at once */
                    if (now != 0) { g_app_present_tick.store(armGetSystemTick(), std::memory_order_relaxed); }
                    LogLine("app watch: application pid %llu, program %016llx%s", static_cast<unsigned long long>(now),
                            static_cast<unsigned long long>(tid), g_app_excluded.load() ? " (EXCLUDED)" : "");
                    const bool app_left = now == 0 && last != 0 && last != ~UINT64_C(0);
                    last = now;
                    LogProcessMemory(now);
                    if (app_left) { LogAppLeftovers(); }
                }
                if (static constinit u64 s_look_ns = 0; info_ok && armTicksToNs(armGetSystemTick()) - s_look_ns >= UINT64_C(95000000)) {
                    s_look_ns = armTicksToNs(armGetSystemTick());
                    FrontAppletLook();
                }
                const bool soon = Auto1080Step(now, g_app_tid.load(std::memory_order_relaxed));
                DockClocksStep(now);
                os::SleepThread(TimeSpan::FromMilliSeconds(soon ? 5 : 100));
            }
        }
    }

    void StartAppWatch() {
        if (g_pmdmnt_rc != 0) { LogLine("app watch: pm:dmnt unavailable - homebrew applications need an application-range program id"); return; }
        SFT_ABORT_UNLESS(os::CreateThread(std::addressof(g_app_watch_thread), AppWatchThread, nullptr,
                                        g_app_watch_stack, sizeof(g_app_watch_stack),
                                        ThreadBasePriority()));
        os::SetThreadNamePointer(std::addressof(g_app_watch_thread), "applet-mitm.AppWatch");
        os::StartThread(std::addressof(g_app_watch_thread));
        NoteThread(std::addressof(g_app_watch_thread));
    }

    Result ForwardGetDisplayService(::Service *fwd, u32 cmd, u32 mode, const sm::MitmProcessInfo &ci, sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> &out) {
        g_stats.getdisp.fetch_add(1);
        LogMark("GetDisplayService:enter");
        LogLine("   program=%016llx cmd %u mode=%u%s", static_cast<unsigned long long>(ci.program_id.value), cmd, mode,
                cmd == 2 ? " (vi:m - a homebrew application)" : "");
        if (cmd == 2) { g_vim_program.store(ci.program_id.value, std::memory_order_relaxed); }

        ::Service disp_svc = {};
        const Result rc = serviceDispatchIn(fwd, cmd, mode,
            .out_num_objects = 1,
            .out_objects     = std::addressof(disp_svc),
        );
        if (R_FAILED(rc)) {
            LogLine("   fwd FAILED rc=0x%x", rc.GetValue());
            R_RETURN(rc);
        }
        WrapDisplayService(disp_svc, ci, out);
        LogMark("GetDisplayService:done");
        R_SUCCEED();
    }

    void WrapDisplayService(::Service disp_svc, const sm::MitmProcessInfo &ci, sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> &out) {
        auto shared_srv = MakeForwardService(disp_svc);
        const sf::cmif::DomainObjectId target_object_id{ serviceGetObjectId(std::addressof(disp_svc)) };

        /* tier4 libstratosphere patch: give the wrapper's session a forward
         * service so undeclared commands auto-forward on this NON-domain
         * session. */
        ::ams::sf::impl::g_tier4_pending_mitm_forward = shared_srv;
        out.SetValue(sf::CreateSharedObjectEmplaced<IViDisplaySvcMitm, ViDisplaySvcMitm>(std::shared_ptr<::Service>(shared_srv), ci), target_object_id);
    }

    /* msg: the client's request, copied from TLS before any IPC of ours */
    Result ForwardProxyNameExchange(::Service *fwd, u32 cmd, const u8 *msg, const sm::MitmProcessInfo &ci, sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> &out, u32 plain_cmd) {
        g_stats.getdisp.fetch_add(1);
        LogMark("GetDisplayServiceWithProxyNameExchange:enter");

        const HipcParsedRequest req = hipcParseRequest(const_cast<u8 *>(msg));
        const uintptr_t words = reinterpret_cast<uintptr_t>(req.data.data_words);
        const uintptr_t raw   = (words + 0xF) & ~static_cast<uintptr_t>(0xF);
        const size_t total    = static_cast<size_t>(req.meta.num_data_words) * 4;
        const CmifInHeader *hdr = reinterpret_cast<const CmifInHeader *>(raw);
        /* the client sized its data words as header + 0x10 alignment slack +
         * arguments (libnx cmifMakeRequest); what follows the header, less the
         * slack actually used, is the arguments with their zero padding */
        size_t args = 0;
        const bool sane = total >= sizeof(CmifInHeader) + (raw - words) && raw + sizeof(CmifInHeader) <= reinterpret_cast<uintptr_t>(msg) + 0x100
                       && hdr->magic == CMIF_IN_HEADER_MAGIC && hdr->command_id == cmd;
        if (sane) {
            args = total - (raw - words) - sizeof(CmifInHeader);
            if (args > 0x40) { args = 0x40; }
        }
        const u8 *a = reinterpret_cast<const u8 *>(raw + sizeof(CmifInHeader));
        LogLine("   program=%016llx cmd %u (ProxyNameExchange): %zu argument byte(s)%s; data words %u, pid %s",
                static_cast<unsigned long long>(ci.program_id.value), cmd, args, sane ? "" : " (UNPARSED)",
                req.meta.num_data_words, req.meta.send_pid ? "sent" : "none");
        if (sane && args != 0) {
            char hex[3 * 0x40 + 1] = {};
            for (size_t i = 0; i < args; ++i) { std::snprintf(hex + 3 * i, 4, "%02x ", a[i]); }
            LogLine("   args: %s", hex);
        }
        if (!sane) {
            /* could not read the request: let the real service answer it as
             * before (unwrapped), rather than guess its arguments */
            LogLine("   not wrapping: forwarding untouched is no longer possible here - using GetDisplayService instead");
        }

        ::Service disp_svc = {};
        ::Result rc = 0;
        if (sane) {
            SfDispatchParams disp = {};
            disp.out_num_objects = 1;
            disp.out_objects     = std::addressof(disp_svc);
            rc = serviceDispatchImpl(fwd, cmd, a, static_cast<u32>(args), nullptr, 0, disp);
        } else {
            /* the plain GetDisplayService of the same root: 0 on vi:u, 1 on vi:s, 2 on vi:m */
            const u32 policy = cmd == 3 ? 1 : 0;
            rc = serviceDispatchIn(fwd, plain_cmd, policy,
                                   .out_num_objects = 1, .out_objects = std::addressof(disp_svc));
        }
        if (R_FAILED(rc)) {
            LogLine("   fwd FAILED rc=0x%x", rc);
            R_RETURN(::ams::Result(rc));
        }
        WrapDisplayService(disp_svc, ci, out);
        LogMark("GetDisplayServiceWithProxyNameExchange:done");
        R_SUCCEED();
    }

    Result ViRootMitm::GetDisplayService(sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> out, u32 mode) {
        R_RETURN(ForwardGetDisplayService(m_forward_service.get(), 0, mode, m_client_info, out));
    }

    void ViRootMitm::Wrap(::Service disp_svc, sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> &out) {
        WrapDisplayService(disp_svc, m_client_info, out);
    }

    Result ViRootMitm::GetDisplayServiceWithProxyNameExchange(sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> out) {
        /* FIRST, before any IPC of ours (logging included) reuses the TLS
         * message buffer: copy the game's request as it arrived. */
        alignas(0x10) u8 msg[0x100];
        std::memcpy(msg, armGetTls(), sizeof(msg));
        R_RETURN(ForwardProxyNameExchange(m_forward_service.get(), 1, msg, m_client_info, out, 0));
    }

    Result ViManagerRootMitm::GetDisplayService(sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> out, u32 mode) {
        R_RETURN(ForwardGetDisplayService(m_forward_service.get(), 2, mode, m_client_info, out));
    }

    Result ViManagerRootMitm::GetDisplayServiceWithProxyNameExchange(sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> out) {
        alignas(0x10) u8 msg[0x100];
        std::memcpy(msg, armGetTls(), sizeof(msg));
        R_RETURN(ForwardProxyNameExchange(m_forward_service.get(), 3, msg, m_client_info, out, 2));
    }

    Result ViSystemRootMitm::GetDisplayService(sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> out, u32 mode) {
        R_RETURN(ForwardGetDisplayService(m_forward_service.get(), 1, mode, m_client_info, out));
    }

    Result ViSystemRootMitm::GetDisplayServiceWithProxyNameExchange(sf::Out<sf::SharedPointer<IViDisplaySvcMitm>> out) {
        alignas(0x10) u8 msg[0x100];
        std::memcpy(msg, armGetTls(), sizeof(msg));
        R_RETURN(ForwardProxyNameExchange(m_forward_service.get(), 3, msg, m_client_info, out, 1));
    }

}
