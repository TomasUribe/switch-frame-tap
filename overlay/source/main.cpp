/*
 * Switch Frame Tap overlay (Tesla): turn the stream on and off, see what it
 * is doing, and switch the game between handheld and docked mode through
 * ReverseNX-RT (which needs SaltyNX).
 *
 *  - The stream: the applet-mitm sysmodule's "sftap" service
 *    (tier4/applet-mitm/source/applet_mitm_control.hpp).
 *  - The display mode: SaltyNX's shared memory, exactly as ReverseNX-RT's own
 *    overlay does it (github.com/masagrator/ReverseNX-RT, MIT): ask the
 *    "SaltySD" port for the handle (command 7), map 0x1000 bytes, find the
 *    block whose magic is "NXRT", and write its def/isDocked flags. SaltyNX
 *    applies them to the running game.
 *  - v0.7.2: sound in games that block recording, through dvr-patches
 *    (github.com/exelix11/dvr-patches, BSD-3): patches to `am` that let the
 *    console's recorder run for every game, so grc:d has their sound.
 *    v0.7.4: bundled, off; the toggle is common/sound_patch.hpp (shared with
 *    the manager). am reads its patches at boot: a change needs a restart.
 *  - v0.7.14: the beta features (HOME menu, overlays in the stream) - config.ini
 *    keys the sysmodule reads at boot, as the manager's rows; the status says
 *    what this boot runs (reserved3 bits 4 and 5), so a change shows
 *    "restart to apply" until it is.
 */
#define TESLA_INIT_IMPL
#include <tesla.hpp>
#include "../../tier4/applet-mitm/source/stream_volume.hpp"
#include <cstdio>
#include <cstring>
#include "../../common/sound_patch.hpp"
#include "../../common/config_ini.hpp"

namespace {

    /* ---- sftap ---------------------------------------------------------- */

    struct StreamStatus {
        u32 version, state, enabled, width, height, fps_x10, game_fps_x10, sessions;
        u32 shot_enabled, shots, shot_fails, reserved;     /* version 2 (M99) */
        u64 app_tid; u32 app_excluded, reserved3;          /* version 3 (v0.1.1b) */
    };
    static_assert(sizeof(StreamStatus) == 64);

    enum : u32 {
        LiveState_Starting = 0, LiveState_Off, LiveState_WaitViewer, LiveState_WaitGame,
        LiveState_Streaming, LiveState_Wedged, LiveState_NotArmed,
    };

    Service g_sftap;
    bool g_sftap_open = false;

    /* sm defers GetService for a name nobody registered - the overlay would
     * hang without the sysmodule. Registering the name ourselves fails when
     * it is already registered, which is the answer. */
    bool IsServiceRunning(const char *name) {
        Handle h;
        const SmServiceName sn = smEncodeName(name);
        if (R_FAILED(smRegisterService(&h, sn, false, 1))) { return true; }
        svcCloseHandle(h);
        smUnregisterService(sn);
        return false;
    }

    /* libtesla keeps no sm session open after start-up (Run Y: every sm call
     * from the GUI failed, so the toggle never reached the sysmodule): open
     * one for the lookup. Once connected the session to sftap stays open. */
    bool SftapConnect() {
        if (g_sftap_open) { return true; }
        tsl::hlp::doWithSmSession([] {
            if (IsServiceRunning("sftap")) {
                g_sftap_open = R_SUCCEEDED(smGetService(&g_sftap, "sftap"));
            }
        });
        return g_sftap_open;
    }

    bool SftapStatus(StreamStatus *st) {
        if (!SftapConnect()) { return false; }
        if (R_FAILED(serviceDispatchOut(&g_sftap, 0, *st))) {
            serviceClose(&g_sftap);
            g_sftap_open = false;
            return false;
        }
        return true;
    }

