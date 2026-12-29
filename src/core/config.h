#pragma once
#include <windows.h>

#include <string>

namespace kc {

// kcd_clarity.ini next to the DLL. Missing keys get defaults; the file is written back on load
// so every setting is visible to the user.
struct Config {
    int mode = 1;              // [general] mode: 0 = off (stock game), 1 = feed motion vectors + depth through DLSS
    int output = 1;            // [general] output: 0 = keep the game's own AA image (SMAA 2TX) on screen,
                               //                   1 = show the DLAA image instead
    UINT toggle_key = VK_DELETE;  // [ui] toggle_key: the one key for the interface (Delete, as RTX Encore's own)
    bool show_on_start = false;
    bool show_fps = false;
    bool start_hint = true;    // [ui] start_hint: "Press <menu key> for KCD Smooth Frames" for a few seconds at launch
    int dlss_quality = 1;      // 0 DLAA, 1 Quality, 2 Balanced, 3 Performance, 4 Ultra Performance
    bool mip_bias = true;
    float mip_bias_offset = 0.0f;
    float sky_bias = 0.0f;  // [dlss] sky_bias: DLSS bias-current-colour on the sky, 0-1 (experiment, read only)
    float sky_depth = 1e-4f;  // [dlss] sky_depth: reprojection depth of the sky's motion vectors (0 = former 1e-6)
    bool coarse_shadow_noise = true;
    bool temporal_shadow_noise = true;
    bool edge_clamp = true;
    float clamp_band = 1.0f;  // [dlss] clamp_band: edge clamp band beyond the sub-rect, fraction of the texture (read only)
    std::wstring dump_shaders;  // [dlss] dump_shaders: DXBC hashes to write out (diagnostic, read only, empty = off)
    bool gpu_timing = true;  // [diagnostics] gpu_timing: per-segment GPU timestamps for the F8 statistics
    bool ui_depth_alignment = true;
    int dlss_preset = 5;       // NGX render preset: always E (CNN), the best one for this game; not a setting
    bool velocity16 = true;    // [dlss] velocity16: object motion vectors at 16 bits (restart to change)
    bool velocity_cleanup = true;  // [dlss] velocity_cleanup: camera motion on occluders (velocity_mask)
    bool force_halton = true;  // [dlss] force_halton: r_AntialiasingTAAPattern 8, only while output = 1
    bool cut_guard = true;     // [dlss] cut_guard: zero the motion vectors on camera cuts
    bool map_fix = true;       // [dlss] map_fix: zero motion vectors to Encore on map/menu frames
    bool encore_uir = true;    // [encore] uir: experimental HUD-less image + UI recomposition on Encore 2.5.0's
                               //               DX11 present route (encore/encore_uir.h); 0 = no inputs to DLSS-G
                               //               (with menu_suspend = 0 as well: previous behaviour)
    bool encore_menu_detection = true;  // [encore] menu_detection: DLSS-G full-screen menu detection (needs uir)
    bool encore_ui_alpha = false;  // [encore] ui_input: 0 = UI color+alpha, 1 = UI alpha only (kBufferTypeUIAlpha)
    bool encore_menu_suspend = true;  // [encore] menu_suspend: no frame generation without 3D scene / in menus
    int encore_menu_coverage = 50;    // [encore] menu_coverage: interface coverage (%) that counts as a menu
    bool encore_options_detour = true;  // [encore] options_detour: 1 = detour slDLSSGSetOptions inside sl.dlss_g so
                                        //   Encore keeps sl.dlss_g as its wrapper (6x ceiling); 0 = old pointer swap
    int encore_menu_draws = 0;        // [encore] menu_draws: interface draws per frame that count as a menu (0 = off)
    bool skip_hidden_dlaa = true;     // [performance] skip_hidden_dlaa: no DLSS inference while its image is not shown
    bool far_shadows = false;         // [performance] far_shadows: far sun shadows redrawn less often (game/far_shadows.h)
    bool stable_menus = true;         // [dlss] stable_menus: pause-menu backgrounds without DLSS shimmer
    bool dlaa_motion_blur = true;     // [dlss] dlaa_motion_blur: keep the game's motion blur under DLAA
    int dlss_motion_blur = -1;        // [dlss] dlss_motion_blur: blur on the DLSS image, -1 = as the game's option
    bool precise_camera = true;       // [dlss] precise_camera: camera vectors in double precision (camera_motion.h)
    bool whole_strands = true;        // [dlss] whole_strands: hair and beards move with the head
    bool fine_bounced_light = true;   // [dlss] fine_bounced_light: SVOGI buffer not shrunk by DLSS (bounced_light.h)
    bool smooth_grass = true;         // [game_fixes] smooth_grass: grass at the full frame rate (smooth_world.h)
    bool smooth_water = true;         // [game_fixes] smooth_water: ripples at the full frame rate (smooth_world.h)
    bool encore_fg_enabled = true;    // [encore] fg_enabled: frame generation on (Clarity's switch)
    bool replace_encore_menu = true;  // [ui] replace_encore_menu: 1 = RTX Encore runs as an invisible backend (no menu,
                                      //   overlay or shortcuts; encore/backend.h); 0 = recovery: Encore's UI back
    UINT fg_toggle_key = 0;           // [ui] fg_toggle_key: frame generation on/off (0 = none)
    int fps_corner = 0;               // [ui] fps_corner: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right
    int limiter_fps = 0;              // [limiter] fps: frames on screen per second (presented with FG), 0 = off
    bool hdr_enabled = false;         // [hdr] enabled: native HDR highlights, live (hooks/hdr_output.h)
    bool hdr_output = true;           // [hdr] output: HDR10 output whenever Windows HDR is on; 0 = never (recovery)
    int hdr_paper_white = 200;        // [hdr] paper_white: nits of SDR white (interface, sunlit paper)
    int hdr_menu_white = 200;         // [hdr] menu_white: nits of white in the interface (menus, inventory, map, HUD)
    int hdr_peak = 0;                 // [hdr] peak: brightest highlight in nits, 0 = what the display reports
    bool vsync_to_game = false;       // not saved: config_rev < 4 at load, clear the old V-Sync override once
};

float render_scale_for(int quality);
Config& config();
void config_load(const std::wstring& path);
void config_save();

}  // namespace kc
