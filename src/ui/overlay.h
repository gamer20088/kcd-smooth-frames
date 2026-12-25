#pragma once
#include <d3d11.h>
#include <dxgi.h>

namespace kc::overlay {
// Called from the Present hook on the render thread (before the real Present).
void begin_frame();
bool visible();
void on_present(IDXGISwapChain* swapchain);
// RT_EndFrame, after hudless::on_end_frame: draws into the frame's final image (works under Encore's present route).
void on_end_frame();
// Native HDR: whether anything is to be drawn this frame, and drawing it into the HDR image (from hdr::present).
bool wants_hdr_image();
void draw_hdr_image(ID3D11DeviceContext* ctx, ID3D11Resource* target);
// Frame generation: generated frames must repeat what we draw, not interpolate it (scrolling text came out garbled).
// hudless::on_end_frame marks these areas as interface (opacity 1) and puts the menu's shade on the HUD-less image.
struct Marks {
    static constexpr int kMax = 24;
    int n = 0;
    D3D11_RECT rect[kMax];  // image pixels
    bool shade = false;     // the whole image is shaded behind the menu
};
// Lays out this frame's menu / counter / hint before anything is handed over. Null: nothing is drawn this frame.
const Marks* prepare(ID3D11DeviceContext* ctx, UINT width, UINT height);
void draw_shade(ID3D11DeviceContext* ctx, ID3D11Resource* target);  // the shade alone, as drawn behind the menu
// Called before the real ResizeBuffers: drops our reference to the back buffer.
void on_resize_begin();
}
