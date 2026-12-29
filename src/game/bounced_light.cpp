#include "game/bounced_light.h"

#include <atomic>
#include <cmath>

#include "core/log.h"
#include "game/cvars.h"

namespace kc::bounced_light {

static const char kMode[] = "e_svoTI_LowSpecMode";
static const char kBase[] = "e_svoTI_ResScaleBase";
static std::atomic<bool> g_on{true};

void set_on(bool on) { g_on = on; }

int wanted(int game_mode, int base, float scale) {
    // 0 also means long light rays, which no preset uses: somebody chose it. Outside the presets: not ours to judge.
    if (game_mode < 1 || game_mode > 8 || base < 1 || base > 4 || !(scale > 0.2f && scale < 0.999f))
        return -1;
    const int game = base + game_mode;
    int divisor = static_cast<int>(std::lround(game * scale));
    if (divisor < 3)
        divisor = 3;
    const int mode = divisor - base < 1 ? 1 : divisor - base;
    return mode < game_mode ? mode : -1;
}

void on_present(float scale) {
    static int frame, game_mode = -1, ours = -1, tries;  // ours: the value we wrote, -1 = none
    if (++frame % 32)
        return;
    const int now = cvars::get_int(kMode, -1000), base = cvars::get_int(kBase, -1000);
    if (now == -1000 || base == -1000 || cvars::pending())
        return;
    if (ours < 0 || now != ours)  // the game's (also after its graphics options were applied)
        game_mode = now, ours = -1;
    else
        tries = 0;
    const int want = g_on ? wanted(game_mode, base, scale) : -1;
    const int target = want < 0 ? game_mode : want;
    if (target != now && ++tries <= 10 && cvars::set_int(kMode, target))  // tries: something else keeps changing it back
        logf("bounced light: buffer 1/%d -> 1/%d of the render size", base + now, base + target);
    ours = want;
}

}  // namespace kc::bounced_light
