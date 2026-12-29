#include "dock_audio_mix.hpp"
#include "applet_mitm_am.hpp"
#include "applet_mitm_audio.hpp"
#include "audio_downmix.hpp"
#include "applet_mitm_sm.hpp"
#include "applet_mitm_log.hpp"
#include "applet_mitm_service.hpp"
#include "applet_mitm_nv.hpp"
#include "applet_mitm_donor.hpp"
#include "applet_mitm_overlay.hpp"
#include "stream_volume.hpp"

namespace ams::mitm::applet {

    constinit std::atomic<bool> g_audio_enabled{false};
    constinit std::atomic<bool> g_audio_active{false};
    constinit std::atomic<u32> g_stream_volume{100};
    constinit std::atomic<u32>  g_audio_state{0};

    namespace {

        /* grc:d replies 2212-0500 to a transfer when the continuous recorder
         * has not been started. grcdBegin may run only ONCE per boot - a second
         * call asserts inside grc - so, as SysDVR does, it is called only after
         * that reply, and at most once from this process. */
        constexpr u32 GrcdNotInitialized = 0x3E8D4;
        constinit bool g_begin_called = false;

        /* one reader, one taker: a single-producer single-consumer byte ring */
        constexpr size_t RingSize = AudioRingBytes;   /* ~340 ms of 48 kHz stereo s16 */
        constinit std::atomic<u8 *> g_ring{nullptr};   /* while a stream runs */
        constinit std::atomic<u32> g_ring_users{0};    /* Push inside it */
        constinit std::atomic<size_t> g_head{0};      /* written by the reader */
        constinit std::atomic<size_t> g_tail{0};      /* written by the taker */

        constexpr size_t ChunkSize = 0x1000;          /* what the official software asks for */
        alignas(0x1000) constinit u8 g_chunk[ChunkSize];

        alignas(os::ThreadStackAlignment) constinit u8 g_audio_stack[8_KB];   /* v0.7.13: 16, 3 used */
        constinit os::ThreadType g_audio_thread;

        /* v0.7.17: two producers now (grc:d, the final output recorder), one at a time */
        constinit std::atomic_flag g_push_lock = ATOMIC_FLAG_INIT;
        constinit std::atomic<u64> g_grc_data_ns{0};      /* grc:d's last sound */
        constinit std::atomic<bool> g_rec_running{false};  /* the recorder below feeds the ring */
        constinit std::atomic<u64> g_rec_sound_ns{0};     /* v0.7.17: the recorder's last non-silent buffer */
        constinit std::atomic<u64> g_audout_ns{0};        /* v0.7.17: audout PCM last went into the ring */
        constinit std::atomic<bool> g_home_running{false}; /* v0.7.22: the HOME menu's recorder has the ring */

        // The consumer also takes this lock: concurrent sources can add to
        // already queued PCM, so copying it must be mutually exclusive.
        struct RingLock {
            RingLock(){while(g_push_lock.test_and_set(std::memory_order_acquire))os::SleepThread(TimeSpan::FromMicroSeconds(50));}
            ~RingLock(){g_push_lock.clear(std::memory_order_release);}
        };
        u64 g_mix_anchor_ns=0;
        size_t g_mix_anchor_pos=0;
        u64 g_mix_generation=1;
        bool g_last_was_audout=false; // all four fields under RingLock

        void Push(const u8 *p, size_t n) {
            while (g_push_lock.test_and_set(std::memory_order_acquire)) { os::SleepThread(TimeSpan::FromMicroSeconds(50)); }
            ON_SCOPE_EXIT { g_push_lock.clear(std::memory_order_release); };
            g_ring_users.fetch_add(1);
            ON_SCOPE_EXIT { g_ring_users.fetch_sub(1); };
            u8 *const ring = g_ring.load();
            if (ring == nullptr) { return; }
            size_t head = g_head.load(std::memory_order_relaxed);
            const size_t tail = g_tail.load(std::memory_order_acquire);
            if (n > RingSize - 4) { return; }
            /* full: this chunk would overwrite unread sound - drop it, the
             * stream thread is behind (or not taking) */
            if (head - tail + n > RingSize) { return; }
            for (size_t i = 0; i < n; ) {
                const size_t at = (head + i) % RingSize;
                const size_t k = (RingSize - at) < (n - i) ? (RingSize - at) : (n - i);
                std::memcpy(ring + at, p + i, k);
                i += k;
            }
            g_head.store(head + n, std::memory_order_release);
            g_last_was_audout=false;
        }

        void MixPush(const u8 *pcm,size_t bytes,size_t &cursor) {
            RingLock lock;
            g_ring_users.fetch_add(1);
            ON_SCOPE_EXIT{g_ring_users.fetch_sub(1);};
            u8 *ring=g_ring.load();
            if(!ring)return;
            size_t head=g_head.load(std::memory_order_relaxed);
            sft::mix::Mix(ring,RingSize,g_tail.load(std::memory_order_relaxed),head,cursor,pcm,bytes);
            g_head.store(head,std::memory_order_release);
        }

