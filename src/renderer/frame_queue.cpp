#include "renderer/frame_queue.h"

#include <windows.h>

#include <d3d11_4.h>

#include "core/log.h"

namespace kc::frame_queue {

namespace {
constexpr uint64_t kOlderFrames = 1;  // unfinished frames allowed behind the presented one
constexpr DWORD kTimeoutMs = 100;     // a hitch or a lost device must not stop the game

ID3D11DeviceContext* g_ctx;  // the context the fence was made for (identity only, kept alive by g_ctx4)
ID3D11DeviceContext4* g_ctx4;
ID3D11Fence* g_fence;
HANDLE g_event;
uint64_t g_presented;
Status g_status;

void make(ID3D11DeviceContext* ctx) {
    if (g_fence)
        g_fence->Release();
    if (g_ctx4)
        g_ctx4->Release();
    g_fence = nullptr;
    g_ctx4 = nullptr;
    g_ctx = ctx;
    g_presented = 0;
    if (!g_event)
        g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    ID3D11Device* device = nullptr;
    ctx->GetDevice(&device);
    ID3D11Device5* device5 = nullptr;
    const bool ok = g_event && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&g_ctx4))) &&
                    SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device5))) &&
                    SUCCEEDED(device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)));
    if (device5)
        device5->Release();
    device->Release();
    g_status.available = ok;
    logf("frame_queue: %s", ok ? "ready" : "not available (no fences on this device), queue left as it is");
}
}  // namespace

const Status& status() { return g_status; }

void before_present(ID3D11DeviceContext* ctx) {
    if (!ctx)
        return;
    if (ctx != g_ctx)
        make(ctx);
    if (g_status.available && SUCCEEDED(g_ctx4->Signal(g_fence, g_presented + 1)))
        ++g_presented;
}

bool wait_finished(double timeout_ms, void* timer) {
    if (!g_status.available || !g_presented)
        return false;
    g_ctx->Flush();  // the signal must reach the GPU now, not with the present
    if (g_fence->GetCompletedValue() >= g_presented)
        return true;
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(timeout_ms * 10000.0);
    ResetEvent(g_event);
    if (timeout_ms < 1.0 || !timer || !SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0) ||
        FAILED(g_fence->SetEventOnCompletion(g_presented, g_event)))
        return false;
    const HANDLE handles[] = {g_event, timer};
    WaitForMultipleObjects(2, handles, FALSE, kTimeoutMs);
    return g_fence->GetCompletedValue() >= g_presented;
}

void after_present(bool on) {
    if (!on || !g_status.available || g_presented <= kOlderFrames)
        return;
    const uint64_t wanted = g_presented - kOlderFrames;
    if (g_fence->GetCompletedValue() >= wanted)
        return;
    // A wait that timed out leaves its request behind: it may set the event later, so start from a clean one.
    ResetEvent(g_event);
    if (FAILED(g_fence->SetEventOnCompletion(wanted, g_event)))
        return;
    LARGE_INTEGER a, b, f;
    QueryPerformanceCounter(&a);
    if (WaitForSingleObject(g_event, kTimeoutMs) == WAIT_TIMEOUT)
        ++g_status.timeouts;
    QueryPerformanceCounter(&b);
    QueryPerformanceFrequency(&f);
    ++g_status.waits;
    g_status.wait_ms += 1000.0 * double(b.QuadPart - a.QuadPart) / double(f.QuadPart);
}

}  // namespace kc::frame_queue
