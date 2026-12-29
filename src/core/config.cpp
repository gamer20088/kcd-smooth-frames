#include "core/config.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <cstdlib>
#include <string>

#include "core/log.h"

namespace kc {

static Config g_config;
static std::wstring g_path;

Config& config() { return g_config; }

float render_scale_for(int quality) {
    constexpr float scales[] = {1.0f, 2.0f / 3.0f, 0.58f, 0.5f, 1.0f / 3.0f};
    return scales[std::clamp(quality, 0, 4)];
}

void config_load(const std::wstring& path) {
    g_path = path;
    const wchar_t* f = g_path.c_str();
    g_config.mode = GetPrivateProfileIntW(L"general", L"mode", g_config.mode, f) ? 1 : 0;
    const UINT old_output = GetPrivateProfileIntW(L"general", L"output", -1, f);
    g_config.output = old_output == UINT(-1) ? g_config.output : (old_output != 0);
    g_config.dlss_quality = std::clamp(static_cast<int>(
        GetPrivateProfileIntW(L"dlss", L"quality", old_output == UINT(-1) ? 1 : 0, f)), 0, 4);
    g_config.toggle_key = GetPrivateProfileIntW(L"ui", L"toggle_key", VK_DELETE, f);
    // The menu needs a usable key even if its INI line was only partly written.
    if (!g_config.toggle_key || g_config.toggle_key > 0xfe)
        g_config.toggle_key = VK_DELETE;
    g_config.show_on_start = GetPrivateProfileIntW(L"ui", L"show_on_start", 0, f) != 0;
    g_config.show_fps = GetPrivateProfileIntW(L"ui", L"show_fps", 0, f) != 0;
    g_config.start_hint = GetPrivateProfileIntW(L"ui", L"start_hint", g_config.start_hint, f) != 0;
    g_config.mip_bias = GetPrivateProfileIntW(L"dlss", L"mip_bias", 1, f) != 0;
    // wcstof accepts a numeric prefix and returns zero for empty input. A damaged key must not
    // silently select the old sky depth or select the smallest edge band.
    const auto dlss_float = [&](const wchar_t* key, float fallback, float lo, float hi) {
        wchar_t value[64];
        const DWORD n = GetPrivateProfileStringW(L"dlss", key, L"", value, _countof(value), f);
        if (!n || n == _countof(value) - 1)
            return fallback;
        wchar_t* end = nullptr;
        errno = 0;
        const float v = std::wcstof(value, &end);
        if (end == value || errno == ERANGE || !std::isfinite(v))
            return fallback;
        while (std::iswspace(*end))
            ++end;
        return !*end || *end == L';' || *end == L'#' ? std::clamp(v, lo, hi) : fallback;
    };
    g_config.mip_bias_offset = dlss_float(L"mip_bias_offset", 0, -1.5f, 1.5f);
    g_config.sky_depth = dlss_float(L"sky_depth", 1e-4f, 0, 0.01f);
    g_config.sky_bias = dlss_float(L"sky_bias", 0, 0, 1);
    g_config.coarse_shadow_noise = GetPrivateProfileIntW(L"dlss", L"coarse_shadow_noise", 1, f) != 0;
    g_config.temporal_shadow_noise = GetPrivateProfileIntW(L"dlss", L"temporal_shadow_noise", 1, f) != 0;
    g_config.edge_clamp = GetPrivateProfileIntW(L"dlss", L"edge_clamp", 1, f) != 0;
    g_config.clamp_band = dlss_float(L"clamp_band", 1, 0.02f, 1);
    wchar_t dump[512]{};  // diagnostic, read only (not written back)
    GetPrivateProfileStringW(L"dlss", L"dump_shaders", L"", dump, 512, f);
    g_config.dump_shaders = dump;
    g_config.gpu_timing = GetPrivateProfileIntW(L"diagnostics", L"gpu_timing", g_config.gpu_timing, f) != 0;
    g_config.ui_depth_alignment = GetPrivateProfileIntW(L"dlss", L"ui_depth_alignment", g_config.ui_depth_alignment, f) != 0;
    g_config.velocity16 = GetPrivateProfileIntW(L"dlss", L"velocity16", g_config.velocity16, f) != 0;
    g_config.velocity_cleanup = GetPrivateProfileIntW(L"dlss", L"velocity_cleanup", g_config.velocity_cleanup, f) != 0;
    g_config.force_halton = GetPrivateProfileIntW(L"dlss", L"force_halton", g_config.force_halton, f) != 0;
    g_config.cut_guard = GetPrivateProfileIntW(L"dlss", L"cut_guard", g_config.cut_guard, f) != 0;
    g_config.map_fix = GetPrivateProfileIntW(L"dlss", L"map_fix", g_config.map_fix, f) != 0;
    g_config.encore_uir = GetPrivateProfileIntW(L"encore", L"uir", g_config.encore_uir, f) != 0;
    g_config.encore_menu_detection =
        GetPrivateProfileIntW(L"encore", L"menu_detection", g_config.encore_menu_detection, f) != 0;
    g_config.encore_ui_alpha = GetPrivateProfileIntW(L"encore", L"ui_input", g_config.encore_ui_alpha, f) != 0;
    g_config.encore_menu_suspend = GetPrivateProfileIntW(L"encore", L"menu_suspend", g_config.encore_menu_suspend, f) != 0;
    g_config.encore_menu_coverage = GetPrivateProfileIntW(L"encore", L"menu_coverage", g_config.encore_menu_coverage, f);
    g_config.encore_menu_draws = GetPrivateProfileIntW(L"encore", L"menu_draws", g_config.encore_menu_draws, f);
    g_config.encore_options_detour =
        GetPrivateProfileIntW(L"encore", L"options_detour", g_config.encore_options_detour, f) != 0;
    auto geti = [&](const wchar_t* sec, const wchar_t* key, int def) {
        return static_cast<int>(GetPrivateProfileIntW(sec, key, def, f));
    };
    g_config.skip_hidden_dlaa = geti(L"performance", L"skip_hidden_dlaa", g_config.skip_hidden_dlaa) != 0;
    g_config.stable_menus = geti(L"dlss", L"stable_menus", g_config.stable_menus) != 0;
    // Revision 5: on for everybody, no menu switch any more. Older files hold the old default (off), not a choice.
    g_config.far_shadows = geti(L"ui", L"config_rev", 1) < 5 || geti(L"performance", L"far_shadows", 1) != 0;
    g_config.precise_camera = geti(L"dlss", L"precise_camera", g_config.precise_camera) != 0;
    g_config.whole_strands = geti(L"dlss", L"whole_strands", g_config.whole_strands) != 0;
    g_config.fine_bounced_light = geti(L"dlss", L"fine_bounced_light", g_config.fine_bounced_light) != 0;
    g_config.smooth_grass = geti(L"game_fixes", L"smooth_grass", g_config.smooth_grass) != 0;
    g_config.smooth_water = geti(L"game_fixes", L"smooth_water", g_config.smooth_water) != 0;
    g_config.encore_fg_enabled = geti(L"encore", L"fg_enabled", g_config.encore_fg_enabled) != 0;
    g_config.replace_encore_menu = geti(L"ui", L"replace_encore_menu", g_config.replace_encore_menu) != 0;
    g_config.fg_toggle_key = GetPrivateProfileIntW(L"ui", L"fg_toggle_key", 0, f);
    if (g_config.fg_toggle_key > 0xfe)
        g_config.fg_toggle_key = 0;
    g_config.fps_corner = std::clamp(geti(L"ui", L"fps_corner", 0), 0, 3);
    g_config.hdr_enabled = geti(L"hdr", L"enabled", g_config.hdr_enabled) != 0;
    g_config.hdr_output = geti(L"hdr", L"output", g_config.hdr_output) != 0;
    g_config.hdr_paper_white = std::clamp(geti(L"hdr", L"paper_white", g_config.hdr_paper_white), 80, 500);
    g_config.hdr_menu_white = std::clamp(geti(L"hdr", L"menu_white", g_config.hdr_menu_white), 80, 500);
    const int hdr_peak = geti(L"hdr", L"peak", 0);
    g_config.hdr_peak = hdr_peak <= 0 ? 0 : std::clamp(hdr_peak, 200, 10000);
    g_config.limiter_fps = std::clamp(geti(L"limiter", L"fps", 0), 0, 1000);
    // Revision 2+: the interface uses Delete (RTX Encore's key; Encore runs without its own menu). Keys that competed
    // with RTX Encore's own settings file or belonged to retired experiments are removed: arch_spoof (failed
    // experiment), fg_multiplier (DLSS-G-only override: Encore then presented fewer frames than DLSS-G generated),
    // reflex_mode / fps_limit / vsync and [game] max_fps (now RTX Encore's file and Clarity's own limiter).
    // Revision 4: the menu has no V-Sync control any more (V-Sync is the game's setting, or the NVIDIA driver's):
    // a V-Sync override left in RTX Encore's file is cleared once, at the overlay's first frame.
    g_config.vsync_to_game = geti(L"ui", L"config_rev", 1) < 4;
    if (geti(L"ui", L"config_rev", 1) < 2 && g_config.toggle_key == VK_F8) {
        g_config.toggle_key = VK_DELETE;
        logf("config: menu key moved from F8 to Delete");
    }
    for (const wchar_t* k : {L"arch_spoof", L"unlock_mfg", L"fg_multiplier", L"reflex_mode", L"fps_limit", L"vsync"})
        WritePrivateProfileStringW(L"encore", k, nullptr, f);
    WritePrivateProfileStringW(L"game", nullptr, nullptr, f);
    WritePrivateProfileStringW(L"general", L"native_aa", nullptr, f);  // the game's own setting now
    WritePrivateProfileStringW(L"dlss", L"preset", nullptr, f);        // always E now
    for (const wchar_t* k : {L"dlaa_motion_blur", L"dlss_motion_blur"})  // the game's own option decides
        WritePrivateProfileStringW(L"dlss", k, nullptr, f);
    WritePrivateProfileStringW(L"dlss", L"new_model", nullptr, f);     // v2.3.1 only
    WritePrivateProfileStringW(L"limiter", L"target", nullptr, f);  // one control now
    logf("config: %ls: mode %d, output %s, preset %d, velocity16 %d, velocity_cleanup %d, force_halton %d, cut_guard %d, "
         "map_fix %d, encore uir %d menu_detection %d ui_input %d menu_suspend %d menu_coverage %d menu_draws %d options_detour %d", f,
         g_config.mode, g_config.output ? "dlss" : "game", g_config.dlss_preset, g_config.velocity16,
         g_config.velocity_cleanup, g_config.force_halton, g_config.cut_guard, g_config.map_fix, g_config.encore_uir,
         g_config.encore_menu_detection, g_config.encore_ui_alpha, g_config.encore_menu_suspend,
         g_config.encore_menu_coverage, g_config.encore_menu_draws, g_config.encore_options_detour);
    logf("config: edge_clamp %d clamp_band %.3f sky_depth %g sky_bias %.2f", g_config.edge_clamp, g_config.clamp_band,
         g_config.sky_depth, g_config.sky_bias);
    config_save();
}

void config_save() {
    if (g_path.empty())
        return;
    const wchar_t* f = g_path.c_str();
    WritePrivateProfileStringW(L"general", L"mode", std::to_wstring(g_config.mode).c_str(), f);
    WritePrivateProfileStringW(L"general", L"output", std::to_wstring(g_config.output).c_str(), f);
    WritePrivateProfileStringW(L"ui", L"toggle_key", std::to_wstring(g_config.toggle_key).c_str(), f);
    WritePrivateProfileStringW(L"ui", L"show_on_start", g_config.show_on_start ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"ui", L"show_fps", g_config.show_fps ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"ui", L"start_hint", g_config.start_hint ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"quality", std::to_wstring(g_config.dlss_quality).c_str(), f);
    WritePrivateProfileStringW(L"dlss", L"mip_bias", g_config.mip_bias ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"mip_bias_offset", std::to_wstring(g_config.mip_bias_offset).c_str(), f);
    WritePrivateProfileStringW(L"dlss", L"coarse_shadow_noise", g_config.coarse_shadow_noise ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"temporal_shadow_noise", g_config.temporal_shadow_noise ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"edge_clamp", g_config.edge_clamp ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"diagnostics", L"gpu_timing", g_config.gpu_timing ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"ui_depth_alignment", g_config.ui_depth_alignment ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"velocity16", g_config.velocity16 ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"velocity_cleanup", g_config.velocity_cleanup ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"force_halton", g_config.force_halton ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"cut_guard", g_config.cut_guard ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"dlss", L"map_fix", g_config.map_fix ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"encore", L"uir", g_config.encore_uir ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"encore", L"menu_detection", g_config.encore_menu_detection ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"encore", L"ui_input", g_config.encore_ui_alpha ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"encore", L"menu_suspend", g_config.encore_menu_suspend ? L"1" : L"0", f);
    WritePrivateProfileStringW(L"encore", L"menu_coverage", std::to_wstring(g_config.encore_menu_coverage).c_str(), f);
    WritePrivateProfileStringW(L"encore", L"menu_draws", std::to_wstring(g_config.encore_menu_draws).c_str(), f);
    WritePrivateProfileStringW(L"encore", L"options_detour", g_config.encore_options_detour ? L"1" : L"0", f);
    auto puti = [&](const wchar_t* sec, const wchar_t* key, int v) {
        WritePrivateProfileStringW(sec, key, std::to_wstring(v).c_str(), f);
    };
    puti(L"performance", L"skip_hidden_dlaa", g_config.skip_hidden_dlaa);
    puti(L"dlss", L"stable_menus", g_config.stable_menus);
    puti(L"performance", L"far_shadows", g_config.far_shadows);
    puti(L"dlss", L"precise_camera", g_config.precise_camera);
    puti(L"dlss", L"whole_strands", g_config.whole_strands);
    puti(L"dlss", L"fine_bounced_light", g_config.fine_bounced_light);
    puti(L"game_fixes", L"smooth_grass", g_config.smooth_grass);
    puti(L"game_fixes", L"smooth_water", g_config.smooth_water);
    puti(L"encore", L"fg_enabled", g_config.encore_fg_enabled);
    puti(L"ui", L"replace_encore_menu", g_config.replace_encore_menu);
    puti(L"ui", L"fg_toggle_key", static_cast<int>(g_config.fg_toggle_key));
    puti(L"ui", L"fps_corner", g_config.fps_corner);
    puti(L"limiter", L"fps", g_config.limiter_fps);
    puti(L"hdr", L"enabled", g_config.hdr_enabled);
    puti(L"hdr", L"output", g_config.hdr_output);
    puti(L"hdr", L"paper_white", g_config.hdr_paper_white);
    puti(L"hdr", L"menu_white", g_config.hdr_menu_white);
    puti(L"hdr", L"peak", g_config.hdr_peak);
    puti(L"ui", L"config_rev", 5);
}

}  // namespace kc
