// src/renderer/frame_queue.cpp on WARP: a dispatch that takes several ms per frame, "presents" without a swap chain.
// Without the limit the frames pile up; with it at most one older frame is unfinished when the next one starts.
#include <windows.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cstdio>

#include "renderer/frame_queue.h"

namespace kc {
void logf(const char* fmt, ...) { printf("  log: %s\n", fmt); }
}

static int g_fail;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_fail += !ok;
}

static const char kCS[] = R"(
RWBuffer<uint> Out : register(u0);
[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {
    uint v = id.x + 1;
    [loop] for (uint i = 0; i < 60000; ++i) v = v * 1664525u + 1013904223u;
    Out[id.x & 1023] = v;
})";

struct Rig {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    ID3D11Fence* fence = nullptr;  // the test's own view of what is finished
    ID3D11DeviceContext4* ctx4 = nullptr;
    uint64_t n = 0;
    bool make() {
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx)))
            return false;
        ID3DBlob* b = nullptr;
        if (FAILED(D3DCompile(kCS, sizeof(kCS) - 1, "cs", nullptr, nullptr, "main", "cs_5_0", 0, 0, &b, nullptr)))
            return false;
        dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
        D3D11_BUFFER_DESC bd{4096, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
        ID3D11Buffer* buf = nullptr;
        dev->CreateBuffer(&bd, nullptr, &buf);
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_UINT;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.NumElements = 1024;
        dev->CreateUnorderedAccessView(buf, &ud, &uav);
        ID3D11Device5* d5 = nullptr;
        return SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d5))) && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4))) &&
               SUCCEEDED(d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
    }
    // Returns the most frames unfinished when the next one starts.
    uint64_t run(int frames, bool on) {
        uint64_t most = 0;
        for (int i = 0; i < frames; ++i) {
            ctx->CSSetShader(cs, nullptr, 0);
            ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
            for (int k = 0; k < 2; ++k)
                ctx->Dispatch(64, 1, 1);
            ctx4->Signal(fence, ++n);
            kc::frame_queue::before_present(ctx);
            ctx->Flush();  // what the present does
            kc::frame_queue::after_present(on);
            most = std::max(most, n - fence->GetCompletedValue());
        }
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(n, e);
        WaitForSingleObject(e, 20000);
        CloseHandle(e);
        return most;
    }
};

int main() {
    Rig a, b;
    if (!a.make() || !b.make()) {
        printf("FAIL no WARP device with fences\n");
        return 1;
    }
    kc::frame_queue::after_present(true);
    kc::frame_queue::before_present(nullptr);
    check(!kc::frame_queue::status().available, "nothing happens before the first frame");
    const uint64_t off = a.run(12, false);
    printf("  most unfinished frames, limit off: %llu\n", off);
    check(off > 2, "without the limit frames pile up (the test can tell)");
    check(kc::frame_queue::status().waits == 0, "off: never waits");
    const uint64_t on = a.run(30, true);
    const auto s = kc::frame_queue::status();
    printf("  most unfinished frames, limit on: %llu; %llu waits, %.1f ms, %llu timeouts\n", on, s.waits, s.wait_ms, s.timeouts);
    check(on == 1, "with the limit: at most the presented frame itself");
    check(s.waits > 0 && s.timeouts == 0, "it waited, without a timeout");
    check(a.run(12, false) > 2, "switched off again: piles up again");
    check(b.run(20, true) == 1 && kc::frame_queue::status().available, "a new device gets its own fence");
    check(a.run(20, true) == 1, "and back to the first");
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