    /* v0.1.1b: the never-attach list - for apps that refuse to run under a
     * debugger (TiCo's protected builds) */
    Result SftapSetAppExcluded(u64 tid, bool excluded) {
        if (!SftapConnect()) { return MAKERESULT(Module_Libnx, LibnxError_NotFound); }
        const struct { u64 tid; u8 excluded; u8 pad[7]; } in = { tid, static_cast<u8>(excluded ? 1 : 0), {} };
        Result rc = serviceDispatchIn(&g_sftap, 3, in);
        if (R_FAILED(rc)) {
            /* the session is gone (the module restarted): once more on a new one */
            serviceClose(&g_sftap);
            g_sftap_open = false;
            if (SftapConnect()) { rc = serviceDispatchIn(&g_sftap, 3, in); }
        }
        return rc;
    }

    /* v0.7.18: the module reads config.ini again (sftap 2, as the app does after saving) */
    void SftapReload() {
        if (!SftapConnect()) { return; }
        serviceDispatch(&g_sftap, 2);
    }

    /* v0.7.12: screen off while streaming - now (sftap 4); config.ini keeps it */
    void SftapSetScreenOff(bool on) {
        if (!SftapConnect()) { return; }
        const u8 v = on ? 1 : 0;
        serviceDispatchIn(&g_sftap, 4, v);
    }

    /* v0.7.27: mute console while streaming - now (sftap 6); config.ini keeps it */
    void SftapSetMuteConsole(bool on) {
        if (!SftapConnect()) { return; }
        const u8 v = on ? 1 : 0;
        serviceDispatchIn(&g_sftap, 6, v);
    }

    void SftapSetEnabled(bool on) {
        if (!SftapConnect()) { return; }
        const u8 v = on ? 1 : 0;
        serviceDispatchIn(&g_sftap, 1, v);
    }

    /* ---- ReverseNX-RT, through SaltyNX ---------------------------------- */

    constexpr u32 NxrtMagic = 0x5452584E;   /* "NXRT" */

    struct RnxShared {
        u32 magic;
        bool isDocked;       /* forced mode, when def is false */
        bool def;            /* true: the game's own (system) mode */
        bool pluginActive;   /* the game asked for its mode through SaltyNX's hooks */
        u8 res;
        bool wasDDRused;
    } NX_PACKED;

    SharedMemory g_shmem;
    bool g_shmem_ok = false;
    u64 g_rnx_pid = 0;
    volatile RnxShared *g_rnx = nullptr;

    /* one old-style request on the SaltySD port (SaltyNX.h: SFCI magic,
     * u64 command id, zero payload, the pid sent along) */
    Result SaltyCall(Handle port, u32 cmd, u32 payload, Handle *out) {
        void *tls = armGetTls();
        CmifRequest req = cmifMakeRequest(tls, CmifRequestFormat{ .request_id = cmd, .data_size = payload, .send_pid = 1 });
        std::memset(req.data, 0, payload);
        Result rc = svcSendSyncRequest(port);
        if (R_FAILED(rc)) { return rc; }
        HipcResponse resp = hipcParseResponse(tls);
        const auto *hdr = reinterpret_cast<const CmifOutHeader *>((reinterpret_cast<uintptr_t>(resp.data_words) + 15) & ~uintptr_t(15));
        if (hdr->magic != CMIF_OUT_HEADER_MAGIC) { return MAKERESULT(Module_Libnx, LibnxError_InvalidCmifOutHeader); }
        if (hdr->result != 0) { return hdr->result; }
        if (out != nullptr) {
            if (resp.num_copy_handles > 0)      { *out = resp.copy_handles[0]; }
            else if (resp.num_move_handles > 0) { *out = resp.move_handles[0]; }
            else { return MAKERESULT(Module_Libnx, LibnxError_BadInput); }
        }
        return 0;
    }