        ::Result Transfer(::Service *srv, u32 *size) {
            struct { u32 num_frames; u32 data_size; u64 start_timestamp; } out = {};
            const u32 stream = 1;   /* GrcStream_Audio */
            const ::Result rc = serviceDispatchInOut(srv, 2, stream, out,
                .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
                .buffers = { { g_chunk, ChunkSize } },
            );
            *size = R_SUCCEEDED(rc) ? out.data_size : 0;
            return rc;
        }

        void AudioThread(void *) {
            ::Service srv = {};
            bool open = false;
            u32 errors = 0;
            for (;;) {
                if (!g_audio_enabled.load(std::memory_order_relaxed)) {
                    os::SleepThread(TimeSpan::FromMilliSeconds(300));
                    continue;
                }
                /* v0.7.20 (#57, #67): grc:d is begun only once a viewer has
                 * connected this boot. Begin starts grc's remote recorder
                 * (its IpcRemoteVideoServer), which then works through every
                 * game; players with no viewer saw stutters that went away
                 * with the module off. There is no end, so once begun it is
                 * read as before. */
                if (!g_begin_called) {
                    const u32 st = g_live_state.load(std::memory_order_relaxed);
                    if (st != LiveState_WaitGame && st != LiveState_Streaming) {
                        os::SleepThread(TimeSpan::FromMilliSeconds(300));
                        continue;
                    }
                }
                if (!open) {
                    SmUse sm_grc;
                    const ::Result rc = smGetService(&srv, "grc:d");
                    if (R_FAILED(rc)) {
                        g_audio_state.store(2, std::memory_order_relaxed);
                        LogLine("audio: grc:d unavailable rc=0x%x - no game audio", rc);
                        os::SleepThread(TimeSpan::FromSeconds(10));
                        continue;
                    }
                    open = true;
                    LogLine("audio: grc:d open");
                }
                u32 n = 0;
                ::Result rc = Transfer(&srv, &n);    /* blocks until the recorder has sound */
                if (rc == GrcdNotInitialized) {
                    if (g_begin_called) { os::SleepThread(TimeSpan::FromSeconds(1)); continue; }
                    g_begin_called = true;
                    rc = serviceDispatch(&srv, 1);    /* Begin: once per boot, never twice */
                    LogLine("audio: grc:d Begin rc=0x%x", rc);
                    if (R_FAILED(rc)) {
                        g_audio_state.store(3, std::memory_order_relaxed);
                        LogLine("audio: the recorder would not start - no game audio this boot");
                        for (;;) { os::SleepThread(TimeSpan::FromSeconds(3600)); }
                    }
                    continue;
                }
                if (R_FAILED(rc)) {
                    /* the game went away, or its recording is disabled */
                    if (++errors <= 5 || errors % 100 == 0) { LogLine("audio: transfer rc=0x%x (%u)", rc, errors); }
                    os::SleepThread(TimeSpan::FromMilliSeconds(200));
                    continue;
                }
                g_begin_called = true;   /* begun - here or earlier this boot - so it is drained from now on */
                if (g_audio_state.load(std::memory_order_relaxed) != 1) {
                    g_audio_state.store(1, std::memory_order_relaxed);
                    LogLine("audio: game audio flowing (%u B chunks)", n);
                }
                /* read continuously (so a stream starts with current sound);
                 * keep it only while a stream runs */
                if (n != 0) { g_grc_data_ns.store(armTicksToNs(armGetSystemTick()), std::memory_order_relaxed); }
                if (g_audio_active.load(std::memory_order_relaxed) && n != 0 && !g_rec_running.load(std::memory_order_relaxed) && !g_home_running.load(std::memory_order_relaxed)) { Push(g_chunk, n & ~3u); }
            }
        }

        /* ---- v0.7.17: sound for homebrew ----------------------------------
         * grc:d records a game only once it set up recording itself (nn::oe;
         * libnx's appletInitializeGamePlayRecording, which homebrew does not
         * call): for gen1recomp, PokeMMO, Paperboat, Dusklight its transfer
         * blocks forever. The final output recorder (audrec:u) carries the
         * application mix whatever the game set up - sound2/v0.7.2 found it
         * recording games at 48 kHz stereo s16 in real time (only a game
         * that blocks recording, Smash, was silent in it; the HOME menu is
         * exact zeros). So: a game runs and grc:d has had nothing for 3 s -
         * record its mix here instead, until grc:d has sound again or the
         * game goes. The layout is sound2's, which worked. */
        constexpr size_t RecCount = 4;
        constexpr size_t RecSize  = 0x1000;   /* 1024 frames, ~21 ms - grc:d's chunk */
        alignas(0x1000) constinit u8 g_rec_bufs[RecCount][RecSize];

