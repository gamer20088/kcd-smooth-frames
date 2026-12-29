#pragma once

// The size of the game's bounced light (SVOGI) buffer under DLSS.
//
// It is the render size divided by e_svoTI_ResScaleBase + e_svoTI_LowSpecMode: 1/8 on the lowest preset to 1/3 on Ultra.
// Below 100% render scale it shrinks along and shaded areas turn blocky (found by mrtaxerman, kcd1-dlss). This lowers
// e_svoTI_LowSpecMode while DLSS upscales, so the buffer keeps about the pixels it has without DLSS and costs about the
// same as there; never finer than Ultra's 1/3. Only values the game's own presets span are written, and the game's value
// comes back as soon as DLSS stops upscaling.
namespace kc::bounced_light {

void set_on(bool on);
// Render thread, once per source frame.
void on_present(float render_scale);
// The value to write, or -1 to leave the game's alone. For the tests.
int wanted(int game_mode, int base, float render_scale);

}  // namespace kc::bounced_light