    bool MapSaltyShared() {
        if (g_shmem_ok) { return true; }
        Handle port = INVALID_HANDLE;
        if (R_FAILED(svcConnectToNamedPort(&port, "SaltySD"))) { return false; }
        Handle sh = INVALID_HANDLE;
        const Result rc = SaltyCall(port, 7, 16, &sh);
        SaltyCall(port, 0, 24, nullptr);    /* Term: SaltySD answers 0xf601 and closes */
        svcCloseHandle(port);
        if (R_FAILED(rc)) { return false; }
        shmemLoadRemote(&g_shmem, sh, 0x1000, Perm_Rw);
        g_shmem_ok = R_SUCCEEDED(shmemMap(&g_shmem));
        return g_shmem_ok;
    }

    /* the game's block, found again whenever the game changes */
    volatile RnxShared *FindRnx(u64 pid) {
        if (!g_shmem_ok) { return nullptr; }
        if (pid == g_rnx_pid && g_rnx != nullptr && g_rnx->magic == NxrtMagic) { return g_rnx; }
        g_rnx = nullptr;
        g_rnx_pid = pid;
        const uintptr_t base = reinterpret_cast<uintptr_t>(shmemGetAddr(&g_shmem));
        for (uintptr_t off = 0; off + sizeof(RnxShared) <= 0x1000; off += 4) {
            if (*reinterpret_cast<volatile u32 *>(base + off) == NxrtMagic) {
                g_rnx = reinterpret_cast<volatile RnxShared *>(base + off);
                break;
            }
        }
        return g_rnx;
    }

    enum class Mode { Unavailable, Default, Handheld, Docked };

    std::string g_rnx_note;

    volatile RnxShared *CurrentRnx() {
        u64 pid = 0;
        if (R_FAILED(pmdmntGetApplicationProcessId(&pid))) { g_rnx_note = "No game running"; return nullptr; }
        if (!MapSaltyShared()) { g_rnx_note = "SaltyNX not found"; return nullptr; }
        volatile RnxShared *r = FindRnx(pid);
        if (r == nullptr) { g_rnx_note = "ReverseNX-RT not loaded in this game"; return nullptr; }
        if (!r->pluginActive) { g_rnx_note = "This game does not use ReverseNX-RT"; return nullptr; }
        g_rnx_note.clear();
        return r;
    }

    Mode CurrentMode() {
        volatile RnxShared *r = CurrentRnx();
        if (r == nullptr) { return Mode::Unavailable; }
        if (r->def) { return Mode::Default; }
        return r->isDocked ? Mode::Docked : Mode::Handheld;
    }

    void SetMode(Mode m) {
        volatile RnxShared *r = CurrentRnx();
        if (r == nullptr || m == Mode::Unavailable) { return; }
        if (m == Mode::Default) { r->def = true; return; }
        r->isDocked = (m == Mode::Docked);
        r->def = false;
    }

    /* ---- "1080p by itself": the sysmodule puts games in docked mode when
     * they start (tier4/applet-mitm/source/applet_mitm_auto1080.hpp). It reads
     * this file for every game that starts. */

    constexpr const char *Auto1080File = "sdmc:/config/switch-frame-tap/auto-1080p.txt";

    /* the running game's line: its program id, "" = no game */
    std::string Auto1080Key() {
        u64 pid = 0, tid = 0;
        if (R_FAILED(pmdmntGetApplicationProcessId(&pid)) || R_FAILED(pmdmntGetProgramId(&tid, pid))) { return ""; }
        char b[17];
        std::snprintf(b, sizeof(b), "%016lx", tid);
        return b;
    }

    std::string Auto1080Get(const char *key) {
        std::string v;
        tsl::hlp::doWithSDCardHandle([&] { if (!sftini::Get(key, &v, Auto1080File)) { v.clear(); } });
        return v;
    }

    bool Auto1080Set(const char *key, const char *value) {
        bool ok = false;
        tsl::hlp::doWithSDCardHandle([&] { ok = sftini::Set(key, value, Auto1080File); });
        return ok;
    }

