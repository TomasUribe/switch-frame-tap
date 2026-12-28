/*
 * applet-mitm - Option A backend. See applet_mitm_dmdbg.hpp.
 *
 * The dmnt:cht command ids and buffer shapes are copied from Atmosphere's
 * dmntcht.os.horizon.c (65000 HasCheatProcess, 65003 ForceOpenCheatProcess,
 * 65102 ReadCheatProcessMemory, 65104 QueryCheatProcessMemory).
 */
#include "applet_mitm_dmdbg.hpp"
#include "applet_mitm_sm.hpp"
#include "applet_mitm_log.hpp"
#include "libnx_faults.hpp"
#include <cstring>

namespace ams::mitm::applet {

    u8 *VicBounceBuffer();
    size_t VicBounceBufferSize();

    namespace {

        constinit ::Service g_cht = {};
        constinit bool g_cht_init = false;
        constinit bool g_cht_ok = false;

        /* Bounce reads through plain cached memory in 2 MB pieces - the same
         * chunk size the direct path uses (M96). The frame buffers we read
         * into (g_ind_buf and friends) are nvmap-pinned, and the kernel
         * refuses to map such pages as an IPC buffer into dmnt - the read
         * fails while stack-destination probes of a few dozen bytes succeed.
         * Same lesson as M78 (never hand engine/aliased memory to IPC);
         * one extra memcpy per piece. Smaller pieces were tried first
         * (256 KB): they worked but cost ~35 IPCs per 1080p frame and
         * pushed console latency past 100 ms. */
        /* v0.7.10: the 2 MB bounce is in the VIC heap (applet_mitm_nv.cpp), no
         * longer .bss held for the whole boot */

        /* dmnt:cht allows 2 sessions; one shared session plus this lock, so a
         * screenshot racing the live loop cannot interleave requests. */
        constinit os::SdkMutex g_cht_lock;

        bool ChtService() {
            if (!g_cht_init) {
                g_cht_init = true;
                SmUse sm_cht;
                const ::Result rc = smGetService(std::addressof(g_cht), "dmnt:cht");
                g_cht_ok = R_SUCCEEDED(rc);
                LogLine("dmdbg: smGetService(dmnt:cht) rc=0x%x %s", rc,
                        g_cht_ok ? "OPEN" : "missing - direct debug only");
            }
            return g_cht_ok;
        }

        bool ChtHasProcess(bool *out) {
            u8 tmp = 0;
            const ::Result rc = serviceDispatchOut(std::addressof(g_cht), 65000, tmp);
            if (R_SUCCEEDED(rc) && out != nullptr) { *out = (tmp & 1) != 0; }
            return R_SUCCEEDED(rc);
        }

        ::Result ChtRead(u64 va, void *dst, size_t len) {
            const struct { u64 address; u64 size; } in = { va, len };
            return serviceDispatchIn(std::addressof(g_cht), 65102, in,
                .buffer_attrs = { SfBufferAttr_Out | SfBufferAttr_HipcMapAlias },
                .buffers = { { dst, len } },
            );
        }

        ::Result ChtQuery(u64 addr, svc::MemoryInfo *mi) {
            return serviceDispatchInOut(std::addressof(g_cht), 65104, addr, *mi);
        }

        /* A homebrew port that runs on handled faults (Need for Speed: Most
         * Wanted 1.0-2.0.0, other ReXGlue recompilations) closed at its first
         * fault after our attach: libnx keeps faults from the program's
         * handler while a debugger is attached, unless the program says
         * otherwise with __nx_exception_ignoredebug (libnx_faults.hpp). Say it
         * for the program. The one write this module ever makes into another
         * process: this u32, 0 -> 1, only where libnx's own code reads it, in
         * writable memory, while the process is still stopped by the attach.
         * It stays set after the detach - without a debugger nobody reads it.
         * Nothing here for a retail game or an app with its own debugger check. */
        void KeepHandlingFaults(svc::Handle dbg) {
            static constinit u32 s_code[sft::libnxfaults::EntryWords] = {};
            static constinit os::SdkMutex s_lock;
            std::scoped_lock lk(s_lock);

            auto read = [&](void *dst, u64 va, size_t len) { return DbgRead(dbg, dst, va, len); };
            u64 addr = 0;
            for (u32 steps = 0; steps < 4000; ++steps) {
                svc::MemoryInfo mi = {};
                svc::PageInfo   pi = {};
                if (!DbgQuery(dbg, std::addressof(mi), std::addressof(pi), addr) || mi.size == 0) { return; }
                if (mi.permission == svc::MemoryPermission_ReadExecute) {
                    const u64 var = sft::libnxfaults::FindIgnoreDebug(read, mi.base_address, s_code);
                    svc::MemoryInfo vm = {};
                    u32 value = 0;
                    if (var != 0 && DbgQuery(dbg, std::addressof(vm), std::addressof(pi), var) &&
                        vm.permission == svc::MemoryPermission_ReadWrite && DbgRead(dbg, std::addressof(value), var, sizeof(value))) {
                        if (value != 0) {
                            LogLine("dmdbg: homebrew at 0x%010llx handles its own faults with a debugger attached already", static_cast<unsigned long long>(mi.base_address));
                        } else {
                            value = 1;
                            const Result rc = svc::WriteDebugProcessMemory(dbg, reinterpret_cast<uintptr_t>(std::addressof(value)), var, sizeof(value));
                            LogLine("dmdbg: homebrew at 0x%010llx: its fault handler stays on while we are attached (libnx's ignoredebug at 0x%010llx, rc=0x%x)",
                                    static_cast<unsigned long long>(mi.base_address), static_cast<unsigned long long>(var), rc.GetValue());
                        }
                    }
                }
                const u64 next = mi.base_address + mi.size;
                if (next <= addr) { return; }
                addr = next;
            }
        }

    }

