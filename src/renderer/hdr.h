#pragma once
#include <d3d11.h>

#include <cstdint>

// Native HDR10 output: image side (the swap chain side is hooks/hdr_output.h).
//
// The game's pipeline stays 8-bit and unchanged: it draws into a stand-in back buffer. What the tone mapper throws away
// is recomputed next to it and added back at the end:
//   1. after_tonemap: right after the engine's HDRFinalScenePS draw, the same draw again with our pixel shader. It
//      rebuilds the exposed scene colour x from the same inputs and extends the film curve above a knee. The part
//      above the 8-bit image is stored as "excess" E (linear, 1.0 = paper white), with the image's luminance in alpha.
//   2. taa_dlss adds E to the DLSS input, so highlights go through DLSS with the scene.
//   3. present: final 8-bit image F (scene H + interface with opacity a) plus the scene's part above it, weighted by
//      (1 - a); then BT.2020 / PQ into the real back buffer.
namespace kc::hdr {

struct Settings {
    float paper_white = 200.0f;  // nits of SDR white in the scene (sunlit paper)
    float ui_white = 200.0f;     // nits of white in the interface; frames without a 3D scene (map, title) as a whole
    float peak = 1000.0f;        // nits, resolved (never 0)
    bool highlights = true;      // the HDR switch, live. Off: the 8-bit image alone, nothing above paper white
};
Settings& settings();

// Compiles the shaders once (no device needed); any thread, a second caller waits. False = HDR must stay off.
bool prepare();
// The game's swap chain is HDR10 and the game draws into the stand-in back buffer.
void set_active(bool on);
bool active();

// Tone mapper detection at shader creation (HDRFinalScenePS without MSAA).
enum class ToneMap : uint8_t { None = 0, LegacyExposure, EvExposure };
ToneMap classify_ps(const void* code, SIZE_T size);

using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
// Render thread, hook re-entrancy guard held, right after the engine's tone mapping draw with its state still bound.
void after_tonemap(ID3D11DeviceContext* ctx, ToneMap kind, UINT count, UINT start, DrawFn draw);
// This frame's excess for a scene target of w x h, or null (SDR, or no tone mapping this frame). Not AddRef'd.
ID3D11ShaderResourceView* excess(UINT w, UINT h);

// Which image is on screen this frame: DLSS output (linear float) or the engine's own (null).
void on_scene_image(ID3D11ShaderResourceView* dlss_output);
// End of frame, before set_layers: false = this frame shows no 3D scene although one would have been noticed (map).
void set_scene(bool on);
float ui_gain();  // the interface's brightness as a factor on sRGB-encoded values, 1 = as the scene
void on_scene_unavailable();  // the shown image matches neither: no highlights this frame

// End of frame: H (8-bit scene before the interface) and the interface opacity. Views stay valid until present().
void set_layers(ID3D11ShaderResourceView* hudless, ID3D11ShaderResourceView* ui_alpha);

// Draws our menu into an RGBA16F image holding sRGB-encoded values where 1.0 is paper white.
using OverlayFn = void (*)(ID3D11DeviceContext*, ID3D11Resource*);
// The HUD-less image as it will be shown (HDR10) into `dst` (R10G10B10A2), for frame generation. shade: draws what our
// menu puts over the whole scene; may be null.
bool write_hudless(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, OverlayFn shade = nullptr);
// F (stand-in back buffer) -> real back buffer. overlay may be null. Ends the frame's HDR state.
bool present(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* final_srv, ID3D11Texture2D* back_buffer,
             OverlayFn overlay);

struct Status {
    uint64_t tonemaps = 0, dlss_frames = 0, engine_frames = 0, flat_frames = 0, hudless_frames = 0, failures = 0;
};
const Status& status();
}  // namespace kc::hdr
