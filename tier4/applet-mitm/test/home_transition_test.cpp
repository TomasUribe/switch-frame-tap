#include <cassert>
#include "home_transition.hpp"

using namespace ams::mitm::applet;

int main() {
    static_assert(!ProbeUnderGame(119) && ProbeUnderGame(120) && !ProbeUnderGame(1201));
    // Continuous background game presents, a second tap, resume via A,
    // a stopped game and an Album activation respectively.
    static_assert(!UiShouldYield(true, false, 16, 16, false));
    static_assert(UiShouldYield(true, true, 16, 16, false));
    static_assert(UiShouldYield(true, false, 1200, 16, false));
    static_assert(!UiShouldYield(true, false, 1400, 600, false));
    static_assert(UiShouldYield(true, false, 16, 16, true));
    static_assert(UiShouldYield(false, false, 16, 16, false));

    HomeGesture home;
    assert(!home.Update(false, 0));
    assert(!home.Update(true, 25'000'000));
    assert(!home.Update(true, 50'000'000));
    assert(home.Update(false, 75'000'000));   // entire tap between old 100 ms polls
    assert(!home.Update(false, 100'000'000));
    assert(!home.Update(true, 125'000'000));
    assert(!home.Update(true, 625'000'000));   // quick settings
    assert(!home.Update(false, 950'000'000));
    assert(!home.Update(true, 1'000'000'000));
    assert(!home.Update(false, 1'000'000'000 + HomeGesture::HoldNs));

    HomeLayers<4> layers;
    assert(!layers.Select(4, true));  // no unverified still, even on HOME
    layers.Observe(0, true, true);
    assert(!layers.Select(4, false));  // a load with one stray update
    assert(layers.Select(4, true) && layers.best == 0);
    for (int i = 0; i < 3; ++i) {
        layers.Observe(0, true, false);
        layers.Observe(2, true, true);
    }
    assert(layers.Select(4, false) && layers.best == 2);
    layers.Observe(2, false, true);  // recycled message address
    assert(!layers.Select(4, false));
    layers = {};
    layers.Observe(3, true, true);
    assert(layers.Select(4, true) && layers.best == 3);  // second HOME visit

    constexpr uint64_t ms = 1'000'000, game = 100 * ms;
    CompositeClock clock;
    PanelHold hold;
    auto fresh = [&](uint64_t at, bool overlay) {
        auto stamp = clock.ForViewer(game, at, overlay);
        return at + 5 * ms - stamp <= 800 * ms;  // raw-view's stale frame gate
    };
    assert(clock.ForViewer(game, game + ms, false) == game);
    assert(!fresh(game + 1000 * ms, false));
    for (uint64_t i = 1050; i < 9000; i += 50) {
        assert(fresh(game + i * ms, true));
        hold.Update(true);
        assert(!HomeStallFallback(i, 5000, hold.Active()));
    }
    for (int i = 0; i < 3; ++i) {
        hold.Update(false);
        assert(!HomeStallFallback(9000, 5000, hold.Active()));
        assert(fresh(game + (9000 + 50 * i) * ms, false));  // remove panel
    }
    hold.Update(false);
    assert(HomeStallFallback(9200, 5000, hold.Active()));
    assert(!fresh(game + 9200 * ms, false));
    assert(!HomeStallFallback(4999, 5000, false));
    assert(HomeStallFallback(5000, 5000, false));
    assert(fresh(game + 9250 * ms, true));  // reopen
    return 0;
}
