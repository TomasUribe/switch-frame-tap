/*
 * libnx_faults - find __nx_exception_ignoredebug in a running homebrew.
 *
 * Some ports run on handled faults: a recompiled game write-protects pages
 * and learns from the fault that the game wrote to them. libnx's exception
 * entry does not call the program's handler while a debugger is attached
 * (exception.s): it asks svcGetInfo(InfoType_DebuggerAttached) and, unless
 * __nx_exception_ignoredebug is set, hands the fault back to the kernel,
 * which ends the process. Our attach is that debugger, so such a port closed
 * at its first fault, tens of milliseconds into the stream.
 *
 * The variable is libnx's own switch for this. This finds its address from
 * the code that reads it, starting at the module's first instruction:
 *
 *   crt0     b start ... cmp x0,#0; ccmn x1,#1,#4,ne; b.eq main; b ENTRY
 *   ENTRY    ... mov x1,#8 (InfoType_DebuggerAttached) ... svcGetInfo ...
 *            cbnz wR,abort; adrp xA,VAR; ldr wB,[xA,VAR]; cbnz wB,go;
 *            cbnz xD,abort
 *
 * Every step has to match, or the answer is 0 and nothing is touched. It is
 * the same sequence in libnx and in the entries ports derive from it. A
 * program's own debugger check looks nothing like this and stays as it is.
 *
 * No Horizon or Atmosphere types here: test/libnx_faults_test.cpp runs it on
 * the PC against code assembled from libnx's own sources.
 */
#pragma once
#include <cstdint>
#include <cstddef>

namespace sft::libnxfaults {

    constexpr std::size_t CrtWords   = 64;    /* from the start of the module */
    constexpr std::size_t EntryWords = 256;   /* a port's entry saves NEON first */

    constexpr bool IsB(std::uint32_t w)     { return (w & 0xFC000000u) == 0x14000000u; }
    constexpr bool IsAdrp(std::uint32_t w)  { return (w & 0x9F000000u) == 0x90000000u; }
    constexpr bool IsLdrW(std::uint32_t w)  { return (w & 0xFFC00000u) == 0xB9400000u; }   /* ldr wT,[xN,#imm] */
    constexpr bool IsCbnzW(std::uint32_t w) { return (w & 0xFF000000u) == 0x35000000u; }
    constexpr bool IsCbnzX(std::uint32_t w) { return (w & 0xFF000000u) == 0xB5000000u; }
    constexpr bool IsAddX(std::uint32_t w)  { return (w & 0xFFC00000u) == 0x91000000u; }   /* add xD,xN,#imm (no shift) */

    constexpr std::uint64_t BTarget(std::uint32_t w, std::uint64_t pc) {
        const std::int64_t off = static_cast<std::int64_t>(static_cast<std::int32_t>(w << 6) >> 6) * 4;
        return pc + static_cast<std::uint64_t>(off);
    }
    constexpr std::uint64_t AdrpPage(std::uint32_t w, std::uint64_t pc) {
        const std::uint32_t imm = (((w >> 5) & 0x7FFFFu) << 2) | ((w >> 29) & 3u);
        const std::int64_t off = static_cast<std::int64_t>(static_cast<std::int32_t>(imm << 11) >> 11) * 4096;
        return (pc & ~UINT64_C(0xFFF)) + static_cast<std::uint64_t>(off);
    }

    /* read(void *dst, u64 addr, size_t len) -> bool, all or nothing.
     * base: the start of an executable region. 0 if it is not a libnx
     * program with a fault handler. buf: EntryWords words of scratch. */
    template<typename Read>
    std::uint64_t FindIgnoreDebug(Read &&read, std::uint64_t base, std::uint32_t *buf) {
        if ((base & 3) != 0 || !read(buf, base, CrtWords * 4)) { return 0; }
        if (!IsB(buf[0])) { return 0; }

        std::uint64_t entry = 0;
        for (std::size_t i = 1; i + 3 < CrtWords; ++i) {
            if (buf[i] == 0xF100001Fu &&                          /* cmp  x0, #0 */
                buf[i + 1] == 0xBA411824u &&                      /* ccmn x1, #1, #4, ne */
                (buf[i + 2] & 0xFF00001Fu) == 0x54000000u &&      /* b.eq */
                IsB(buf[i + 3])) {
                entry = BTarget(buf[i + 3], base + (i + 3) * 4);
                break;
            }
        }
        if (entry == 0) { return 0; }

        /* past 128 MB of code the linker puts a veneer in between:
         * adrp x16; add x16,x16,#imm; br x16 */
        if (!read(buf, entry, 3 * 4)) { return 0; }
        if (IsAdrp(buf[0]) && (buf[0] & 31) == 16 && IsAddX(buf[1]) && (buf[1] & 0x3FF) == (16u << 5 | 16u) && buf[2] == 0xD61F0200u) {
            entry = AdrpPage(buf[0], entry) + ((buf[1] >> 10) & 0xFFF);
        }

        /* page by page: the end of a small module may be nearer than the window */
        std::size_t have = 0;
        while (have < EntryWords) {
            const std::uint64_t at = entry + have * 4;
            std::size_t n = static_cast<std::size_t>((UINT64_C(0x1000) - (at & 0xFFF)) / 4);
            if (n > EntryWords - have) { n = EntryWords - have; }
            if (!read(buf + have, at, n * 4)) { break; }
            have += n;
        }

        bool asked = false;   /* mov x1, #8 seen: InfoType_DebuggerAttached */
        for (std::size_t i = 1; i + 3 < have; ++i) {
            if (buf[i] == 0xD2800101u) { asked = true; }
            if (!asked) { continue; }
            const std::uint32_t adrp = buf[i], ldr = buf[i + 1];
            if (!IsCbnzW(buf[i - 1]) || !IsAdrp(adrp) || !IsLdrW(ldr) || ((ldr >> 5) & 31) != (adrp & 31)) { continue; }
            if (!IsCbnzW(buf[i + 2]) || (buf[i + 2] & 31) != (ldr & 31) || !IsCbnzX(buf[i + 3])) { continue; }
            return AdrpPage(adrp, entry + i * 4) + ((ldr >> 10) & 0xFFF) * 4;
        }
        return 0;
    }

}
