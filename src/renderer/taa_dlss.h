#pragma once
#include <d3d11.h>

#include <cstdint>

#include "hooks/d3d11_hooks.h"

// Runs at the engine's TAA resolve draw (PostAA_PS, SMAA 2TX), before the scene is composed with the native-resolution HUD.
//
// At that draw the engine has bound everything DLSS needs (kcd-re db/notes/10-taa.md, 30-frame.md):
//   _tex4 current frame (after SMAA), PostAA_DepthTex device depth, _tex3 object velocity,
//   mReprojection (current uv+depth -> previous clip) in the PS constant buffer, RTV = TAA output.
// We build full-screen motion vectors exactly like PostAA_PS does (camera reprojection where no object velocity)
// and evaluate DLAA with them. RTX Encore reads the motion vectors and depth from that NGX call for its frame
// generation ("Using Game Vectors").
//
// Output::Game (default): the DLAA result is discarded and the engine's own TAA draw runs as usual, so the image on
//                         screen is the game's SMAA 2TX.
// Output::Dlss:           DLAA or DLSS SR replaces the engine's TAA output.
namespace kc::taa_dlss {

enum class Mode { Off = 0, On = 1 };
enum class Output { Game = 0, Dlss = 1 };

struct Settings {
    Mode mode = Mode::On;
    Output output = Output::Game;
    float render_scale = 1.0f;
    bool mip_bias = true;
    float mip_bias_offset = 0.0f;
    bool coarse_shadow_noise = true;
    bool temporal_shadow_noise = true;
    bool force_halton = true;   // r_AntialiasingTAAPattern 8 (Halton 2,3) while output = Dlaa
    bool cut_guard = true;      // zero the motion vectors on camera cuts (most of the screen jumps at once)
    bool map_fix = true;        // zero motion vectors to Encore on frames without a 3D scene (map, menus)
    bool jitter_flip_x = true;  // confirmed in game 2026-10-15: DLSS jitter = (-x, +y) of gRenDev+0xF20
    bool jitter_flip_y = false;
    bool mv_flip_x = false;
    bool mv_flip_y = false;
    int depth_mode = 0;         // 0 = from r_ReverseDepth, 1 = normal, 2 = inverted
    // Performance: when the DLSS image is not shown (native AA, map/menu frames, stable menus) the DLSS call still
    // runs, because RTX Encore takes the motion vectors and depth from it, but the inference is skipped underneath
    // Encore's hook (encore_uir::set_skip_sr_inference).
    bool skip_hidden_dlaa = true;
    // Pause-menu backgrounds: KCD blurs them with its gather DOF before the anti-aliasing resolve, so DLSS has to
    // resolve the blur's per-frame noise and the trees behind the menu shimmer. While the pause-menu blur is drawn and
    // a menu covers the scene: DLAA shows the game's own TAA (made for that blur), DLSS SR holds the jitter still.
    bool stable_menus = true;
    bool dlaa_motion_blur = true;  // keep the game's motion blur under DLAA (it is always off below 100%)
    int dlss_motion_blur = -1;     // below 100%: our blur on the DLSS image. 0/1, -1 = as the game's motion blur option
    bool precise_camera = true;    // camera vectors from a double-precision matrix (renderer/camera_motion.h)
    bool whole_strands = true;     // hair and beards move with the head (whole_velocity in kPrepareCS)
    // Reversed-Z depth the sky / far plane is reprojected at for its motion vectors ([dlss] sky_depth; 0 = 1e-6, the
    // former behaviour that left half the sky with zero vectors). See kPrepareCS.
    float sky_depth = 1e-4f;
    // Experiment ([dlss] sky_bias, 0 = off): DLSS bias-current-colour mask value on sky pixels (reversed Z depth 0),
    // against ghost trails of drifting clouds, which have no motion vectors.
    float sky_bias = 0.0f;
};

struct Status {
    bool shaders_ready = false;
    bool resources_ready = false;
    bool last_ok = false;
    const char* last_error = "";
    UINT render_width = 0, render_height = 0, target_width = 0, target_height = 0;
    float jitter_x = 0, jitter_y = 0;  // pixels, as passed to DLSS
    int reverse_depth = -1;            // CV_r_ReverseDepth
    uint64_t frames = 0;
    bool inference_skipped = false;    // last DLSS call: inference skipped (image not shown)
    bool menu_stabilized = false;      // last frame: stable-menu handling active
    uint64_t skipped_calls = 0;        // DLSS calls whose inference was skipped
};

Settings& settings();
const Status& status();
void request_reset();
bool motion_blur_on();  // the blur below 100% render scale is wanted

// Render thread, from the Draw hook while the TAA shader is bound. Returns true if the engine's draw must be
// skipped (our DLAA image was written instead).
bool on_taa_draw(ID3D11DeviceContext* ctx, const d3d11::TaaShader& taa);
// Engine render thread, once per source frame.
void on_present();
// Render thread, at the start of the engine's CD3D9Renderer::RT_EndFrame: the map fix.
void on_end_frame();
// Render thread, after on_end_frame: whether the frame just ended drew the 3D scene (a TAA draw).
bool scene_last_frame();
float requested_render_scale();

}  // namespace kc::taa_dlss