    /* the running game follows at once, not from its next start */
    void Auto1080Now(const std::string &key) {
        if (key.empty()) { return; }
        const std::string v = Auto1080Get(key.c_str());
        const bool want = v == "1" || (v != "0" && Auto1080Get("all") == "1");
        const Mode m = CurrentMode();
        if (want && m != Mode::Docked) { SetMode(Mode::Docked); }
        if (!want && m == Mode::Docked) { SetMode(Mode::Default); }
    }

    const char *Auto1080Name(const std::string &v) { return v == "1" ? "Always 1080p" : v == "0" ? "Never" : "As above"; }

    /* ---- dvr-patches: sound in games that block recording --------------- */

    /* the shared logic (common/sound_patch.hpp); libtesla keeps no sdmc:
     * mounted, so each call gets it for its duration */
    using PatchState = sftsound::State;

    PatchState GetPatchState() {
        PatchState st = PatchState::Missing;
        tsl::hlp::doWithSDCardHandle([&] { st = sftsound::Get(); });
        return st;
    }

    bool SetPatch(bool on) {
        bool ok = false;
        tsl::hlp::doWithSDCardHandle([&] { ok = sftsound::Set(on); });
        return ok;
    }

    /* ---- the GUI -------------------------------------------------------- */

    std::string StatusText(bool have, const StreamStatus &st) {
        char b[96];
        if (!have) { return "Sysmodule not running"; }
        switch (st.state) {
            case LiveState_Starting:   return "Starting (waits for a game)";
            case LiveState_Off:        return "Off";
            case LiveState_WaitViewer: return (st.reserved3 & 1) ? "Waiting for a camera app" : (st.reserved3 & 2) ? "Waiting for the viewer (USB/network)" : "Waiting for the PC viewer";   /* v0.4 webcam, v0.7 network */
            case LiveState_WaitGame:   return "Waiting for a game";
            case LiveState_Streaming:
                std::snprintf(b, sizeof(b), "Streaming %ux%u, %u.%u fps", st.width, st.height, st.fps_x10 / 10, st.fps_x10 % 10);
                return b;
            case LiveState_Wedged:     return "Encoder stalled - reboot to stream again";
            case LiveState_NotArmed:   return "Live mode not armed (arm file)";
            case 7:                    return "Firmware not tested - see the manager app";
            case 8:                    return "Not streaming this app (excluded)";
            default:                   return "Unknown";
        }
    }