        /* nn::audio::FinalOutputRecorderBuffer */
        struct RecBuffer {
            u64 released_ns;
            u64 next_buffer_ptr;
            u64 sample_buffer_ptr;
            u64 sample_buffer_capacity;
            u64 data_size;
            u64 data_offset;
        };
        constinit RecBuffer g_recbuf[RecCount] = {};

        alignas(os::ThreadStackAlignment) constinit u8 g_rec_stack[8_KB];   /* a multiple of 4 KB - os::CreateThread aborts on 6 KB (the boot loop of the first build) */
        constinit os::ThreadType g_rec_thread;

        /* v0.7.22: the HOME menu's recorder (HomeThread) has buffers of its own */
        alignas(0x1000) constinit u8 g_home_bufs[RecCount][RecSize];
        constinit RecBuffer g_home_recbuf[RecCount] = {};
        alignas(os::ThreadStackAlignment) constinit u8 g_home_stack[8_KB];
        constinit os::ThreadType g_home_thread;

        /* one recorder's buffers: the PCM and the descriptors handed to audrec */
        struct RecSet {
            RecBuffer *desc;
            u8 (*pcm)[RecSize];
        };
        constexpr RecSet GameRec = { g_recbuf, g_rec_bufs };
        constexpr RecSet HomeRec = { g_home_recbuf, g_home_bufs };

        ::Result RecAppend(::Service *srv, const RecSet &set, size_t i) {
            set.desc[i] = {};
            set.desc[i].sample_buffer_ptr = reinterpret_cast<u64>(set.pcm[i]);
            set.desc[i].sample_buffer_capacity = RecSize;
            set.desc[i].data_size = RecSize;
            const u64 client = reinterpret_cast<u64>(std::addressof(set.desc[i]));
            return serviceDispatchIn(srv, 8, client,
                .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_In },
                .buffers = { { std::addressof(set.desc[i]), sizeof(RecBuffer) } },
            );
        }

        /* hands each buffer the recorder has released to f(pcm, bytes), then
         * gives it back; false if the recorder failed */
        template<typename F>
        bool RecRelease(::Service *srv, const RecSet &set, F f) {
            u64 ptrs[RecCount] = {};
            struct { u32 count; u32 pad; u64 released; } out = {};
            const ::Result rc = serviceDispatchOut(srv, 9, out,
                .buffer_attrs = { SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out },
                .buffers = { { ptrs, sizeof(ptrs) } },
            );
            if (R_FAILED(rc)) { LogLine("audio: recorder buffers rc=0x%x - stopping it", rc); return false; }
            for (u32 k = 0; k < out.count && k < RecCount; ++k) {
                size_t i = RecCount;
                for (size_t j = 0; j < RecCount; ++j) { if (ptrs[k] == reinterpret_cast<u64>(std::addressof(set.desc[j]))) { i = j; } }
                if (i == RecCount) { continue; }
                const u64 d = set.desc[i].data_size;
                f(set.pcm[i], (d != 0 && d <= RecSize) ? static_cast<size_t>(d) : RecSize);
                static_cast<void>(RecAppend(srv, set, i));
            }
            return true;
        }

        u32 Peak(const u8 *pcm, size_t n) {
            const s16 *smp = reinterpret_cast<const s16 *>(pcm);
            u32 peak = 0;
            for (size_t q = 0; q < n / 2; ++q) { const u32 a = static_cast<u32>(smp[q] < 0 ? -static_cast<s32>(smp[q]) : smp[q]); if (a > peak) { peak = a; } }
            return peak;
        }

        /* aruid 0: the application's mix; a process id: that applet's (v0.7.22) */
        bool RecOpen(::Service *srv, ::Event *ev, const RecSet &set, u64 aruid) {
            ::Service mgr = {};
            ::Result rc = 0;
            {
                SmUse sm;
                rc = smGetService(&mgr, "audrec:u");
            }
            if (R_FAILED(rc)) { LogLine("audio: audrec:u unavailable rc=0x%x - no recorder sound", rc); return false; }
            const struct { u32 sample_rate; u32 channel_count; u64 aruid; } in = { 48000, 2, aruid };
            struct { u32 sample_rate; u32 channel_count; u32 sample_format; u32 state; } out = {};
            rc = serviceDispatchInOut(&mgr, 0, in, out,
                .in_num_handles = 1,
                .in_handles = { CUR_PROCESS_HANDLE },
                .out_num_objects = 1,
                .out_objects = srv,
            );
            serviceClose(&mgr);
            if (R_FAILED(rc)) { LogLine("audio: the final output recorder (aruid %llu) did not open rc=0x%x", static_cast<unsigned long long>(aruid), rc); return false; }
            LogLine("audio: final output recorder (aruid %llu): %u Hz, %u channels, format %u", static_cast<unsigned long long>(aruid), out.sample_rate, out.channel_count, out.sample_format);
            if (out.sample_rate != 48000 || out.channel_count != 2) {
                LogLine("audio: the final output recorder gives %u Hz, %u channels, format %u - not the stream's 48 kHz stereo s16", out.sample_rate, out.channel_count, out.sample_format);
                serviceClose(srv);
                return false;
            }
            Handle h = INVALID_HANDLE;
            rc = serviceDispatch(srv, 4, .out_handle_attrs = { SfOutHandleAttr_HipcCopy }, .out_handles = &h);
            if (R_FAILED(rc)) { LogLine("audio: recorder event rc=0x%x", rc); serviceClose(srv); return false; }
            eventLoadRemote(ev, h, true);
            for (size_t i = 0; i < RecCount; ++i) { static_cast<void>(RecAppend(srv, set, i)); }
            rc = serviceDispatch(srv, 1);
            if (R_FAILED(rc)) { LogLine("audio: recorder start rc=0x%x", rc); eventClose(ev); serviceClose(srv); return false; }
            return true;
        }

