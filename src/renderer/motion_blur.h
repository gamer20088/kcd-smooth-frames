#pragma once
#include <d3d11.h>

// Motion blur drawn on the finished DLSS picture, at the output resolution.
//
// The game's own blur runs before the upscaler, in the scene's sub-rect, where its passes break; it is off below 100%
// scale. This is the same filter (the engine's MotionBlur technique: tile maximum, neighbourhood maximum, depth-aware
// gather; same shutter speed and limits) built from the motion vectors DLSS gets. The game's own passes are not touched.
// Drawing the blur after the upscaler: idea by mrtaxerman (kcd1-dlss 2.0).
namespace kc::motion_blur {

struct Inputs {
    ID3D11ShaderResourceView* colour;     // DLSS output, linear float, w x h
    ID3D11ShaderResourceView* motion;     // motion vectors in units of the whole texture, scene in rw x rh
    ID3D11ShaderResourceView* depth;      // reversed Z, same layout
    ID3D11ShaderResourceView* velocity;   // the engine's object velocity (x = 0: none)
    UINT render_width, render_height, width, height;
    float near_z;                         // metres = near_z / depth
};

// Render thread, once per source frame: the frame time.
void on_present();
// The blurred picture, or null (nothing drawn: show `colour`). Changes compute shader state only (StateBackup held).
ID3D11ShaderResourceView* draw(ID3D11DeviceContext* ctx, const Inputs& in);

}  // namespace kc::motion_blur