    class MainGui : public tsl::Gui {
        public:
            tsl::elm::Element *createUI() override {
                auto *frame = new tsl::elm::OverlayFrame("Switch Frame Tap", "v0.7.27-beta10");
                auto *list = new tsl::elm::List();

                list->addItem(new tsl::elm::CategoryHeader("Stream to PC"));
                m_have = SftapStatus(&m_st);
                m_toggle = new tsl::elm::ToggleListItem("Stream", m_have && m_st.enabled != 0);
                m_toggle->setStateChangedListener([this](bool on) {
                    SftapSetEnabled(on);
                    m_tick = 0;
                });
                list->addItem(m_toggle);
                m_app = new tsl::elm::ListItem("Stream this app");
                m_app->setClickListener([this](u64 keys) {
                    if (!(keys & HidNpadButton_A)) { return false; }
                    /* what it does, or why not, is on the line at once: a press
                     * that never reached the module looked like nothing */
                    m_have = SftapStatus(&m_st);
                    if (!m_have) { m_app->setValue("Module not reached", true); m_tick = 1; return true; }
                    if (m_st.version < 3 || m_st.app_tid == 0) { m_app->setValue("No app", true); m_tick = 1; return true; }
                    const bool skip = m_st.app_excluded == 0;
                    if (const Result rc = SftapSetAppExcluded(m_st.app_tid, skip); R_FAILED(rc)) {
                        char b[32];
                        std::snprintf(b, sizeof(b), "Error 0x%x", rc);
                        m_app->setValue(b, true);
                        m_tick = 1;   /* stays for half a second, then the state again */
                        return true;
                    }
                    m_app->setValue(skip ? "Off" : "On", skip);
                    m_tick = 1;
                    return true;
                });
                list->addItem(m_app);
                {
                    /* libtesla keeps sdmc unmounted: mount it around each access
                     * (v0.7.13-test2: the setting was applied but never saved) */
                    std::string v;
                    bool on = false;
                    tsl::hlp::doWithSDCardHandle([&] { on = sftini::Get("screen_off", &v) && v == "1"; });
                    auto *scr = new tsl::elm::ToggleListItem("Screen off while streaming", on);
                    scr->setStateChangedListener([](bool on) {
                        tsl::hlp::doWithSDCardHandle([&] { sftini::Set("screen_off", on ? "1" : "0"); });
                        SftapSetScreenOff(on);
                    });
                    list->addItem(scr);
                }
                {
                    std::string v;
                    bool on = false;
                    tsl::hlp::doWithSDCardHandle([&] { on = sftini::Get("mute_console", &v) && v == "1"; });
                    auto *mute = new tsl::elm::ToggleListItem("Mute console while streaming", on);
                    mute->setStateChangedListener([](bool on) {
                        tsl::hlp::doWithSDCardHandle([&] { sftini::Set("mute_console", on ? "1" : "0"); });
                        SftapSetMuteConsole(on);
                    });
                    list->addItem(mute);
                }
                list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                    r->drawString(m_status.c_str(), false, x + 15, y + 22, 18, r->a(tsl::style::color::ColorText));
                    r->drawString(m_game.c_str(), false, x + 15, y + 46, 16, r->a(tsl::style::color::ColorDescription));
                }), 60);

                list->addItem(new tsl::elm::CategoryHeader("Game sound"));
                {
                    /* PR #121: the streamed sound's level, Left/Right in steps of 5% */
                    unsigned volume = 100;
                    tsl::hlp::doWithSDCardHandle([&] { std::string v; if (sftini::Get("stream_volume", &v)) { volume = sft::volume::Parse(v.c_str()); } });
                    auto *item = new tsl::elm::ListItem("Stream volume", std::to_string(volume) + "%");
                    item->setClickListener([item, volume](u64 keys) mutable {
                        if (!(keys & (HidNpadButton_A | HidNpadButton_Left | HidNpadButton_Right))) { return false; }
                        const unsigned next = static_cast<unsigned>(std::max(0, std::min(100, static_cast<int>(volume) + ((keys & HidNpadButton_Left) ? -5 : 5))));
                        bool saved = false;
                        tsl::hlp::doWithSDCardHandle([&] { saved = sftini::Set("stream_volume", std::to_string(next).c_str()); });
                        if (saved) {
                            volume = next;
                            bool applied = false;
                            if (SftapConnect()) { const u32 v = volume; applied = R_SUCCEEDED(serviceDispatchIn(&g_sftap, 5, v)); }
                            item->setValue(std::to_string(volume) + "%" + (applied ? "" : " (saved)"));
                        }
                        return true;
                    });
                    list->addItem(item);
                }
                m_patch_state = GetPatchState();
                m_patch = new tsl::elm::ToggleListItem("Enable sound in no-record games", m_patch_state == PatchState::On);
                m_patch->setStateChangedListener([this](bool on) {
                    if (m_patch_state == PatchState::Missing) { m_patch->setState(false); return; }
                    if (SetPatch(on)) { m_patch_changed = !m_patch_changed; }
                    m_patch_state = GetPatchState();
                    m_patch->setState(m_patch_state == PatchState::On);
                });
                list->addItem(m_patch);
                list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                    const char *l1 = m_patch_state == PatchState::Missing ? "Not installed - see the README"
                                   : m_patch_changed ? "Restart the console to apply"
                                   : "For games like Smash. Turn off if a game crashes.";
                    r->drawString(l1, false, x + 15, y + 22, 16, r->a(m_patch_changed ? tsl::style::color::ColorHighlight : tsl::style::color::ColorDescription));
                }), 36);

                list->addItem(new tsl::elm::CategoryHeader("Beta (from the next restart)"));
                {
                    std::string v;
                    tsl::hlp::doWithSDCardHandle([&] {
                        m_cfg_home = sftini::Get("home_menu", &v) && v == "1";
                        m_cfg_ovl = sftini::Get("overlays", &v) && v == "1";
                    });
                    auto *home = new tsl::elm::ToggleListItem("Stream the HOME menu", m_cfg_home);
                    home->setStateChangedListener([this](bool on) {
                        tsl::hlp::doWithSDCardHandle([&] { sftini::Set("home_menu", on ? "1" : "0"); });
                        m_cfg_home = on;
                    });
                    list->addItem(home);
                    auto *ovl = new tsl::elm::ToggleListItem("Stream the overlays", m_cfg_ovl);
                    ovl->setStateChangedListener([this](bool on) {
                        tsl::hlp::doWithSDCardHandle([&] { sftini::Set("overlays", on ? "1" : "0"); });
                        m_cfg_ovl = on;
                    });
                    list->addItem(ovl);
                }
                list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                    const bool pending = m_have && (((m_st.reserved3 & 16) != 0) != m_cfg_home || ((m_st.reserved3 & 32) != 0) != m_cfg_ovl);
                    const char *l1 = pending ? "Restart the console to apply" : "Overlays: volume bar, quick settings, power menu, this menu";
                    r->drawString(l1, false, x + 15, y + 22, 16, r->a(pending ? tsl::style::color::ColorHighlight : tsl::style::color::ColorDescription));
                }), 36);

                list->addItem(new tsl::elm::CategoryHeader("Display mode (ReverseNX-RT)"));
                {
                    auto *all = new tsl::elm::ToggleListItem("Automatic 1080p", Auto1080Get("all") == "1");
                    all->setStateChangedListener([this, all](bool on) {
                        if (!Auto1080Set("all", on ? "1" : "0")) { all->setState(!on); return; }
                        Auto1080Now(Auto1080Key());
                        m_tick = 0;
                    });
                    list->addItem(all);
                    /* A goes round: As above -> Always 1080p -> Never */
                    const std::string key = Auto1080Key();
                    auto *game = new tsl::elm::ListItem("This game", key.empty() ? "No game" : Auto1080Name(Auto1080Get(key.c_str())));
                    game->setClickListener([this, game, key](u64 keys) {
                        if (!(keys & HidNpadButton_A) || key.empty()) { return false; }
                        const std::string v = Auto1080Get(key.c_str());
                        const char *next = v == "1" ? "0" : v == "0" ? "auto" : "1";
                        const bool saved = Auto1080Set(key.c_str(), next);
                        game->setValue(saved ? Auto1080Name(next) : "Not saved");
                        if (saved) { Auto1080Now(key); m_tick = 0; }
                        return true;
                    });
                    list->addItem(game);
                    list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                        r->drawString("Now, and at every start with the viewer open", false, x + 15, y + 22, 16, r->a(tsl::style::color::ColorDescription));
                    }), 36);
                    auto *clocks = new tsl::elm::ToggleListItem("Dock clocks at 1080p", Auto1080Get("clocks") != "0");
                    clocks->setStateChangedListener([clocks](bool on) {
                        if (!Auto1080Set("clocks", on ? "1" : "0")) { clocks->setState(!on); }
                    });
                    list->addItem(clocks);
                    list->addItem(new tsl::elm::CategoryHeader("Now (until the game closes)"));
                }
                static const char *const names[] = { "", "Game default", "Handheld (720p)", "Docked (1080p)" };
                for (int i = 1; i <= 3; ++i) {
                    auto *item = new tsl::elm::ListItem(names[i]);
                    const Mode m = static_cast<Mode>(i);
                    item->setClickListener([this, m](u64 keys) {
                        if (keys & HidNpadButton_A) { SetMode(m); m_tick = 0; return true; }
                        return false;
                    });
                    m_modes[i] = item;
                    list->addItem(item);
                }
                list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                    const char *note = !g_rnx_note.empty() ? g_rnx_note.c_str() : "1080p60 wants CPU 1785 MHz";
                    r->drawString(note, false, x + 15, y + 22, 16, r->a(tsl::style::color::ColorDescription));
                }), 36);

                /* v0.7.18: homebrew from the Homebrew Menu told the console is docked
                 * (homebrew_docked) - from the next app started, no restart */
                list->addItem(new tsl::elm::CategoryHeader("Homebrew (beta)"));
                {
                    std::string v;
                    bool on = false;
                    tsl::hlp::doWithSDCardHandle([&] { on = sftini::Get("homebrew_docked", &v) && v == "1"; });
                    auto *hb = new tsl::elm::ToggleListItem("Docked mode (1080p)", on);
                    hb->setStateChangedListener([](bool on) {
                        tsl::hlp::doWithSDCardHandle([&] { sftini::Set("homebrew_docked", on ? "1" : "0"); });
                        SftapReload();
                    });
                    list->addItem(hb);
                }
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                    r->drawString("Next app: R over a game, or a forwarder", false, x + 15, y + 22, 16, r->a(tsl::style::color::ColorDescription));
                }), 36);

                frame->setContent(list);
                this->Refresh();
                return frame;
            }

            void update() override {
                if (++m_tick % 30 == 1) { this->Refresh(); }
            }

        private:
            void Refresh() {
                m_have = SftapStatus(&m_st);
                m_status = StatusText(m_have, m_st);
                if (m_have && m_st.state == LiveState_Streaming && m_st.game_fps_x10 != 0) {
                    char b[64];
                    std::snprintf(b, sizeof(b), "game %u.%u fps", m_st.game_fps_x10 / 10, m_st.game_fps_x10 % 10);
                    m_game = b;
                } else {
                    m_game.clear();
                }
                if (m_app != nullptr) {
                    if (!m_have || m_st.version < 3 || m_st.app_tid == 0) { m_app->setValue("No app", true); }
                    else { m_app->setValue(m_st.app_excluded ? "Off" : "On", m_st.app_excluded != 0); }
                }
                if (m_toggle != nullptr && m_have && m_toggle->getState() != (m_st.enabled != 0)) {
                    m_toggle->setState(m_st.enabled != 0);
                }
                const Mode cur = CurrentMode();
                for (int i = 1; i <= 3; ++i) {
                    if (m_modes[i] == nullptr) { continue; }
                    if (cur == Mode::Unavailable) { m_modes[i]->setValue("-", true); }
                    else { m_modes[i]->setValue(static_cast<int>(cur) == i ? "Active" : "", false); }
                }
            }

            StreamStatus m_st = {};
            bool m_have = false;
            u32 m_tick = 0;
            std::string m_status, m_game;
            tsl::elm::ToggleListItem *m_toggle = nullptr;
            tsl::elm::ListItem *m_app = nullptr;
            tsl::elm::ListItem *m_modes[4] = {};
            tsl::elm::ToggleListItem *m_patch = nullptr;
            PatchState m_patch_state = PatchState::Missing;
            bool m_patch_changed = false;     /* toggled since the last restart (in this overlay session) */
            bool m_cfg_home = false, m_cfg_ovl = false;   /* config.ini: what the next boot runs */
    };

    class FrameTapOverlay : public tsl::Overlay {
        public:
            /* libtesla has already initialized fs, hid, pl, pmdmnt, hid:sys and set:sys */
            void initServices() override {}
            void exitServices() override {
                if (g_sftap_open) { serviceClose(&g_sftap); g_sftap_open = false; }
                if (g_shmem_ok) { shmemClose(&g_shmem); g_shmem_ok = false; }
            }
            std::unique_ptr<tsl::Gui> loadInitialGui() override { return initially<MainGui>(); }
    };

}

int main(int argc, char **argv) {
    return tsl::loop<FrameTapOverlay>(argc, argv);
}