        /* a volume in thousandths: no %f here (no newlib heap - sound1 stopped the console) */
        int Milli(float v) { return static_cast<int>(v * 1000.0f + (v < 0 ? -0.5f : 0.5f)); }

        /* v0.7.17: the game's record volume (aud:a 8; 9 sets it - float, pad,
         * aruid, fade: sound2's layout 0). The recorder hears a process only
         * as loud as that; am sets it per game. PokeMMO stayed silent in the
         * recorder while three other homebrew were heard. */
        void RecVolume(u64 pid, const char *who = "the game's") {
            ::Service aud = {};
            ::Result rc = 0;
            {
                SmUse sm;
                rc = smGetService(&aud, "aud:a");
            }
            if (R_FAILED(rc)) { LogLine("audio: aud:a unavailable rc=0x%x", rc); return; }
            float rec = -1.0f, master = -1.0f;
            const ::Result r1 = serviceDispatchInOut(&aud, 8, pid, rec);
            const ::Result r2 = serviceDispatchInOut(&aud, 4, pid, master);
            LogLine("audio: %s record volume %d/1000 (rc=0x%x), master volume %d/1000 (rc=0x%x)", who, Milli(rec), r1, Milli(master), r2);
            if (R_SUCCEEDED(r1) && rec < 0.999f) {
                const struct { float vol; u32 pad; u64 aruid; u64 fade; } in = { 1.0f, 0, pid, 0 };
                const ::Result r3 = serviceDispatchIn(&aud, 9, in);
                float now = -1.0f;
                static_cast<void>(serviceDispatchInOut(&aud, 8, pid, now));
                LogLine("audio: record volume raised to full (rc=0x%x) - now %d/1000", r3, Milli(now));
            }
            serviceClose(&aud);
        }

        void RecClose(::Service *srv, ::Event *ev) {
            static_cast<void>(serviceDispatch(srv, 2));
            eventClose(ev);
            serviceClose(srv);
        }

