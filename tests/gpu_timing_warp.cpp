// Exercise device replacement with queries still in flight, without removing a physical GPU.
#include "../src/renderer/gpu_timing.cpp"
#include <wrl/client.h>
#include <cstdio>

namespace kc { void logf(const char*, ...) {} }

int main() {
    using namespace kc::gpu_timing;
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> a, b;
    ComPtr<ID3D11DeviceContext> first, second, deferred;
    auto make = [](ID3D11Device** dev, ID3D11DeviceContext** ctx) {
        return D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, dev, nullptr, ctx);
    };
    if (FAILED(make(&a, &first)) || FAILED(make(&b, &second)) ||
        FAILED(b->CreateDeferredContext(0, &deferred)))
        return puts("WARP device creation failed"), 1;
    int failed = 0;
    auto check = [&](bool ok, const char* name) {
        printf("%s %s\n", ok ? "ok" : "FAIL", name);
        failed += !ok;
    };
    auto refs = [](IUnknown* p) { p->AddRef(); return p->Release(); };
    const auto before = refs(first.Get());
    set_enabled(true);
    mark(first.Get(), Point::TaaBegin);
    on_end_frame();
    fill_begin(first.Get());
    fill_end(first.Get());
    on_end_frame();
    check(g_ctx == first.Get() && stats().frames == 1, "first device active");
    ComPtr<ID3D11Query> old = g_frames[0].fills[kFillQ - 1];
    mark(deferred.Get(), Point::TaaBegin);
    mark(second.Get(), Point::TaaEnd);
    check(g_ctx == first.Get(), "unrelated contexts ignored");
    mark(second.Get(), Point::TaaBegin);
    check(g_ctx == second.Get() && enabled(), "timer follows new immediate context");
    check(!stats().valid && !stats().frames && g_cur == -1, "no stale frame stats");
    check(refs(first.Get()) == before, "old immediate context released");
    check(refs(old.Get()) == 1, "old query released");
    on_end_frame();
    mark(second.Get(), Point::TaaBegin);
    mark(second.Get(), Point::TaaEnd);
    on_end_frame();
    check(stats().frames == 1, "second device timing restarted");
    set_enabled(false);
    check(!g_ctx && !g_frames[0].disjoint && !g_frames[kRing - 1].fills[kFillQ - 1], "disable frees queries");
    return failed != 0;
}
