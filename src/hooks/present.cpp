#include "hooks/present.h"

#include <windows.h>

#include <d3d11.h>
#include <dxgi.h>

#include <cstring>

#include <MinHook.h>

#include "core/log.h"
#include "game/symbols.h"
#include "game/renderer.h"
#include "hooks/d3d11_hooks.h"
#include "encore/backend.h"
#include "encore/encore_uir.h"
#include "renderer/canary.h"
#include "renderer/frame_limiter.h"
#include "renderer/frame_queue.h"
#include "renderer/gpu_timing.h"
#include "renderer/shadow_noise.h"
#include "ui/controls.h"
#include "ui/overlay.h"
#include "renderer/hdr.h"
#include "renderer/hudless.h"
#include "renderer/taa_dlss.h"
#include "renderer/velocity_mask.h"

namespace kc {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

// IDXGISwapChain vtable slots (Present = [vtable+0x40]).
constexpr int kPresentSlot = 8;
constexpr int kResizeBuffersSlot = 13;

static PresentFn o_present;
static ResizeBuffersFn o_resize_buffers;
static thread_local bool t_in_engine_present;
static thread_local bool t_presented_source;

static HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain* swapchain, UINT sync, UINT flags) {
    if (t_in_engine_present && !t_presented_source && !(flags & DXGI_PRESENT_TEST)) {
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(IID_PPV_ARGS(&device)))) {
            device->Release();
            t_presented_source = true;
            shadow_noise::on_present(swapchain);
            if (!hdr::active())
                overlay::on_present(swapchain);
        }
    }
    HRESULT hr = o_present(swapchain, sync, flags);
    static bool logged;
    if (FAILED(hr) && !logged) {
        logged = true;
        HRESULT reason = S_OK;
        ID3D11Device* device = nullptr;
        if (SUCCEEDED(swapchain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device)))) {
            reason = device->GetDeviceRemovedReason();
            device->Release();
        }
        logf("Present failed 0x%08lx, device removed reason 0x%08lx", hr, reason);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_resize_buffers(IDXGISwapChain* swapchain, UINT count, UINT width,
                                                   UINT height, DXGI_FORMAT format, UINT flags) {
    overlay::on_resize_begin();
    HRESULT hr = o_resize_buffers(swapchain, count, width, height, format, flags);
    logf("ResizeBuffers %ux%u fmt %d -> 0x%08lx", width, height, (int)format, hr);
    return hr;
}

// Creates a throwaway device + swapchain on a hidden window just to read the vtable.
static bool find_swapchain_vtable(void** present, void** resize_buffers) {
    auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(
        GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "D3D11CreateDeviceAndSwapChain"));
    if (!create)
        return false;

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"kcd_clarity_dummy";
    RegisterClassExW(&wc);
    HWND window = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr,
                                  nullptr, wc.hInstance, nullptr);

    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferCount = 1;
    desc.BufferDesc.Width = 16;
    desc.BufferDesc.Height = 16;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = window;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    IDXGISwapChain* swapchain = nullptr;
    ID3D11Device* device = nullptr;
    HRESULT hr = E_FAIL;
    for (D3D_DRIVER_TYPE type : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        hr = create(nullptr, type, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc, &swapchain, &device,
                    nullptr, nullptr);
        if (SUCCEEDED(hr))
            break;
    }
    if (SUCCEEDED(hr)) {
        void** vtable = *reinterpret_cast<void***>(swapchain);
        *present = vtable[kPresentSlot];
        *resize_buffers = vtable[kResizeBuffersSlot];
        swapchain->Release();
        device->Release();
    } else {
        logf("dummy D3D11CreateDeviceAndSwapChain failed: 0x%08lx", hr);
    }
    DestroyWindow(window);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return SUCCEEDED(hr);
}

// CD3D9Renderer::RT_EndFrame(this, ...): forwards the integer argument registers untouched.
using EndFrameFn = uintptr_t(__fastcall*)(void*, uintptr_t, uintptr_t, uintptr_t);
static EndFrameFn o_end_frame;

