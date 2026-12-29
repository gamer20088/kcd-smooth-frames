#pragma once
#include <cstdint>

// Frame limiter for KCD1 with RTX Encore. RTX Encore's own Reflex limit only rewrites the frame limit of the game's
// slReflexSetOptions calls ("[REFLEX-CAP] replay"); KCD1 (DirectX 11, no Reflex integration) never makes one, and
// Encore adds no CPU-wait fallback (its MENU-AND-OVERLAY.md), so its limit has no effect here.
//
// This one waits on the render thread (RT_EndFrame or standalone RT_PresentFast), with a high-resolution timer and a short
// spin for the last ~0.3 ms, in two parts. Before the present a finished frame is held only as long as the slowest
// recent frames needed (Hold), so frames still reach the screen evenly; the rest of the interval is waited after the
// present. Holding every frame for the whole interval was even too, but showed each one later than necessary.
// One control: the limit is the frame rate on screen. Frame generation off: rendered frames per second. On: presented
// frames per second, so rendering is limited to limit / the multiplier DLSS-G is actually running (it follows
// multiplier changes and dynamic frame generation live). Late frames are not caught up (no bursts after a hitch).
namespace kc::frame_limiter {

void configure(int fps);  // 0 = off
int fps();
// Render thread, once per rendered frame, around its present. `fg_factor`: presented frames per rendered frame now.
// Standalone fast presents have no frame-queue signal. Never wait on a previous scene's fence there.
void before_present(unsigned fg_factor, bool use_frame_queue = true);
void after_present();
// The rendered-frame limit in force (0 = off).
float rendered_limit();

// When to show a frame, in ms after its start: as late as the slowest recent frame was finished, never past the
// interval. Rises at once, falls slowly. Pure (tests).
struct Hold {
    double ms = 0;
    double next(double finished, double interval) {
        ms = ms - 0.01 > finished + 0.3 ? ms - 0.01 : finished + 0.3;
        if (ms > interval)
            ms = interval;
        return ms;
    }
};

}  // namespace kc::frame_limiter
