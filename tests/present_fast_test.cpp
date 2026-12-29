// Real fast-present detour and limiter, fake engine. Build with frame_limiter.cpp,
// MinHook and DLSS include directories, /link minhook.lib user32.lib. No swap chain or hardware device.
#include "../src/hooks/present.cpp"
#include <chrono>
#include <cstdio>

namespace kc {
uintptr_t sym::addr(sym::Id) { return 0; }
game::Vec2 game::current_downscale() { return {1, 1}; }
void game::on_present() {}
d3d11::FrameCost d3d11::take_frame_cost() { return {}; }
void encore::on_frame() {}
int encore::reflex_mode() { return 0; }
const canary::Status& canary::status() { static Status s; return s; }
void canary::on_present() {}
void frame_queue::before_present(ID3D11DeviceContext*) {}
void frame_queue::after_present(bool) {}
const frame_queue::Status& frame_queue::status() { static Status s; return s; }
void gpu_timing::on_end_frame() {}
void shadow_noise::on_present(IDXGISwapChain*) {}
void controls::on_frame() {}
void overlay::on_end_frame() {}
void overlay::on_resize_begin() {}
void hudless::on_end_frame() {}
void taa_dlss::on_present() {}
void taa_dlss::on_end_frame() {}
ID3D11DeviceContext* taa_dlss::context() { return nullptr; }
void velocity_mask::on_present() {}
void logf(const char*, ...) {}
namespace encore_uir {
static FgStats stats;
FgStats fg_stats() { return stats; }
}
namespace frame_queue {
static int waits;
bool wait_finished(double, void*) { ++waits; return false; }
}
namespace overlay {
static int frames;
void begin_frame() { ++frames; }
void on_present(IDXGISwapChain*) {}
}
namespace hdr {
bool active() { return false; }
}
}

using namespace kc;
static int presents;
static uintptr_t __fastcall present(void*, uintptr_t a) { ++presents; return a + 1; }

int main() {
    alignas(void*) static char renderer[kSwapChainOffset + sizeof(void*)]{};
    o_present_fast = present;
    int failures = 0;
    auto run = [&](bool nested, bool active, bool paused, unsigned generated, int expected) {
        t_in_engine_present = nested;
        encore_uir::stats.active = active;
        encore_uir::stats.suspended = paused;
        encore_uir::stats.generated_per_frame = generated;
        frame_limiter::configure(60);
        presents = overlay::frames = 0;
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 5; ++i)
            failures += hk_present_fast(renderer, 12) != 13;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        printf("nested %d active %d paused %d generated %u: limit %.1f, 5 calls %.2f ms\n",
               nested, active, paused, generated, frame_limiter::rendered_limit(), ms);
        failures += frame_limiter::rendered_limit() != expected;
        failures += expected && ms < 4000.0 / expected - 1;
        failures += presents != 5 || overlay::frames != (nested ? 0 : 5);
        failures += frame_queue::waits != 0; // no fence signalled on this path
    };
    run(true, true, false, 2, 0);
    run(false, false, false, 0, 60);
    run(false, true, false, 2, 20);
    run(false, true, true, 2, 60);
    printf("present_fast_test: %d failures\n", failures);
    return failures != 0;
}
