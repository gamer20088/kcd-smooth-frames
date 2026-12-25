#pragma once
#include <d3d11.h>

#include <cstdint>
#include <string>

// Experimental: HUD-less image and UI color/alpha layer for RTX Encore 2.5.0's DX11 present route, so DLSS-G runs
// UI recomposition (UIR) instead of interpolating the interface with the scene.
//
// Evidence (static analysis of the installed VERSION.dll, build "quality-strict-shadow-stock", PE timestamp
// 0x6AFD7776; RVAs below; see docs/UIR-ANALYSIS.md):
//   - 0x200E0 copies the present-route guides and tags them with slSetTagForFrame: arg 3 = depth/motion guides,
//     arg 4 = an ID3D12Resource tagged as kBufferTypeHUDLessColor (2) when non-null. The D3D11 present trial
//     (0x1CF20) passes `xor r9d,r9d` at 0x1D2F6.
//   - 0x1F6E0 builds the present-route sl::DLSSGOptions (v5) with enableUserInterfaceRecomposition (+0x70) = eFalse
//     and calls slDLSSGSetOptions through the pointer at RVA 0x1201E70.
//   - NGX (nvsdk_ngx_defs_dlssg.h): "For UIR frame generation, both HUDless and one of UI or UIAlpha must be
//     provided." 0x200E0 tags no UI layer, so we tag kBufferTypeUIColorAndAlpha (23) ourselves through Encore's
//     slSetTagForFrame pointer (RVA 0x1201E58), with Encore's frame token and viewport.
// Only applied when every byte relied on matches that build. VERSION.dll on disk is never modified.
namespace kc::encore_uir {

// Init thread, after MinHook is initialized. Returns false (and does nothing) if Encore is missing or differs.
bool install();
bool active();
// Encore's two IDXGIFactory::CreateSwapChain (build 2.5.0 as analysed): returns the one of the factory object it hands
// out; *replacement: the one it makes DXGI's own function jump to. *loaded: Encore is there, whatever its build.
void* game_create_swap_chain(bool* loaded, void** replacement);
// [encore] menu_detection: add DLSSGFlags::eEnableFullscreenMenuDetection to the present-route options.
void set_menu_detection(bool on);
// [encore] ui_input: alpha = tag kBufferTypeUIAlpha (R8, NVIDIA's preferred input) instead of UIColorAndAlpha.
void set_ui_alpha_only(bool on);
bool ui_alpha_only();
// Render thread: suspend (options mode eOff, resources retained) or resume frame generation, e.g. for menus.
void set_fg_suspended(bool on);
// [encore] uir: false = keep only the options wrapper (menu suspension); no HUD-less/UI inputs, UIR left as Encore sets it.
void set_inputs(bool on);
// [encore] options_detour: true = MinHook slDLSSGSetOptions in place; false = swap Encore's pointer to it (Encore then
// admits this DLL as the DLSS-G wrapper with a 2x ceiling; fallback only).
void set_options_detour(bool on);
// [encore] fg_enabled: Clarity's on/off switch for frame generation (render thread). Off = the same suspension as
// game menus (options mode eOff, resources kept), independent of it.
void set_fg_enabled(bool on);
bool fg_enabled();

// Hidden DLAA (render thread): while true, our D3D11 DLSS evaluations still pass through Encore's hook (it captures
// the motion vectors and depth) but the DLSS inference itself is skipped. ensure_sr_passthrough() before each call;
// false = not available (then the inference runs as usual).
bool ensure_sr_passthrough();
void set_skip_sr_inference(bool on);
uint64_t sr_inferences_skipped();

// Render thread, once per frame (Encore menu state in recovery mode, diagnostics).
void on_frame();

constexpr DXGI_FORMAT kUiFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // premultiplied UI color + coverage alpha

// Render thread (D3D11 immediate context), once per frame in this order:
//   copy_hudless: `src` is the final image before the first interface draw. Returns an owned SRV for D3D11
//                 UI closure when the shared slot supports that view. The render thread uses it before finish_frame.
//   finish_frame: `ui` is the UI layer (kUiFormat, or R8_UNORM alpha with ui_alpha_only, same size); signals the
//                 shared fence for the present route.
ID3D11ShaderResourceView* copy_hudless(ID3D11DeviceContext* ctx, ID3D11Resource* src);
void finish_frame(ID3D11DeviceContext* ctx, ID3D11Resource* ui);
// Instead of copy_hudless (native HDR): the shared HUD-less texture to draw into this frame, or null. Not AddRef'd.
ID3D11Texture2D* begin_hudless(ID3D11DeviceContext* ctx, UINT w, UINT h, DXGI_FORMAT f);
// Render thread: our menu is in this frame but not in its UI layer (withholds HUD-less/UI inputs; never suspends FG).
void set_overlay_open(bool open);

// Track RTX Encore's own menu state (withhold the UI inputs while it is drawn); on while its module is attached.
void set_track_encore_menu(bool on);
// Skips RTX Encore's 7 s "RTX Encore | <key> opens the menu" startup banner (in memory, analysed 2.5.0 build only).
bool hide_startup_banner();
// rtx-encore.jsonc next to Encore's version.dll (empty before install).
const std::wstring& jsonc_path();

// Read-only frame generation state for Clarity's UI (any thread).
struct FgStats {
    bool active = false;        // integration active (exact Encore 2.5.0)
    bool suspended = false;     // not generating (either reason below)
    bool menu_paused = false;   // paused for a game menu, map or loading screen
    bool user_off = false;      // turned off in Clarity's interface
    bool encore_menu = false;   // Encore's own menu is open
    bool overlay = false;       // Clarity's overlay holds back the UI inputs
    int runtime_max = 0;        // Encore's runtime multiplier ceiling
    unsigned generated_per_frame = 0, generated_max = 0;  // DLSS-G MultiFrameCount of the last evaluation
    uint64_t evaluations = 0;   // DLSS-G evaluations so far (one per generated frame)
};
FgStats fg_stats();

// What Encore's DX11 present route will request now, read from Encore's own state (not its file). Mirrors its
// multiplier request callback 0x115830 (installed at 0x11E7C88 by the menu module): the requested factor is
// clamp(multiplier, 1, 6), except 2 whenever frameGeneration.mode is "game" (0x11C8A4C),
// keyboardShortcuts.disableKeybinds is set (0x183A0D6) or mode is dynamic (0x18347BA, which adapts on its own).
struct RequestGate {
    bool known = false;          // guard bytes matched (exact Encore 2.5.0 callback)
    int multiplier = 0;          // Encore's live fixed multiplier (0x11C89A0)
    int requested = 0;           // factor the present route will ask DLSS-G for
    bool shortcuts_off = false;  // disableKeybinds in force: requests pinned at 2x
    bool game_mode = false;
    bool dynamic = false;
};
RequestGate request_gate();

}  // namespace kc::encore_uir