// Render-thread CPU breakdown, logged every 1200 frames ("perf:"), to tell whether a mode is limited by CPU work
// this DLL adds (draw hooks, end-of-frame work) and how much GPU work the edge clamp adds (megapixels written).
struct PerfAcc {
    LONGLONG between = 0, ours = 0, wait = 0, present = 0;  // QPC ticks
    double hooks_ms = 0, clamp_mpx = 0;
    uint64_t draws = 0, fills = 0;
    uint32_t frames = 0, measured = 0;  // measured: frames whose draws were timed (d3d11::FrameCost)
};
static PerfAcc g_perf;
static LONGLONG g_perf_last_return;

static LONGLONG qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}

static void perf_frame(LONGLONG t_in, LONGLONG t_wait0, LONGLONG t_wait1, LONGLONG t_out, LONGLONG t_end) {
    static const double kMs = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1000.0 / double(f.QuadPart);
    }();
    PerfAcc& p = g_perf;
    const d3d11::FrameCost c = d3d11::take_frame_cost();
    const canary::Status& cs = canary::status();
    if (g_perf_last_return)
        p.between += t_in - g_perf_last_return;
    p.ours += t_wait0 - t_in;
    p.wait += t_wait1 - t_wait0 + t_end - t_out;  // the limiter waits before and after the present
    p.present += t_out - t_wait1;
    p.hooks_ms += c.hook_ms;
    p.draws += c.draws;
    p.measured += c.measured;
    p.fills += cs.active ? cs.fills : 0;
    p.clamp_mpx += cs.active ? cs.clamp_mpx : 0;
    g_perf_last_return = t_end;
    if (++p.frames < 1200)
        return;
    const double n = p.frames, m = p.measured ? p.measured : 1;
    const game::Vec2 d = game::current_downscale();
    logf("perf: scale %.3f, per frame: render thread %.2f ms between frames (inside draw/dispatch hooks %.2f ms over "
         "%.0f calls), end-of-frame work %.2f ms, limiter wait %.2f ms, present %.2f ms; edge clamp %.1f fills %.1f Mpx",
         d.x, p.between * kMs / n, p.hooks_ms / m, p.draws / m, p.ours * kMs / n, p.wait * kMs / n,
         p.present * kMs / n, p.fills / n, p.clamp_mpx / n);
    static frame_queue::Status before;
    if (const frame_queue::Status q = frame_queue::status(); q.waits != before.waits) {
        logf("frame_queue: held %.0f%% of the frames back, %.2f ms per frame (%llu timeouts)",
             100.0 * double(q.waits - before.waits) / n, (q.wait_ms - before.wait_ms) / n, q.timeouts - before.timeouts);
        before = q;
    }
    p = {};
}

// The menu's NVIDIA Reflex switch: On and On + Boost also bound the frame queue (renderer/frame_queue.h); Off is the
// game's own behaviour. Read once a second (it is looked up in RTX Encore's settings text).
static bool low_latency() {
    static ULONGLONG next;
    static bool on;
    if (const ULONGLONG now = GetTickCount64(); now >= next) {
        next = now + 1000;
        on = encore::reflex_mode() != 0;
    }
    return on;
}

static uintptr_t __fastcall hk_end_frame(void* self, uintptr_t a, uintptr_t b, uintptr_t c) {
    const LONGLONG t_in = qpc_now();
    overlay::begin_frame();
    controls::on_frame();
    encore::on_frame();  // backend status (time-gated)
    taa_dlss::on_end_frame();
    hudless::on_end_frame();  // the interface is drawn; Present (and Encore's present route) comes after
    if (!hdr::active())  // HDR: drawn into the HDR image at Present (hooks/hdr_output.h)
        overlay::on_end_frame();  // into the image about to be presented (the Present hook is the fallback)
    gpu_timing::on_end_frame();  // after our own end-of-frame work: closes this frame's GPU segments
    canary::on_present();
    taa_dlss::on_present();
    game::on_present();
    velocity_mask::on_present();
    frame_queue::before_present(taa_dlss::context());
    // Frame limiter: last thing before the frame is presented, and first after it (renderer/frame_limiter.h).
    const LONGLONG t_wait0 = qpc_now();
    const encore_uir::FgStats fg = encore_uir::fg_stats();
    const bool generating = fg.active && !fg.suspended;
    frame_limiter::before_present(generating ? fg.generated_per_frame + 1 : 1);
    const LONGLONG t_wait1 = qpc_now();
    t_presented_source = false;
    t_in_engine_present = true;
    const auto result = o_end_frame(self, a, b, c);
    t_in_engine_present = false;
    frame_queue::after_present(!generating && low_latency());
    const LONGLONG t_presented = qpc_now();
    frame_limiter::after_present();
    perf_frame(t_in, t_wait0, t_wait1, t_presented, qpc_now());
    return result;
}

