#include "stream_delays.hpp"
#include <cassert>
#include <cstdio>

using ams::mitm::applet::StreamDelays;

int main() {
    constexpr uint64_t ms = 1'000'000;
    StreamDelays d{};
    static_assert(sizeof(d) <= 256);
    constexpr StreamDelays::Cpu cpu = { 85'000, 4'000, 900, 3 };
    auto sample = [&](uint32_t seq, uint64_t source, uint64_t done, uint64_t wake = 0) {
        d.Add(seq, {source * ms, (done-40)*ms, (done-39)*ms, (done-38)*ms, (done-36)*ms,
                    (done-35)*ms, (done-34)*ms, (done-32)*ms, (done-12)*ms, (done-4)*ms, (done-1)*ms, done*ms},
              38*ms, wake, cpu);
    };
    sample(0, 10, 100);
    sample(1, 45, 150);  // 50 ms exactly
    assert(!d.late);
    sample(2, 78, 235, 8*ms);
    const auto &a = d.worst;
    assert(d.late == 1 && d.wake_late == 1 && !d.selected_late && d.capture_late == 1);
    assert(a.age == 153000 && a.gap == 85000 && a.selected == 33000);
    assert(a.vic == 1000 && a.prepare == 1000 && a.overlap == 2000 && a.nvwait == 1000);
    assert(a.copy == 1000 && a.drain == 2000 && a.audio == 20000 && a.report == 8000);
    assert(a.header == 3000 && a.post == 1000 && a.cpu.core == 3 && a.cpu.ran_us == 900);
    assert(a.fence == 38000 && a.wake == 8000 && d.transfer_late == 1);
    sample(3, 145, 300, 5*ms);
    assert(d.late == 2 && d.worst.frame == 2 && d.latest.frame == 3 && d.selected_late == 1);
    sample(4, 800, 801);
    assert(d.interrupted == 1 && d.late == 2 && d.latest.frame == 3);
    sample(5, 0, 1301);
    assert(d.late == 3 && d.latest.age == 0 && d.latest.selected == 0 && d.worst.gap == 500000);
    assert(d.wake_late == 1 && !d.encode_late && !d.vic_late);
    assert(StreamDelays::Us(UINT64_MAX) == UINT32_MAX);
    std::puts("late-frame breakdown OK");
}
