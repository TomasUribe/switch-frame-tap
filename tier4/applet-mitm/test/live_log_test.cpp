/* the live console log's ring (live_log.hpp) */
#include "live_log.hpp"
#include <cassert>
#include <string>

template<size_t N>
static std::string Take(sft::LiveLog<N> &l, size_t cap, bool sent = true) {
    char b[512];
    uint64_t next = 0;
    const size_t n = l.Peek(b, cap, &next);
    assert(n <= cap);
    if (sent) { l.Sent(next); }
    return std::string(b, n);
}
template<size_t N>
static void Put(sft::LiveLog<N> &l, const std::string &s) { l.Put(s.data(), s.size()); }

int main() {
    sft::LiveLog<128> l;
    assert(Take(l, 100).empty());

    Put(l, "one\n"); Put(l, "two\n");
    assert(Take(l, 100, false) == "one\ntwo\n");   /* the send failed: again */
    assert(Take(l, 100) == "one\ntwo\n");
    assert(Take(l, 100).empty());

    /* in pieces, and round the end of the ring many times: nothing lost */
    std::string in, out;
    for (int i = 0; i < 200; ++i) {
        const std::string s = "line " + std::to_string(i) + "\n";
        Put(l, s); in += s;
        if (i % 5 == 4) { for (std::string p; !(p = Take(l, 64)).empty(); ) { out += p; } }
    }
    assert(in == out);

    /* exactly full is not lost */
    const std::string full = std::string(127, 'x') + "\n";
    Put(l, full);
    assert(Take(l, 256) == full);

    /* more than it holds: said so, then whole lines up to the newest */
    std::string all;
    for (int i = 0; i < 50; ++i) { const std::string s = "row " + std::to_string(i) + "\n"; Put(l, s); all += s; }
    const std::string got = Take(l, 256);
    const size_t nl = got.find('\n') + 1;
    const std::string rest = got.substr(nl);
    assert(got.rfind("(" + std::to_string(all.size() - rest.size()) + " bytes", 0) == 0);
    assert(rest.rfind("row ", 0) == 0 && all.substr(all.size() - rest.size()) == rest);
    assert(Take(l, 256).empty());

    /* one line longer than the ring */
    Put(l, std::string(300, 'y') + "\n");
    assert(Take(l, 256).find("301 bytes") != std::string::npos);
    assert(Take(l, 256).empty());
    std::puts("ok");
}