        void RecThread(void *) {
            u64 app_seen = 0, app_since = 0, behind = 0;   /* behind: when it was last seen behind the HOME menu */
            u32 failures = 0;
            for (;;) {
                os::SleepThread(TimeSpan::FromMilliSeconds(500));
                const u64 app = g_app_pid.load(std::memory_order_relaxed);
                const u64 now = armTicksToNs(armGetSystemTick());
                if (app != app_seen) { app_seen = app; app_since = now; failures = 0; }
                if (!g_audio_enabled.load(std::memory_order_relaxed) || app == 0 || failures >= 3) { continue; }
                /* not while it is behind the HOME menu: am has its record volume at 0
                 * there. Homebrew that draws on was taken for one grc:d gives no
                 * sound, its volume was raised, and it played over the HOME menu in
                 * the stream (the HOME menu's recorder hears every loud process).
                 * Back in front, grc:d gets a second to have its sound again. */
                if (GameIsBackground(app)) { behind = now; continue; }
                if (behind != 0 && now - behind < UINT64_C(1000000000)) { continue; }
                /* grc:d has the game's sound (or it just started): nothing to do */
                const u64 grc = g_grc_data_ns.load(std::memory_order_relaxed);
                /* a homebrew (vi:m) after 3 s; anything else after 15 s - a
                 * retail game's recording starts with its first scene (Super
                 * Mario 3D All-Stars: 9 s after launch) */
                const bool hb = g_vim_program.load(std::memory_order_relaxed) == g_app_tid.load(std::memory_order_relaxed);
                const u64 wait = hb ? UINT64_C(3000000000) : UINT64_C(15000000000);
                if (now - app_since < wait || (grc != 0 && now - grc < wait)) { continue; }
                /* v0.7.16 review: homebrew only, and only while it draws. A retail
                 * game has grc:d - it is silent there only while suspended behind
                 * the HOME menu (the recorder opened then, recorded silence for a
                 * minute and set Mario Kart's record volume from 0 to full;
                 * logs/v0716-pr38test2) or when it blocks recording, which the
                 * recorder hears as silence too. */
                /* v0.7.20 (#20): a retail game too, but only while it streams -
                 * Super Mario Odyssey gave grc:d no sound on firmware 23.0.1
                 * even with the dvr-patches. Raising its record volume (below)
                 * is what makes a game that blocks recording audible here, as
                 * it did for PokeMMO; "only while it draws" keeps the
                 * suspended-game case above out. */
                if (g_app_tid.load(std::memory_order_relaxed) == 0) { continue; }
                if (!hb && !g_audio_active.load(std::memory_order_relaxed)) { continue; }
                {
                    const u64 lp = g_app_present_tick.load(std::memory_order_relaxed);
                    if (lp == 0 || now - armTicksToNs(lp) > UINT64_C(1000000000)) { continue; }
                }

                ::Service srv = {};
                ::Event ev = {};
                if (!RecOpen(&srv, &ev, GameRec, 0)) { ++failures; os::SleepThread(TimeSpan::FromSeconds(5)); continue; }
                LogLine("audio: grc:d has no sound for this game (pid %llu) - recording its mix through the final output recorder", static_cast<unsigned long long>(app));
                RecVolume(app);
                g_rec_running.store(true, std::memory_order_relaxed);
                g_audio_state.store(1, std::memory_order_relaxed);
                u64 bytes = 0;
                u32 peak = 0, windows = 0;
                bool was_behind = false;
                u64 win_t0 = armTicksToNs(armGetSystemTick());
                for (;;) {
                    if (g_app_pid.load(std::memory_order_relaxed) != app || !g_audio_enabled.load(std::memory_order_relaxed)) { break; }
                    const u64 g = g_grc_data_ns.load(std::memory_order_relaxed);
                    if (g != 0 && g > app_since && armTicksToNs(armGetSystemTick()) - g < UINT64_C(500000000)) { LogLine("audio: grc:d has sound again - the recorder stops"); break; }
                    /* am turns it down behind the HOME menu; in front again, up again */
                    if (const bool b = GameIsBackground(app); b != was_behind) {
                        was_behind = b;
                        if (!b) { RecVolume(app); }
                    }
                    if (R_FAILED(eventWait(&ev, 200000000))) { continue; }
                    const bool ok = RecRelease(&srv, GameRec, [&](const u8 *pcm, size_t n) {
                        if (windows < 6) { const u32 p = Peak(pcm, n); if (p > peak) { peak = p; } }
                        bytes += n;
                        {
                            const u64 *w = reinterpret_cast<const u64 *>(pcm);
                            for (size_t q = 0; q < n / 8; ++q) { if (w[q] != 0) { g_rec_sound_ns.store(armTicksToNs(armGetSystemTick()), std::memory_order_relaxed); break; } }
                        }
                        /* the game's audout PCM has the ring (the recorder hears nothing of it);
                         * v0.7.22: so has the HOME menu's recorder while the HOME menu streams */
                        const bool audout = armTicksToNs(armGetSystemTick()) - g_audout_ns.load(std::memory_order_relaxed) < UINT64_C(500000000);
                        if (g_audio_active.load(std::memory_order_relaxed) && !audout && !g_home_running.load(std::memory_order_relaxed)) { Push(pcm, n & ~static_cast<size_t>(3)); }
                    });
                    if (!ok) { ++failures; break; }
                    /* the first minute, every 10 s: is there any sound in it (a
                     * game that blocks recording is silent; a title screen may be too) */
                    if (windows < 6 && armTicksToNs(armGetSystemTick()) - win_t0 >= UINT64_C(10000000000)) {
                        ++windows;
                        LogLine("audio: recorder, %u0 s in: %llu KB so far, loudest sample %u of 32767%s", windows, static_cast<unsigned long long>(bytes >> 10), peak,
                                peak == 0 ? " (silence)" : "");
                        peak = 0;
                        win_t0 = armTicksToNs(armGetSystemTick());
                    }
                }
                g_rec_running.store(false, std::memory_order_relaxed);
                RecClose(&srv, &ev);
                LogLine("audio: final output recorder closed after %llu KB", static_cast<unsigned long long>(bytes >> 10));
            }
        }

        /* ---- v0.7.22: the HOME menu's sound ---------------------------------
         * The final output recorder records the mix of one applet resource
         * user. sound2 (logs/v0714-sound2) opened it for aruid 0 only - the
         * application - and found the HOME menu exact zeros. Opened with
         * qlaunch's process id as the aruid, it records stock HOME. SwitchU
         * replaces qlaunch's exefs with its daemon and plays music/SFX in the
         * Album takeover (100D): record that process instead when SwitchU's
         * menu is open. Same AudHome thread + HomeRec buffers either way - no
         * extra BSS. While g_ui_session_active, this recorder has the ring. */
        constexpr u64 QlaunchId = UINT64_C(0x0100000000001000);
        constexpr u64 AlbumId   = UINT64_C(0x010000000000100D);

