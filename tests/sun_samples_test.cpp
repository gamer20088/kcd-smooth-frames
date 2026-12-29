// The sun shaft test of the engine, as in WHGame 1.9.8 (CSunShafts::IsVisible): compares the stored sample count with
// 1 % of the target, then stores a new count; with the sun behind the camera it does neither.
#include "game/sun_samples.h"

#include <climits>
#include <cstdio>
#include <initializer_list>

static int g_failures;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    g_failures += !ok;
}

int main() {
    constexpr int kLimit = 2560 * 1440 / 100;
    for (const float scale : {0.667f, 0.58f, 0.5f, 0.333f}) {
        const float area = scale * scale;
        int stored = 0, next = 0;
        bool in_front = true;
        const auto engine = [&] {
            if (!in_front)
                return false;
            const bool visible = stored > kLimit;
            stored = next;
            return visible;
        };
        const auto frame = [&] { return kc::game::with_full_target_samples(&stored, area, engine); };
        next = int(2 * kLimit * area);  // the sun covers 2 % of the picture
        frame();
        check(frame(), "sun in view: shafts on");
        in_front = false;
        for (int i = 0; i < 500; ++i)
            frame();
        check(stored == next, "turned away: count unchanged");
        in_front = true;
        check(frame(), "back in view: shafts on in the first frame");
        next = int(kLimit * area / 2);  // half a percent: hidden behind a tree
        frame();
        check(!frame(), "sun hidden: shafts off");
        in_front = false;
        for (int i = 0; i < 500; ++i)
            frame();
        in_front = true;
        check(!frame(), "hidden, turned away and back: no flash");
        stored = INT_MAX;
        in_front = false;
        frame();
        check(stored == INT_MAX, "largest count survives");
    }
    printf("sun_samples_test: %d failures\n", g_failures);
    return g_failures != 0;
}
