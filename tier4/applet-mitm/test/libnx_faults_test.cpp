/* libnx_faults.hpp: the address of __nx_exception_ignoredebug, from the code
 * libnx links into every homebrew. Crt0 and Entry are the real words of a
 * program linked with libnx b156b477 (crt0 at 0x80, the entry at 0x30F4, the
 * variable at 0x133F0). */
#include "libnx_faults.hpp"
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
    constexpr std::uint32_t Crt0[] = { 0xf100001f, 0xba411824, 0x54000040, 0x14000c1a };
    constexpr std::uint32_t Entry[] = {
        0xf100003f, 0x54000d80, 0xd0000065, 0xf941f8a5, 0xf10000bf, 0x54000d00, 0xa9bf2be9, 0xa9bf33eb,
        0xa9bf3bed, 0xa9bf43ef, 0xa9bf4bf1, 0xa9bf53f3, 0xf81f0ff5, 0xa9bf07e0, 0xd10043ff, 0x910003e0,
        0xd2800101, 0x2a1f03e2, 0xd2800003, 0x97ffffe6, 0x2a0003e6, 0xf84107e7, 0xa8c107e0, 0xf84107f5,
        0xa8c153f3, 0xa8c14bf1, 0xa8c143ef, 0xa8c13bed, 0xa8c133eb, 0xa8c12be9, 0x350009e6, 0x90000086,
        0xb943f0c5, 0x35000045, 0xb5000967,
    };
    constexpr std::uint64_t Base = UINT64_C(0x2fb7890000), At = 0x30F4, Var = 0x133F0;

    struct Module {
        std::vector<std::uint32_t> w = std::vector<std::uint32_t>(0x4000 / 4, 0xd503201fu);   /* nop */
        Module() {
            w[0] = 0x14000020;   /* b 0x80 */
            std::memcpy(&w[0x80 / 4], Crt0, sizeof(Crt0));
            std::memcpy(&w[At / 4], Entry, sizeof(Entry));
        }
        std::uint64_t Find(std::uint64_t base = Base) const {
            std::uint32_t buf[sft::libnxfaults::EntryWords];
            return sft::libnxfaults::FindIgnoreDebug([&](void *d, std::uint64_t a, std::size_t n) {
                if (a < Base || a + n > Base + w.size() * 4) { return false; }
                std::memcpy(d, reinterpret_cast<const char *>(w.data()) + (a - Base), n);
                return true;
            }, base, buf);
        }
    };

    int g_fail = 0;
    void Check(const char *what, std::uint64_t got, std::uint64_t want) {
        const bool ok = got == want;
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
        if (!ok) { ++g_fail; }
    }
}

int main() {
    { Module m; Check("libnx's own entry", m.Find(), Base + Var); }
    { Module m; m.w.resize((At + sizeof(Entry)) / 4 + 1); Check("the module ends right after the entry's page part", m.Find(), 0); }
    { Module m; m.w[0] = 0xd503201f; Check("no branch at the start (a retail game)", m.Find(), 0); }
    { Module m; m.w[0x84 / 4] ^= 1; Check("another crt0", m.Find(), 0); }
    { Module m; m.w[At / 4 + 16] = 0xd2800121; Check("asks svcGetInfo something else", m.Find(), 0); }
    { Module m; m.w[At / 4 + 33] = 0x35000044; Check("the flag loaded is not the one tested", m.Find(), 0); }
    { Module m; m.w[At / 4 + 34] = 0xd503201f; Check("no second test (a changed entry)", m.Find(), 0); }
    { Module m; m.w[0x8C / 4] = 0x15000000; Check("the entry is outside the module", m.Find(), 0); }
    { Module m; Check("a base that is not a module", m.Find(Base + 0x1000), 0); }
    { Module m; Check("unreadable memory", m.Find(Base + 0x100000), 0); }
    {   /* past 128 MB: crt0 -> veneer -> entry */
        Module m;
        m.w[0x8C / 4] = 0x14000000 | ((0x200 - 0x8C) / 4);
        m.w[0x200 / 4] = 0xf0000010;   /* adrp x16, +0x3000 */
        m.w[0x204 / 4] = 0x91000210 | (0x0F4u << 10);
        m.w[0x208 / 4] = 0xd61f0200;
        Check("through the linker's veneer", m.Find(), Base + Var);
    }
    return g_fail != 0;
}
