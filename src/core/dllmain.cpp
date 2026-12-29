// Entry point. DllMain only sets up the dinput8.dll proxy and starts init_thread; everything else
// runs there, outside the loader lock.
//
// Why dinput8.dll: WHGame.dll imports DirectInput8Create, and the loader searches the application folder
// (Bin\Win64) before System32, so our copy there is loaded together with WHGame.dll.
//
// Timing: the game LoadLibrary's d3d11.dll itself when the renderer starts; DXGI hooks wait for that.
// WHGame.dll is mapped by then, so its symbols are resolved at the same point.
#include <windows.h>

#include <MinHook.h>

#include <string>

#include "core/config.h"
#include "core/crash.h"
#include "core/log.h"
#include "core/nv_drs.h"
#include "core/proxy.h"
#include "core/state.h"
#include "core/thread_freeze.h"
#include "encore/backend.h"
#include "encore/encore_config.h"
#include "encore/encore_uir.h"
#include "renderer/frame_limiter.h"
#include "game/blur_switch.h"
#include "game/bounced_light.h"
#include "game/far_shadows.h"
#include "game/menu_page.h"
#include "game/smooth_world.h"
#include "game/symbols.h"
#include "game/renderer.h"
#include "renderer/canary.h"
#include "renderer/gpu_timing.h"
#include "renderer/hdr.h"
#include "hooks/d3d11_hooks.h"
#include "hooks/hdr_output.h"
#include "hooks/present.h"
#include "renderer/hudless.h"
#include "renderer/shader_dump.h"
#include "renderer/taa_dlss.h"
#include "renderer/velocity_format.h"
#include "renderer/velocity_mask.h"

namespace kc {

static HMODULE g_self;
static State g_state;

State& state() { return g_state; }

static std::wstring self_dir() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(g_self, path, MAX_PATH);
    std::wstring s(path, n);
    return s.substr(0, s.find_last_of(L"\\/") + 1);
}

static bool is_game_process() {
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path, n);
    std::wstring name = s.substr(s.find_last_of(L"\\/") + 1);
    return _wcsicmp(name.c_str(), L"KingdomCome.exe") == 0;
}

// DPI awareness, set from DllMain before the game creates its window (dinput8.dll loads with WHGame.dll).
// Same effect as Windows' "Override high DPI scaling: Application" (HIGHDPIAWARE): at a display scale above
// 100 % a DPI-unaware game is scaled by Windows and gets scaled mouse coordinates, so its menus miss clicks.
// That setting is stored per exe path and is lost when the game moves; this does not depend on it.
// Only user32 already in the process is used (no LoadLibrary under the loader lock). Logged later by init_thread.
static const char* g_dpi_result = "not attempted";
static DWORD g_dpi_error;

static void make_dpi_aware() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) {
        g_dpi_result = "skipped (user32 not loaded yet)";
        return;
    }
    using GetCtxFn = DPI_AWARENESS_CONTEXT(WINAPI*)();
    using SetCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    using AwarenessFn = DPI_AWARENESS(WINAPI*)(DPI_AWARENESS_CONTEXT);
    auto get_ctx = reinterpret_cast<GetCtxFn>(GetProcAddress(user32, "GetThreadDpiAwarenessContext"));
    auto set_ctx = reinterpret_cast<SetCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    auto awareness = reinterpret_cast<AwarenessFn>(GetProcAddress(user32, "GetAwarenessFromDpiAwarenessContext"));
    if (get_ctx && awareness && awareness(get_ctx()) != DPI_AWARENESS_UNAWARE) {
        g_dpi_result = "already DPI-aware (Windows compatibility setting or manifest)";
        return;
    }
    if (set_ctx) {
        if (set_ctx(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE)) {
            g_dpi_result = "set to system DPI-aware";
        } else {
            g_dpi_error = GetLastError();
            g_dpi_result = "SetProcessDpiAwarenessContext failed";
        }
        return;
    }
    using SetAwareFn = BOOL(WINAPI*)();
    auto set_aware = reinterpret_cast<SetAwareFn>(GetProcAddress(user32, "SetProcessDPIAware"));
    g_dpi_result = set_aware && set_aware() ? "set to system DPI-aware (SetProcessDPIAware)" : "could not be set";
}

// Wine (and so Proton) exports wine_get_version from its ntdll; Windows doesn't.
static std::string wine_version() {
    using Fn = const char*(__cdecl*)();
    auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"));
    return fn ? fn() : "";
}