        /* the Album and homebrew in its place stream as a game does, not
         * through the HOME menu's path - they were silent */
        bool AppletStreams() {
            const u64 front = g_front_applet_pid.load(std::memory_order_relaxed);
            return front != 0 && g_live_pid.load(std::memory_order_relaxed) == front;
        }

        /* an applet whose recorder failed: qlaunch's instead, until it closes */
        constinit u64 g_applet_no_rec = 0;

        bool HomeWanted() {
            // Stock HOME sets g_ui_session_active. SwitchU streams as Album/100D
            // (live game path) and never arms that flag — also record while its
            // menu is open or HOME audio stays silent on SwitchU.
            return g_audio_enabled.load(std::memory_order_relaxed) && g_audio_active.load(std::memory_order_relaxed) &&
                   (g_ui_session_active.load(std::memory_order_relaxed) || SwitchUOpen() || AppletStreams());
        }

        /* The system applet in front; then SwitchU's menu (100D) when it is
         * the HOME stand-in; else qlaunch. */
        bool ResolveHomePid(os::ProcessId *out, const char **out_who) {
            if (const u64 front = g_front_applet_pid.load(std::memory_order_relaxed); front != 0 && front != g_applet_no_rec) {
                out->value = front;
                *out_who = "a system applet";
                return true;
            }
            if (SwitchUOpen()) {
                if (R_SUCCEEDED(::ams::pm::dmnt::GetProcessId(out, ncm::ProgramId{AlbumId})) && out->value != 0) {
                    *out_who = "SwitchU's menu";
                    return true;
                }
            }
            if (R_SUCCEEDED(::ams::pm::dmnt::GetProcessId(out, ncm::ProgramId{QlaunchId})) && out->value != 0) {
                *out_who = "qlaunch";
                return true;
            }
            return false;
        }

        void HomeVolumes(u64 pid, const char *who) {
            ::Service aud = {};
            ::Result rc = 0;
            {
                SmUse sm;
                rc = smGetService(&aud, "aud:a");
            }
            if (R_FAILED(rc)) { return; }
            float rec = -1.0f, master = -1.0f;
            const ::Result r1 = serviceDispatchInOut(&aud, 8, pid, rec);
            const ::Result r2 = serviceDispatchInOut(&aud, 4, pid, master);
            serviceClose(&aud);
            LogLine("audio: %s record volume %d/1000 (rc=0x%x), master volume %d/1000 (rc=0x%x)",
                    who, Milli(rec), r1, Milli(master), r2);
        }

        /* the power menu and the quick settings make their own sounds: they are
         * overlayDisp's, and qlaunch's recorder stays silent for them even with
         * overlayDisp's record volume at full. So while one is up, a recorder of
         * its own: overlayDisp's process id, or aruid 0 (it once had a system
         * sound in it) - the other one after an opening without any sound */
        constinit bool g_menu_zero = false, g_menu_heard = false;
        constinit u32 g_menu_failures = 0;
        constexpr u64 MenuTailNs = UINT64_C(400000000);   /* its closing sound */

