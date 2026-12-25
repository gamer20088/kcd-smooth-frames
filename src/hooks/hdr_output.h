#pragma once
#include <windows.h>

#include <d3d11.h>

// Native HDR10 output: swap chain side (image side: renderer/hdr.h). Everything is decided when the game creates its
// swap chain; any refusal there leaves the game exactly as without HDR.
//
//  - The CreateSwapChain the game calls is hooked: DXGI's own, or with RTX Encore both of Encore's (its replacement
//    for DXGI's, which KCD gets, and its factory object's). The game's description becomes R10G10B10A2 + flip model +
//    HDR10 colour space.
//  - That happens whenever Windows HDR is on for the display, so the menu's switch is live: off shows the 8-bit image
//    alone inside the HDR10 output, as Windows shows any SDR program on an HDR display.
//  - The returned object gets its own copy of its vtable, so only the game's swap chain is touched. GetBuffer gives the
//    game a stand-in 8-bit back buffer; Present converts it (hdr::present) into the real one.
namespace kc::hdr_output {

struct Options {
    bool enabled = false;   // may take over the swap chain
    bool on = false;        // highlights, the menu's switch
    int paper_white = 200;  // nits
    int menu_white = 200;   // nits, the interface
    int peak = 0;           // nits, 0 = the display's
};
// Init thread, after MinHook is initialized. `ini`: where the unfinished-start marker lives.
void install(const Options& o, const wchar_t* ini);
// Init thread, once every other hook is in place (or failed): the game's swap chain creation waits for this.
void hooks_done();
void set_levels(int paper_white, int menu_white, int peak);  // live
void set_on(bool on);                         // live
bool requested();    // may be used this session (even if refused later)
// ID3D11Device::CreateRenderTargetView / CreateShaderResourceView on the stand-in: the format to use when the game
// gives none or the texture's own (it is typeless, so that sRGB views work as on a real back buffer). UNKNOWN = not the stand-in.
DXGI_FORMAT stand_in_default_format(ID3D11Resource* res);
const char* state_text();  // for the menu
float display_peak();      // nits, 0 = unknown
}  // namespace kc::hdr_output
