// frame_limiter.cpp with frame_queue.cpp on WARP: frames with uneven CPU and GPU work at a 60 FPS limit. They must reach
// the "screen" (a timestamp instead of a present) evenly, at the limit, and earlier in their interval than its end.
#include <windows.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <timeapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

#include "renderer/frame_limiter.h"
#include "renderer/frame_queue.h"

namespace kc { void logf(const char* fmt, ...) { printf("  log: %s\n", fmt); } }
using namespace kc;
static int g_fail;
static void check(bool ok, const char* what) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); g_fail += !ok; }
static double ms() { LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f); return 1000.0 * double(t.QuadPart) / double(f.QuadPart); }
static double pct(std::vector<double> v, double p) { std::sort(v.begin(), v.end()); return v[size_t(p * double(v.size() - 1))]; }

static const char kCS[] = R"(
RWBuffer<uint> Out : register(u0); cbuffer C : register(b0) { uint N; };
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint v = id.x + 1; [loop] for (uint i = 0; i < N; ++i) v = v * 1664525u + 1013904223u; Out[id.x & 1023] = v; })";

int main() {
    frame_limiter::Hold h;
    check(h.next(9, 16.6) > 9.29 && h.next(11, 16.6) > 11.29, "hold: rises at once");
    const double before = h.ms;
    for (int i = 0; i < 10; ++i) h.next(5, 16.6);
    check(h.ms < before && h.ms > before - 0.11, "hold: falls slowly");
    check(h.next(40, 16.6) == 16.6, "hold: never past the interval");
    for (int i = 0; i < 5000; ++i) h.next(5, 16.6);
    check(std::fabs(h.ms - 5.3) < 0.02, "hold: settles just after the slowest frame");

    ID3D11Device* dev; ID3D11DeviceContext* ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return 1;
    ID3DBlob* b; D3DCompile(kCS, sizeof(kCS) - 1, "cs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, nullptr);
    ID3D11ComputeShader* cs; dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
    D3D11_BUFFER_DESC bd{4096, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0}, cd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ID3D11Buffer *buf, *cb; dev->CreateBuffer(&bd, nullptr, &buf); dev->CreateBuffer(&cd, nullptr, &cb);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{}; ud.Format = DXGI_FORMAT_R32_UINT; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 1024;
    ID3D11UnorderedAccessView* uav; dev->CreateUnorderedAccessView(buf, &ud, &uav);
    ctx->CSSetShader(cs, nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr); ctx->CSSetConstantBuffers(0, 1, &cb);
    {   // a GPU too slow for the limit: the wait ends on time, also with Windows' coarse default timer
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x2, TIMER_ALL_ACCESS);
        // The software GPU keeps every core busy: without priority this thread waits for a core, not for the timer.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        double worst = 0; int unfinished = 0;
        for (int i = 0; i < 12; ++i) {
            const UINT n[4] = {3000000};
            ctx->UpdateSubresource(cb, 0, nullptr, n, 0, 0); ctx->Dispatch(64, 1, 1);
            frame_queue::before_present(ctx); ctx->Flush();
            const double t0 = ms();
            unfinished += !frame_queue::wait_finished(5.0, timer);
            worst = std::max(worst, ms() - t0);
            while (!frame_queue::wait_finished(20.0, timer)) {}
        }
        printf("  slow GPU: %d of 12 unfinished, longest 5 ms wait %.2f ms\n", unfinished, worst);
        check(unfinished > 6 && worst < 7.0, "slow GPU: the wait keeps its limit");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
        CloseHandle(timer);
    }
    timeBeginPeriod(1);

    auto run = [&](int frames, UINT loops, unsigned factor, const char* what, double interval, bool early) {
        std::vector<double> gap, at; double last = 0, start = ms(); unsigned r = 1;
        for (int i = 0; i < frames; ++i) {
            r = r * 1103515245u + 12345u;
            const double cpu = 2.0 + double((r >> 16) % 200) / 100.0, t = ms();
            while (ms() - t < cpu) YieldProcessor();
            const UINT n[4] = {loops + loops / 4 * ((r >> 8) % 3)};
            ctx->UpdateSubresource(cb, 0, nullptr, n, 0, 0); ctx->Dispatch(8, 1, 1);
            frame_queue::before_present(ctx);
            frame_limiter::before_present(factor);
            const double shown = ms();
            ctx->Flush();
            frame_limiter::after_present();
            if (i > 30) gap.push_back(shown - last), at.push_back(shown - start);
            last = shown; start = ms();
        }
        double sum = 0; for (double g : gap) sum += g;
        const double mean = sum / double(gap.size()), spread = pct(gap, .95) - pct(gap, .05), offset = pct(at, .5);
        printf("  %s: mean gap %.2f ms, p5-p95 spread %.2f ms, shown %.2f ms after its start\n", what, mean, spread, offset);
        check(std::fabs(mean - interval) < 0.05 * interval, "at the limit");
        check(spread < 1.0, "evenly");
        check(early ? offset < interval - 3.0 : offset > interval - 1.5, early ? "earlier than the end of the interval" : "held for the whole interval");
    };
    frame_limiter::configure(60);
    run(240, 20000, 1, "60 FPS, light frames", 1000.0 / 60, true);
    frame_limiter::configure(180);
    run(240, 20000, 3, "180 FPS with 3x frames", 1000.0 / 60, true);
    frame_limiter::configure(0);
    const double t = ms();
    for (int i = 0; i < 20; ++i) { frame_limiter::before_present(1); frame_limiter::after_present(); }
    check(ms() - t < 1.0 && frame_limiter::rendered_limit() == 0, "off: no wait");
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
