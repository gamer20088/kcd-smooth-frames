#pragma once
#include <d3d11.h>

#include <cstdint>

// Low latency without generated frames. RTX Encore presents the game's D3D11 frames through a D3D12 swap chain, so
// nothing bounds how many of them wait for the GPU: when the GPU is the limit, two older frames were always still
// unfinished at each present (RTX 3080 Ti, 1440p DLAA, 99 fps: 31.5 ms from the start of a frame until the GPU had
// finished it; Reflex on or off made no difference). After a present and before the game starts its next frame, this
// waits until the frame before the presented one is finished: 20.8 ms at 96 fps.
// Not used while frames are generated: DLSS-G keeps its own queue at one frame.
// The idea is MFG-Unlocker's (bridge_queue.h, MIT, Michael Robles); the code is our own.
namespace kc::frame_queue {

// Render thread, in this order around the present of each frame. `on`: limit the queue for this frame.
void before_present(ID3D11DeviceContext* ctx);
void after_present(bool on);
// Between the two: waits until the GPU has finished the frame about to be presented (as far as it is drawn by now).
// False: not within `timeout_ms` (kept exactly with the high-resolution `timer`; an ordinary timeout can overshoot by
// 15 ms), or no fences. The frame limiter uses it, whose wait is idle time anyway.
bool wait_finished(double timeout_ms, void* timer);

struct Status {
    bool available = false;  // the device has fences
    uint64_t waits = 0;      // frames held back
    uint64_t timeouts = 0;
    double wait_ms = 0;      // all waits together
};
const Status& status();

}  // namespace kc::frame_queue
