#include "renderer/frame_limiter.h"
#include "renderer/frame_queue.h"

#include <windows.h>

#include <algorithm>
#include <atomic>

#include "core/log.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace kc::frame_limiter {

namespace {
std::atomic<int> g_fps{0};
std::atomic<float> g_rendered{0};
HANDLE g_timer;
LARGE_INTEGER g_freq;
LONGLONG g_last;  // QPC time the previous frame was released
}  // namespace

void configure(int fps) {
    fps = std::clamp(fps, 0, 1000);
    if (g_fps.exchange(fps) != fps)
        logf(fps ? "frame_limiter: limit %d FPS on screen" : "frame_limiter: off", fps);
}

int fps() { return g_fps.load(); }
float rendered_limit() { return g_rendered.load(); }

namespace {
LONGLONG g_interval;  // of the frame being presented, 0 = nothing left to wait for
Hold g_hold;

LONGLONG now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

void wait_until(LONGLONG when) {
    const LONGLONG spin = g_freq.QuadPart * 3 / 10000;  // last 0.3 ms
    const LONGLONG left = when - now();
    if (g_timer && left > spin) {
        // Relative due time in 100 ns units.
        LARGE_INTEGER due;
        due.QuadPart = -((left - spin) * 10000000LL / g_freq.QuadPart);
        if (SetWaitableTimerEx(g_timer, &due, 0, nullptr, nullptr, nullptr, 0))
            WaitForSingleObject(g_timer, 100);
    }
    while (now() < when)
        YieldProcessor();
}
}  // namespace

void before_present(unsigned fg_factor, bool use_frame_queue) {
    const int fps = g_fps.load();
    g_interval = 0;
    if (fps <= 0) {
        g_rendered = 0;
        g_last = 0;
        g_hold = {};
        return;
    }
    if (!g_freq.QuadPart) {
        QueryPerformanceFrequency(&g_freq);
        g_timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!g_timer)
            g_timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        logf("frame_limiter: %s timer", g_timer ? "high-resolution waitable" : "no waitable");
    }
    // One control: the limit is what reaches the screen. Frame generation off: rendered frames; on: presented frames,
    // so rendering is limited to limit / the multiplier DLSS-G is running (follows multiplier changes and dynamic FG).
    const double rendered = double(fps) / std::max(fg_factor, 1u);
    g_rendered = float(rendered);
    const LONGLONG interval = LONGLONG(double(g_freq.QuadPart) / rendered);
    const LONGLONG start = now();
    if (!g_last || start - g_last > interval * 4) {  // first frame or after a long stall: start fresh
        g_last = start;
        g_hold = {};
        return;
    }
    g_interval = interval;
    const double ms = 1000.0 / double(g_freq.QuadPart);
    // The render thread has nothing to do until the present, so it can see when the GPU finishes this frame. Without
    // that (no fences) the frame waits for the whole interval, as every frame did before.
    double shown = double(interval) * ms;
    if (use_frame_queue && frame_queue::wait_finished(double(g_last + interval - start) * ms, g_timer))
        shown = g_hold.next(double(now() - g_last) * ms, shown);
    wait_until(g_last + LONGLONG(shown / ms));
}

void after_present() {
    if (!g_interval)
        return;
    const LONGLONG deadline = g_last + g_interval;
    wait_until(deadline);
    // On time: keep the exact cadence; late: start from now (no catching up).
    const LONGLONG t = now();
    g_last = t - deadline < g_interval ? deadline : t;
}

}  // namespace kc::frame_limiter
