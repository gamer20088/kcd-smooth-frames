#include "ui/controls.h"

#include <algorithm>
#include <cstdlib>

#include "core/config.h"
#include "core/log.h"
#include "encore/encore_config.h"
#include "game/aa_mode.h"
#include "game/menu_page.h"
#include "renderer/frame_limiter.h"
#include "renderer/hudless.h"
#include "renderer/taa_dlss.h"
#include "upscaler/dlss.h"

namespace kc::controls {

namespace {

int g_last_sr_quality = 1;  // DLSS quality to return to after DLAA or a native mode

void set_output(taa_dlss::Output o) {
    taa_dlss::Settings& s = taa_dlss::settings();
    if (s.output == o)
        return;
    s.output = o;
    config().output = static_cast<int>(o);
    taa_dlss::request_reset();
}



}  // namespace

// The game's own choice this session. DLSS / DLAA may put SMAA 2TX underneath; going back to Game restores this.
static int g_game_aa = -1;
int game_aa() { return g_game_aa >= 0 ? g_game_aa : aa::active(); }

const char* aa_name(Aa a) {
    static const char* const kNames[] = {"DLSS", "DLAA", "Game AA"};
    return kNames[std::clamp(static_cast<int>(a), 0, static_cast<int>(Aa::Count) - 1)];
}

bool aa_is_dlss(Aa a) { return a != Aa::Game; }
bool aa_game_vectors(Aa a) { return aa_is_dlss(a) || aa::temporal(aa::active()); }

Aa aa() {
    if (taa_dlss::settings().output != taa_dlss::Output::Dlss)
        return Aa::Game;
    return config().dlss_quality == 0 ? Aa::Dlaa : Aa::Dlss;
}

void set_aa(Aa a) {
    if (a == aa())
        return;
    if (config().dlss_quality > 0)
        g_last_sr_quality = config().dlss_quality;
    if (aa_is_dlss(a)) {
        config().dlss_quality = a == Aa::Dlaa ? 0 : g_last_sr_quality;
        taa_dlss::settings().render_scale = render_scale_for(config().dlss_quality);
        set_output(taa_dlss::Output::Dlss);
        taa_dlss::request_reset();
    } else {
        set_output(taa_dlss::Output::Game);
    }
    logf("controls: anti-aliasing %s", aa_name(a));
    config_save();
}

int dlss_quality() { return config().dlss_quality > 0 ? config().dlss_quality : g_last_sr_quality; }

void set_dlss_quality(int q) {
    q = std::clamp(q, 1, 4);
    g_last_sr_quality = q;
    if (config().dlss_quality == q)
        return;
    config().dlss_quality = q;
    taa_dlss::settings().render_scale = render_scale_for(q);
    taa_dlss::request_reset();
    config_save();
}

void toggle_fg() {
    Fg f = fg();
    f.mode = f.mode != 0 ? 0 : encore_config::get("frameGeneration", "mode") == "dynamic" ? 2 : 1;
    encore::set_fg(f);
}

void set_limiter(int fps) {
    config().limiter_fps = std::clamp(fps, 0, 1000);
    frame_limiter::configure(config().limiter_fps);
    config_save();
}

void set_menu_pause(bool on) {
    config().encore_menu_suspend = on;
    hudless::set_menu_suspend(on, config().encore_menu_coverage / 100.0f,
                              static_cast<unsigned>(config().encore_menu_draws));
    config_save();
}

void on_frame() {
    taa_dlss::Settings& s = taa_dlss::settings();
    const dlss::Status& d = dlss::status();
    const bool dlss_on = aa::needs_2tx(s.mode == taa_dlss::Mode::On && s.output == taa_dlss::Output::Dlss,
                                       d.init_tried, d.available);
    menu_page::update(dlss_on);
    if (dlss_on && g_game_aa < 0)
        g_game_aa = aa::active();  // before anything is changed underneath DLSS
    // Changed in the game's own options: remembered. With DLSS / DLAA on it waits until Game AA is chosen here.
    // DLSS not available on this system: the game's own choice comes back too.
    const int adopted = aa::update(dlss_on, dlss_on ? -1 : g_game_aa);
    if (adopted >= 0)
        g_game_aa = adopted;
}

}  // namespace kc::controls