        void HomeThread(void *) {
            u32 failures = 0;
            bool skip_wait = false;
            for (;;) {
                if (!skip_wait) { os::SleepThread(TimeSpan::FromMilliSeconds(200)); }
                skip_wait = false;
                if (failures >= 3 || !HomeWanted()) { g_home_running.store(false, std::memory_order_relaxed); continue; }
                os::ProcessId pid{0};
                const char *who = "qlaunch";
                const bool menu_up = g_menu_failures < 4 && OverlayMenuOpen();
                const u64 od = menu_up ? OverlaySoundPid() : 0;
                const bool menu = od != 0;
                if (menu_up && !menu) { ++g_menu_failures; }   /* or the two recorders would take turns without a pause */
                if (menu) {
                    pid.value = g_menu_zero ? 0 : od;
                    who = g_menu_zero ? "the overlays' (as aruid 0)" : "the overlays'";
                } else if (!ResolveHomePid(std::addressof(pid), std::addressof(who))) {
                    if (++failures >= 3) { LogLine("audio: HOME/SwitchU process id not found - no HOME menu sound this boot"); }
                    os::SleepThread(TimeSpan::FromSeconds(5));
                    continue;
                }
                ::Service srv = {};
                ::Event ev = {};
                const bool applet = !menu && pid.value == g_front_applet_pid.load(std::memory_order_relaxed);
                if (menu) { RecVolume(od, "the overlays'"); }
                if (!RecOpen(&srv, &ev, HomeRec, pid.value)) {
                    if (menu) { ++g_menu_failures; g_menu_zero = !g_menu_zero; continue; }
                    if (applet) { g_applet_no_rec = pid.value; continue; }
                    if (++failures >= 3) { LogLine("audio: the HOME menu's recorder did not open 3 times - no HOME menu sound this boot"); }
                    os::SleepThread(TimeSpan::FromSeconds(5));
                    continue;
                }
                failures = 0;
                LogLine("audio: the HOME menu streams - recording %s mix (aruid %llu)",
                        who, static_cast<unsigned long long>(pid.value));
                if (applet) { RecVolume(pid.value, who); } else if (!menu) { HomeVolumes(pid.value, who); }
                g_home_running.store(true, std::memory_order_relaxed);
                u64 bytes = 0;
                u32 peak = 0, windows = 0, loud = 0;
                u64 win_t0 = armTicksToNs(armGetSystemTick());
                bool moved = false;   /* an applet opened or closed: record that one */
                const u64 opened = win_t0;
                u64 menu_seen = win_t0;
                bool any = false;
                while (HomeWanted()) {
                    if (menu) {
                        const u64 now = armTicksToNs(armGetSystemTick());
                        if (OverlayMenuOpen()) { menu_seen = now; }
                        else if (now - menu_seen > MenuTailNs) { moved = true; break; }
                    } else if (g_menu_failures < 4 && OverlayMenuOpen()) { moved = true; break; }
                    else if (const u64 front = g_front_applet_pid.load(std::memory_order_relaxed); applet ? front != pid.value : (front != 0 && front != pid.value && front != g_applet_no_rec)) { moved = true; break; }
                    if (R_FAILED(eventWait(&ev, 200000000))) { continue; }
                    const bool ok = RecRelease(&srv, HomeRec, [&](const u8 *pcm, size_t n) {
                        const u32 p = Peak(pcm, n);
                        if (p > peak) { peak = p; }
                        if (p != 0) { ++loud; any = true; }
                        bytes += n;
                        Push(pcm, n & ~static_cast<size_t>(3));
                    });
                    if (!ok) { if (menu) { ++g_menu_failures; } else if (applet) { g_applet_no_rec = pid.value; } else { ++failures; } break; }
                    /* the first minute, every 10 s: is there any sound in it - the
                     * one thing this recorder is not yet known to give on every firmware */
                    if (windows < 6 && armTicksToNs(armGetSystemTick()) - win_t0 >= UINT64_C(10000000000)) {
                        ++windows;
                        LogLine("audio: HOME menu recorder (%s), %u0 s in: %llu KB so far, loudest sample %u of 32767, %u buffers with sound%s",
                                who, windows, static_cast<unsigned long long>(bytes >> 10), peak, loud, peak == 0 ? " (silence)" : "");
                        peak = 0;
                        loud = 0;
                        win_t0 = armTicksToNs(armGetSystemTick());
                    }
                }
                /* moving on: the ring stays the HOME side's, no game sound in between */
                if (!moved) { g_home_running.store(false, std::memory_order_relaxed); }
                RecClose(&srv, &ev);
                LogLine("audio: the HOME menu's recorder (%s) closed after %llu KB, loudest sample since the last report %u%s", who, static_cast<unsigned long long>(bytes >> 10), peak,
                        moved ? (menu ? " - the overlay closed" : " - an applet or an overlay's menu is in front") : "");
                if (menu) {
                    g_menu_heard = g_menu_heard || any;
                    if (!g_menu_heard && armTicksToNs(armGetSystemTick()) - opened > UINT64_C(1500000000)) {
                        g_menu_zero = !g_menu_zero;
                        LogLine("audio: no sound from the overlays' menu this way - %s the next time", g_menu_zero ? "aruid 0" : "its process id");
                    }
                }
                skip_wait = moved;
            }
        }

    }

    void StartAudio() {
        /* v0.7.24 (#95): the sound threads run with the server threads, above
         * the file system's - at the base priority, a game loading assets kept
         * them off core 3 long enough for the final output recorder's four
         * 21 ms buffers to overflow (172-180 KB/s of the 187.5 a second in
         * the first minute on 23.5.0; the viewer ran dry about once a second).
         * Each wakes for one 4 KB copy every 21 ms and blocks otherwise. */
        SFT_ABORT_UNLESS(os::CreateThread(std::addressof(g_audio_thread), AudioThread, nullptr,
                                        g_audio_stack, sizeof(g_audio_stack),
                                        ServerThreadPriority));
        os::SetThreadNamePointer(std::addressof(g_audio_thread), "applet-mitm.Audio");
        os::StartThread(std::addressof(g_audio_thread));
        NoteThread(std::addressof(g_audio_thread));
        /* v0.7.17: the final output recorder, for games grc:d has no sound for */
        SFT_ABORT_UNLESS(os::CreateThread(std::addressof(g_rec_thread), RecThread, nullptr,
                                        g_rec_stack, sizeof(g_rec_stack),
                                        ServerThreadPriority));
        os::SetThreadNamePointer(std::addressof(g_rec_thread), "applet-mitm.AudRec");
        os::StartThread(std::addressof(g_rec_thread));
        NoteThread(std::addressof(g_rec_thread));
        /* v0.7.22: the HOME menu's recorder, while the HOME menu streams */
        SFT_ABORT_UNLESS(os::CreateThread(std::addressof(g_home_thread), HomeThread, nullptr,
                                        g_home_stack, sizeof(g_home_stack),
                                        ServerThreadPriority));
        os::SetThreadNamePointer(std::addressof(g_home_thread), "applet-mitm.AudHome");
        os::StartThread(std::addressof(g_home_thread));
        NoteThread(std::addressof(g_home_thread));
    }

    void AudioAttachRing(u8 *ring) {
        AudioFlush();
        g_ring.store(ring);
    }

    void AudioDetachRing() {
        g_ring.store(nullptr);
        while (g_ring_users.load() != 0) { os::SleepThread(TimeSpan::FromMilliSeconds(1)); }
    }

    size_t AudioTake(u8 *dst, size_t max) {
        RingLock lock;
        u8 *const ring = g_ring.load();
        if (ring == nullptr) { return 0; }
        const size_t head = g_head.load(std::memory_order_acquire);
        size_t tail = g_tail.load(std::memory_order_relaxed);
        size_t n = head - tail;
        if (n > max) { n = max; }
        n &= ~static_cast<size_t>(3);
        for (size_t i = 0; i < n; ) {
            const size_t at = (tail + i) % RingSize;
            const size_t k = (RingSize - at) < (n - i) ? (RingSize - at) : (n - i);
            std::memcpy(dst + i, ring + at, k);
            i += k;
        }
        g_tail.store(tail + n, std::memory_order_release);
        sft::volume::Apply(dst, n, g_stream_volume.load(std::memory_order_relaxed));   /* PR #121: 100% leaves it untouched */
        return n;
    }

    bool AudioOutWanted() {
        if (!g_audio_active.load(std::memory_order_relaxed) || g_home_running.load(std::memory_order_relaxed)) { return false; }
        const u64 now = armTicksToNs(armGetSystemTick());
        const u64 grc = g_grc_data_ns.load(std::memory_order_relaxed);
        if (grc != 0 && now - grc < UINT64_C(3000000000)) { return false; }
        const u64 rec = g_rec_sound_ns.load(std::memory_order_relaxed);
        if (rec != 0 && now - rec < UINT64_C(2000000000)) { return false; }
        return true;
    }

    void AudioOutBegin(size_t &cursor,u64 &generation,size_t packet_bytes) {
        RingLock lock;
        const u64 now=armTicksToNs(armGetSystemTick());
        const size_t tail=g_tail.load(std::memory_order_relaxed);
        if(!g_last_was_audout || !g_mix_anchor_ns) {
            ++g_mix_generation;g_last_was_audout=true;
            g_mix_anchor_ns=now;g_mix_anchor_pos=tail;
        }
        size_t clock=g_mix_anchor_pos+sft::mix::ClockBytes(now-g_mix_anchor_ns);
        // Reset a long idle epoch instead of queueing its entire silent gap.
        if(clock>tail && clock-tail>=RingSize-4){
            ++g_mix_generation;g_mix_anchor_ns=now;g_mix_anchor_pos=tail;clock=tail;
        }
        cursor=sft::mix::Begin(cursor,generation!=g_mix_generation,clock,packet_bytes);
        generation=g_mix_generation;
    }

    void AudioOutFeed(const u8 *pcm, size_t n, u32 channels,size_t &cursor) {
        static bool said = false;
        if (!said) { said = true; LogLine("audio: the game's own audout sound goes into the stream (%u channel(s)) - grc:d and the recorder have none", channels); }
        g_audout_ns.store(armTicksToNs(armGetSystemTick()), std::memory_order_relaxed);
        if (channels == 2) { MixPush(pcm, n & ~static_cast<size_t>(3),cursor); return; }
        if (channels == 0 || channels > 8) { return; }
        /* Preserve stereo directly; six-channel narration joins the first pair. */
        alignas(8) u8 st[1024];
        const size_t frame = static_cast<size_t>(channels) * 2;
        size_t o = 0;
        for (size_t i = 0; i + frame <= n; i += frame) {
            const u8 *f = pcm + i;
            sft::pcm::StereoFrame(f,channels,st+o);
            o += 4;
            if (o == sizeof(st)) { MixPush(st,o,cursor); o = 0; }
        }
        if (o != 0) { MixPush(st,o,cursor); }
    }

    void AudioFlush() {
        RingLock lock;
        ++g_mix_generation;g_mix_anchor_ns=0;
        g_tail.store(g_head.load(std::memory_order_acquire), std::memory_order_release);
    }

}