    /* dmnt first: it stays the game's single debugger (forced open if
     * needed), so cheats keep working. Direct DebugActiveProcess is only a
     * fallback if dmnt:cht is missing. */
    /* Direct first: a private debug handle is the fastest path and behaves
     * exactly like before, and nothing attaches dmnt to a game that ran
     * debugger-free. Only when our own attach fails AND dmnt already holds
     * this game (its cheat engine, with cheats on for the title) do reads
     * go through dmnt:cht - slower, but the stream works where it used to
     * attach-fail forever. Never ForceOpen: that would attach dmnt (and
     * trip anti-debug builds) on games that need no debugger at all. */
    constinit std::atomic<u32> g_app_dbg{0};
    constinit std::atomic<u64> g_app_dbg_pid{0};
    constinit os::SdkMutex g_app_dbg_lock;

    bool DmAttach(u64 pid, svc::Handle *out_dbg) {
        const Result ra = svc::DebugActiveProcess(out_dbg, pid);
        if (R_SUCCEEDED(ra)) {
            LogLine("dmdbg: direct DebugActiveProcess(pid=%llu) ok",
                    static_cast<unsigned long long>(pid));
            KeepHandlingFaults(*out_dbg);   /* before anyone resumes it */
            g_app_dbg_pid.store(pid, std::memory_order_relaxed);
            g_app_dbg.store(static_cast<u32>(*out_dbg), std::memory_order_release);
            return true;
        }
        if (ChtService()) {
            std::scoped_lock lk(g_cht_lock);
            bool has = false;
            /* HasProcess revalidates inside dmnt (handle alive, same
             * application pid), so `has` means dmnt is the holder that
             * beat us - the only case we borrow it. */
            if (ChtHasProcess(std::addressof(has)) && has) {
                *out_dbg = kDmntDbg;
                LogLine("dmdbg: direct rc=0x%x, dmnt already holds pid %llu - reading through dmnt:cht (cheats keep working)",
                        ra.GetValue(), static_cast<unsigned long long>(pid));
                return true;
            }
        }
        LogLine("dmdbg: no attach to pid %llu (direct rc=0x%x, dmnt has no process)",
                static_cast<unsigned long long>(pid), ra.GetValue());
        return false;
    }

    bool DbgRead(svc::Handle dbg, void *dst, u64 va, size_t len) {
        if (dst == nullptr || len == 0) { return false; }
        if (DbgIsDmnt(dbg)) {
            std::scoped_lock lk(g_cht_lock);
            u8 *out = static_cast<u8 *>(dst);
            u8 *bounce = VicBounceBuffer();
            const size_t piece = VicBounceBufferSize();
            if (bounce == nullptr) { return false; }
            for (size_t off = 0; off < len; off += piece) {
                const size_t n = (len - off < piece) ? (len - off) : piece;
                if (R_FAILED(ChtRead(va + off, bounce, n))) { return false; }
                std::memcpy(out + off, bounce, n);
            }
            return true;
        }
        return R_SUCCEEDED(svc::ReadDebugProcessMemory(reinterpret_cast<uintptr_t>(dst), dbg, va, len));
    }

    bool DbgQuery(svc::Handle dbg, svc::MemoryInfo *mi, svc::PageInfo *pi, u64 addr) {
        if (mi == nullptr) { return false; }
        if (DbgIsDmnt(dbg)) {
            std::scoped_lock lk(g_cht_lock);
            if (R_FAILED(ChtQuery(addr, mi))) { return false; }
            if (pi != nullptr) { *pi = {}; }
            return true;
        }
        return R_SUCCEEDED(svc::QueryDebugProcessMemory(mi, pi, dbg, addr));
    }

    Result DbgResume(svc::Handle dbg, u32 *out_nev) {
        if (DbgIsDmnt(dbg)) {
            /* ponytail: dmnt pumps its own handle; nothing to drain here */
            if (out_nev != nullptr) { *out_nev = 0; }
            return ResultSuccess();
        }
        svc::DebugEventInfo ev;
        u32 nev = 0;
        while (nev < 256 && R_SUCCEEDED(svc::GetDebugEvent(std::addressof(ev), dbg))) { ++nev; }
        const Result rc = svc::ContinueDebugEvent(dbg,
                              svc::ContinueFlag_ExceptionHandled | svc::ContinueFlag_ContinueAll,
                              nullptr, 0);
        if (out_nev != nullptr) { *out_nev = nev; }
        return rc;
    }

    void DbgDetach(svc::Handle dbg) {
        if (DbgIsDmnt(dbg)) { return; }
        if (dbg != svc::InvalidHandle) {
            /* v0.7.17: the audout reader stops using it first */
            u32 expected = static_cast<u32>(dbg);
            if (g_app_dbg.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
                std::scoped_lock lk(g_app_dbg_lock);
            }
            svc::CloseHandle(dbg);
        }
    }

}