// CD3D9Renderer::RT_PresentFast(this, bool): how the engine presents while RT_EndFrame does not run (title screen,
// loading screens). Renderer vtable slot 339, two before RT_EndFrame (341); presents the game's swap chain at
// this+0x28F40 like RT_EndFrame. Hooked so the menu and the launch hint work from the title screen on.
using PresentFastFn = uintptr_t(__fastcall*)(void*, uintptr_t);
static PresentFastFn o_present_fast;
constexpr int kPresentFastSlot = 339;
constexpr int kEndFrameSlot = 341;
constexpr size_t kSwapChainOffset = 0x28F40;
static const uint8_t kPresentFastPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x30, 0x48,
                                               0x8B, 0xF9, 0x8A, 0xDA, 0x48, 0x8B, 0x89, 0x98, 0x47, 0x02, 0x00};

static uintptr_t __fastcall hk_present_fast(void* self, uintptr_t a) {
    if (t_in_engine_present)  // RT_EndFrame already draws the overlay and limits this frame.
        return o_present_fast(self, a);
    encore::on_frame();  // the menu works here too: its frame generation status must not go stale
    overlay::begin_frame();
    if (auto* sc = *reinterpret_cast<IDXGISwapChain**>(static_cast<char*>(self) + kSwapChainOffset);
        sc && !hdr::active())
        overlay::on_present(sc);
    const auto fg = encore_uir::fg_stats();
    frame_limiter::before_present(fg.active && !fg.suspended ? fg.generated_per_frame + 1 : 1, false);
    const auto result = o_present_fast(self, a);
    frame_limiter::after_present();
    return result;
}

static void install_present_fast_hook(void* end_frame) {
    auto** vtable = sym::ptr<void*>(sym::Id::CD3D9Renderer__vftable);
    if (!vtable || vtable[kEndFrameSlot] != end_frame ||
        memcmp(vtable[kPresentFastSlot], kPresentFastPrologue, sizeof(kPresentFastPrologue)) != 0) {
        logf("hooks: RT_PresentFast not as analysed; menu available once in game only");
        return;
    }
    void* target = vtable[kPresentFastSlot];
    MH_STATUS c = MH_CreateHook(target, &hk_present_fast, reinterpret_cast<void**>(&o_present_fast));
    MH_STATUS e = c == MH_OK ? MH_EnableHook(target) : c;
    logf("hooks: RT_PresentFast %p (%s), enable %s", target, MH_StatusToString(c), MH_StatusToString(e));
}

bool install_end_frame_hook() {
    void* target = reinterpret_cast<void*>(sym::addr(sym::Id::CD3D9Renderer__RT_EndFrame));
    if (!target) {
        logf("hooks: RT_EndFrame not resolved, map fix unavailable");
        return false;
    }
    MH_STATUS c = MH_CreateHook(target, &hk_end_frame, reinterpret_cast<void**>(&o_end_frame));
    MH_STATUS e = MH_EnableHook(target);
    logf("hooks: RT_EndFrame %p (%s), enable %s", target, MH_StatusToString(c), MH_StatusToString(e));
    install_present_fast_hook(target);
    return c == MH_OK && e == MH_OK;
}

bool install_present_hooks() {
    void* present = nullptr;
    void* resize_buffers = nullptr;
    if (!find_swapchain_vtable(&present, &resize_buffers))
        return false;

    MH_STATUS s1 = MH_CreateHook(present, &hk_present, reinterpret_cast<void**>(&o_present));
    MH_STATUS s2 = MH_CreateHook(resize_buffers, &hk_resize_buffers, reinterpret_cast<void**>(&o_resize_buffers));
    MH_STATUS s3 = MH_EnableHook(MH_ALL_HOOKS);
    logf("hooks: Present %p (%s), ResizeBuffers %p (%s), enable %s", present, MH_StatusToString(s1),
         resize_buffers, MH_StatusToString(s2), MH_StatusToString(s3));
    return s1 == MH_OK && s2 == MH_OK && s3 == MH_OK;
}

}  // namespace kc