static DWORD WINAPI init_thread(LPVOID) {
    std::wstring dir = self_dir();
    g_state.mod_dir = dir;
    log_open(dir + L"kcd_clarity.log");
    logf("KCD Smooth Frames %s (kcd-clarity), pid %lu", KC_VERSION, GetCurrentProcessId());
    if (g_dpi_error)
        logf("dpi: %s (error %lu)", g_dpi_result, g_dpi_error);
    else
        logf("dpi: %s", g_dpi_result);
    g_state.wine_version = wine_version();
    if (!g_state.wine_version.empty())
        logf("running under Wine %s (Proton)", g_state.wine_version.c_str());
    config_load(dir + L"kcd_clarity.ini");
    taa_dlss::settings().mode = static_cast<taa_dlss::Mode>(config().mode);
    taa_dlss::settings().output = static_cast<taa_dlss::Output>(config().output);
    taa_dlss::settings().render_scale = render_scale_for(config().dlss_quality);
    taa_dlss::settings().mip_bias = config().mip_bias;
    taa_dlss::settings().mip_bias_offset = config().mip_bias_offset;
    taa_dlss::settings().sky_depth = config().sky_depth;
    taa_dlss::settings().sky_bias = config().sky_bias;
    taa_dlss::settings().coarse_shadow_noise = config().coarse_shadow_noise;
    taa_dlss::settings().temporal_shadow_noise = config().temporal_shadow_noise;
    canary::settings().clamp = config().edge_clamp;
    canary::settings().clamp_band = config().clamp_band;
    shader_dump::configure(dir, config().dump_shaders.c_str());
    gpu_timing::set_enabled(config().gpu_timing);
    taa_dlss::settings().force_halton = config().force_halton;
    taa_dlss::settings().cut_guard = config().cut_guard;
    taa_dlss::settings().map_fix = config().map_fix;
    taa_dlss::settings().skip_hidden_dlaa = config().skip_hidden_dlaa;
    taa_dlss::settings().stable_menus = config().stable_menus;
    taa_dlss::settings().precise_camera = config().precise_camera;
    taa_dlss::settings().whole_strands = config().whole_strands;
    bounced_light::set_on(config().fine_bounced_light);
    velocity_format::set_enabled(config().velocity16);
    velocity_mask::set_enabled(config().velocity_cleanup);

    thread_freeze::install(dir);
    if (MH_Initialize() != MH_OK) {
        logf("MH_Initialize failed");
        return 0;
    }

    ULONGLONG start = GetTickCount64();
    while (!GetModuleHandleW(L"d3d11.dll"))
        Sleep(20);
    logf("d3d11.dll loaded after %llu ms", GetTickCount64() - start);

    sym::resolve_all();
    g_state.game_base = sym::status().module_base;
    g_state.game_timestamp = sym::status().module_timestamp;
    far_shadows::set_on(config().far_shadows);
    far_shadows::install(reinterpret_cast<uint8_t*>(GetModuleHandleW(L"WHGame.dll")));
    blur_switch::install(reinterpret_cast<uint8_t*>(GetModuleHandleW(L"WHGame.dll")));
    if (config().mode && sym::status().known_build)
        menu_page::install(reinterpret_cast<uint8_t*>(GetModuleHandleW(L"WHGame.dll")));  // before the game loads its menus
    // Before game::install_hooks: the water part compares the engine functions it calls with the stock code.
    if (config().mode && sym::status().known_build)
        smooth_world::install(reinterpret_cast<uint8_t*>(GetModuleHandleW(L"WHGame.dll")), config().smooth_grass,
                              config().smooth_water);

    // Experimental: only if Encore 2.5.0 is the exact analysed build; otherwise nothing below changes.
    encore_uir::set_menu_detection(config().encore_menu_detection);
    encore_uir::set_ui_alpha_only(config().encore_ui_alpha);
    hudless::set_menu_suspend(config().encore_menu_suspend, config().encore_menu_coverage / 100.0f,
                              static_cast<UINT>(config().encore_menu_draws));
    // uir = 0 with menu_suspend = 1: interface capture only feeds menu detection; DLSS-G keeps estimating the UI itself.
    encore_uir::set_inputs(config().encore_uir);
    encore_uir::set_fg_enabled(config().encore_fg_enabled);
    encore_uir::set_options_detour(config().encore_options_detour);
    // First: the game must not get a swap chain before this is in place.
    hdr_output::install({config().hdr_output && config().mode != 0, config().hdr_enabled, config().hdr_paper_white,
                         config().hdr_menu_white, config().hdr_peak},
                        (dir + L"kcd_clarity.ini").c_str());
    const bool encore_inputs =
        config().mode && (config().encore_uir || config().encore_menu_suspend) && encore_uir::install();
    hudless::set_enabled(encore_inputs || hdr::active());  // HDR turns it on as well, when the game's window appears
    encore_config::set_path(encore_uir::jsonc_path());
    encore::init(config().replace_encore_menu);  // RTX Encore as an invisible backend (encore/backend.h)
    frame_limiter::configure(config().limiter_fps);

    g_state.hooks_installed = install_present_hooks();
    install_end_frame_hook();
    if (d3d11::install())
        game::install_hooks();  // before the game creates its shaders
    hdr_output::hooks_done();
    if (hdr_output::requested())
        hdr::prepare();  // compiles shaders: after every hook that must be in place before the game's window
    nv_drs::load(L"KingdomCome.exe");  // NVIDIA driver profile, read only (menu and log); after the hooks
    // Installed last: the game may raise and handle its own exceptions during startup.
    install_crash_logger();
    logf("crash logger installed");
    return 0;
}

}  // namespace kc

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        kc::g_self = instance;
        DisableThreadLibraryCalls(instance);
        if (!kc::proxy_load())
            return FALSE;
        if (kc::is_game_process()) {
            kc::make_dpi_aware();
            HANDLE t = CreateThread(nullptr, 0, kc::init_thread, nullptr, 0, nullptr);
            if (t)
                CloseHandle(t);
        }
    }
    return TRUE;
}
