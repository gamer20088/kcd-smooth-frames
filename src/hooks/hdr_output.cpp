#include "hooks/hdr_output.h"

#include <windows.h>

#include <dxgi1_6.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>

#include <MinHook.h>

#include "core/log.h"
#include "encore/encore_uir.h"
#include "game/symbols.h"
#include "hooks/d3d11_hooks.h"
#include "renderer/hdr.h"
#include "renderer/hudless.h"
#include "ui/overlay.h"

namespace kc::hdr_output {

using CreateSwapChainFn = HRESULT(STDMETHODCALLTYPE*)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using GetBufferFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, REFIID, void**);
using GetDescFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, DXGI_SWAP_CHAIN_DESC*);
using SetFullscreenFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, BOOL, IDXGIOutput*);
using ResizeTargetFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, const DXGI_MODE_DESC*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);

constexpr int kCreateSwapChainSlot = 10;  // IDXGIFactory
// IDXGISwapChain
constexpr int kPresentSlot = 8, kGetBufferSlot = 9, kSetFullscreenSlot = 10, kGetDescSlot = 12, kResizeBuffersSlot = 13,
              kResizeTargetSlot = 14;
constexpr int kVtableCopy = 48;  // IDXGISwapChain4 has 41 entries
constexpr int kGoodFrames = 300;  // presents after which a start counts as finished

static Options g_opt;
static std::wstring g_ini;
static std::atomic<const char*> g_state{"Off"};
static const char* const kTooLate = "Off: the game's window came before the mod was ready";
static float g_display_peak;
static HANDLE g_hooks_done;  // manual reset: the init thread has finished its hooks
constexpr DWORD kHooksWaitMs = 10000;

static CreateSwapChainFn o_create[3];  // DXGI's, RTX Encore's factory object, RTX Encore's replacement for DXGI's
static thread_local bool t_creating;

static PresentFn o_present;
static GetBufferFn o_get_buffer;
static GetDescFn o_get_desc;
static ResizeBuffersFn o_resize;
static SetFullscreenFn o_set_fullscreen;
static ResizeTargetFn o_resize_target;
static void* g_vtable[kVtableCopy + 1];
static IDXGISwapChain* g_sc;          // identity
static DXGI_SWAP_CHAIN_DESC g_game_desc;  // what the game asked for
static ID3D11Device* g_dev;           // AddRef'd
static ID3D11DeviceContext* g_ctx;    // AddRef'd
static ID3D11Texture2D* g_stand_in;   // AddRef'd
static ID3D11ShaderResourceView* g_stand_in_srv;
static std::atomic<ID3D11Resource*> g_stand_in_id;
static uint64_t g_presents;

void hooks_done() {
    if (g_hooks_done)
        SetEvent(g_hooks_done);
}

// The game's window can come while the init thread is still hooking (seen in KCD: 14 ms too early). The game thread
// waits here, before Encore or DXGI have been entered, so it holds nothing the init thread needs.
static void wait_for_hooks() {
    if (!g_hooks_done || WaitForSingleObject(g_hooks_done, 0) == WAIT_OBJECT_0)
        return;
    const ULONGLONG start = GetTickCount64();
    const DWORD r = WaitForSingleObject(g_hooks_done, kHooksWaitMs);
    logf("hdr: the game's window waited %llu ms for the mod's hooks%s", GetTickCount64() - start,
         r == WAIT_OBJECT_0 ? "" : " (gave up)");
}

bool requested() { return g_opt.enabled; }
const char* state_text() { return g_state; }
float display_peak() { return g_display_peak; }

void set_levels(int paper_white, int menu_white, int peak) {
    hdr::settings().ui_white = float(std::clamp(menu_white, 80, 500));
    hdr::settings().paper_white = float(std::clamp(paper_white, 80, 500));
    hdr::settings().peak = peak > 0 ? float(std::clamp(peak, 200, 10000)) : g_display_peak > 0 ? g_display_peak : 1000.0f;
}

void set_on(bool on) {
    if (on != hdr::settings().highlights)
        logf("hdr: highlights %s", on ? "on" : "off");
    hdr::settings().highlights = on;
}

DXGI_FORMAT stand_in_default_format(ID3D11Resource* res) {
    return res && res == g_stand_in_id.load() ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_UNKNOWN;
}

template <class T> static void rel(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static bool from_game(void* return_address) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            static_cast<LPCWSTR>(return_address), &m))
        return false;
    return m == GetModuleHandleW(nullptr) || (sym::status().module_base && uintptr_t(m) == sym::status().module_base);
}

static void marker(bool on) { WritePrivateProfileStringW(L"hdr", L"starting", on ? L"1" : L"0", g_ini.c_str()); }

// The display the window is on: HDR switched on in Windows?
static bool display_is_hdr(HWND window) {
    auto create = reinterpret_cast<CreateFactoryFn>(GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "CreateDXGIFactory1"));
    IDXGIFactory1* f = nullptr;
    if (!create || FAILED(create(IID_PPV_ARGS(&f))))
        return false;
    const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY);
    bool on = false;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
        IDXGIOutput* o = nullptr;
        for (UINT j = 0; a->EnumOutputs(j, &o) == S_OK; ++j) {
            IDXGIOutput6* o6 = nullptr;
            DXGI_OUTPUT_DESC1 d{};
            if (SUCCEEDED(o->QueryInterface(IID_PPV_ARGS(&o6)))) {
                if (SUCCEEDED(o6->GetDesc1(&d)) && d.Monitor == monitor) {
                    on = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    g_display_peak = on && d.MaxLuminance >= 200.0f ? std::min(d.MaxLuminance, 10000.0f) : 0.0f;
                    logf("hdr: display %ls: HDR %s, %u bit, peak %.0f nits, full screen %.0f nits", d.DeviceName,
                         on ? "on" : "off", d.BitsPerColor, d.MaxLuminance, d.MaxFullFrameLuminance);
                }
                o6->Release();
            }
            o->Release();
        }
        a->Release();
    }
    f->Release();
    return on;
}

static bool set_hdr10(IDXGISwapChain* sc) {
    IDXGISwapChain3* s3 = nullptr;
    HRESULT hr = sc->QueryInterface(IID_PPV_ARGS(&s3));
    UINT support = 0;
    if (SUCCEEDED(hr))
        hr = s3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support);
    if (SUCCEEDED(hr) && !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT))
        hr = DXGI_ERROR_UNSUPPORTED;
    if (SUCCEEDED(hr))
        hr = s3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    rel(s3);
    if (FAILED(hr))
        logf("hdr: HDR10 colour space refused 0x%08lx", hr);
    return SUCCEEDED(hr);
}

static void drop_stand_in() {
    g_stand_in_id = nullptr;
    rel(g_stand_in_srv);
    rel(g_stand_in);
}

static bool make_stand_in() {
    if (g_stand_in)
        return true;
    ID3D11Texture2D* real = nullptr;
    if (FAILED(o_get_buffer(g_sc, 0, IID_PPV_ARGS(&real))))
        return false;
    D3D11_TEXTURE2D_DESC d;
    real->GetDesc(&d);
    real->Release();
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = 0;
    d.CPUAccessFlags = 0;
    d.Usage = D3D11_USAGE_DEFAULT;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    d3d11::ScopedInside inside;
    HRESULT hr = g_dev->CreateTexture2D(&d, nullptr, &g_stand_in);
    if (SUCCEEDED(hr))
        hr = g_dev->CreateShaderResourceView(g_stand_in, &sd, &g_stand_in_srv);
    logf("hdr: stand-in back buffer %ux%u %p (0x%08lx)", d.Width, d.Height, static_cast<void*>(g_stand_in), hr);
    if (FAILED(hr)) {
        drop_stand_in();
        return false;
    }
    g_stand_in_id = g_stand_in;
    return true;
}

// ---- The game's swap chain ------------------------------------------------------------------------------------------
static HRESULT STDMETHODCALLTYPE hk_get_buffer(IDXGISwapChain* sc, UINT index, REFIID iid, void** out) {
    // Overlays (Steam, ...) and Encore get the real buffer.
    if (index == 0 && out && from_game(_ReturnAddress()) && make_stand_in())
        return g_stand_in->QueryInterface(iid, out);
    return o_get_buffer(sc, index, iid, out);
}

static HRESULT STDMETHODCALLTYPE hk_get_desc(IDXGISwapChain* sc, DXGI_SWAP_CHAIN_DESC* d) {
    const HRESULT hr = o_get_desc(sc, d);
    if (SUCCEEDED(hr) && d && from_game(_ReturnAddress())) {
        d->BufferDesc.Format = g_game_desc.BufferDesc.Format;
        d->BufferCount = g_game_desc.BufferCount;
        d->SwapEffect = g_game_desc.SwapEffect;
        d->BufferUsage = g_game_desc.BufferUsage;
    }
    return hr;
}

// A flip model chain refuses Present after a fullscreen switch until its buffers are resized; the game, written for the
// older model, may not do that. It holds only the stand-in, so the real buffers can be renewed here at any time.
static void refresh_buffers(IDXGISwapChain* sc, const char* why) {
    DXGI_SWAP_CHAIN_DESC d{};
    HRESULT hr = o_get_desc(sc, &d);
    if (SUCCEEDED(hr))
        hr = o_resize(sc, 0, d.BufferDesc.Width, d.BufferDesc.Height, DXGI_FORMAT_UNKNOWN, d.Flags);
    const bool ok = SUCCEEDED(hr) && set_hdr10(sc);
    logf("hdr: buffers renewed after %s: %ux%u 0x%08lx, HDR10 %s", why, d.BufferDesc.Width, d.BufferDesc.Height, hr,
         ok ? "kept" : "lost");
}

static HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!(flags & DXGI_PRESENT_TEST) && g_stand_in) {
        ID3D11Texture2D* real = nullptr;
        if (SUCCEEDED(o_get_buffer(sc, 0, IID_PPV_ARGS(&real)))) {
            hdr::present(g_ctx, g_stand_in_srv, real, overlay::wants_hdr_image() ? &overlay::draw_hdr_image : nullptr);
            real->Release();
        }
        if (++g_presents == kGoodFrames) {
            marker(false);
            logf("hdr: %llu frames shown, start complete", g_presents);
        }
        if (g_presents == kGoodFrames || g_presents % 3600 == 0) {
            const hdr::Status& s = hdr::status();
            logf("hdr: tone mapped %llu; shown with DLSS highlights %llu, engine highlights %llu, none %llu; HUD-less "
                 "%llu; failures %llu (paper white %.0f, peak %.0f nits)", s.tonemaps, s.dlss_frames, s.engine_frames,
                 s.flat_frames, s.hudless_frames, s.failures, hdr::settings().paper_white, hdr::settings().peak);
        }
    }
    const HRESULT hr = o_present(sc, sync, flags);
    static unsigned refused = 0;  // in a row: an exclusive fullscreen switch we did not see (Alt+Tab)
    if (hr == DXGI_ERROR_INVALID_CALL) {
        if (refused < 20 || refused % 120 == 0)
            refresh_buffers(sc, "refused Present");
        ++refused;
    } else if (SUCCEEDED(hr)) {
        refused = 0;
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_set_fullscreen(IDXGISwapChain* sc, BOOL on, IDXGIOutput* output) {
    const HRESULT hr = o_set_fullscreen(sc, on, output);
    logf("hdr: SetFullscreenState(%d) -> 0x%08lx", on, hr);
    if (SUCCEEDED(hr))
        refresh_buffers(sc, "fullscreen switch");
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_resize_target(IDXGISwapChain* sc, const DXGI_MODE_DESC* mode) {
    if (!mode)
        return o_resize_target(sc, mode);
    DXGI_MODE_DESC m = *mode;
    m.Format = DXGI_FORMAT_R10G10B10A2_UNORM;  // the game asks for its 8-bit format
    const HRESULT hr = o_resize_target(sc, &m);
    logf("hdr: ResizeTarget %ux%u -> 0x%08lx", m.Width, m.Height, hr);
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_resize_buffers(IDXGISwapChain* sc, UINT count, UINT w, UINT h, DXGI_FORMAT format,
                                                   UINT flags) {
    drop_stand_in();
    // Same buffer count and format as created (0 / UNKNOWN keep them): the game's own values are for its 8-bit chain.
    const HRESULT hr = o_resize(sc, 0, w, h, DXGI_FORMAT_UNKNOWN, flags);
    const bool ok = SUCCEEDED(hr) && set_hdr10(sc);
    logf("hdr: ResizeBuffers %u x %ux%u format %d -> 0x%08lx, HDR10 %s", count, w, h, int(format), hr, ok ? "kept" : "lost");
    return hr;
}

static void adopt(IDXGISwapChain* sc, ID3D11Device* dev, const DXGI_SWAP_CHAIN_DESC& game) {
    drop_stand_in();
    rel(g_ctx);
    rel(g_dev);
    g_dev = dev;
    g_dev->AddRef();
    dev->GetImmediateContext(&g_ctx);
    g_sc = sc;
    g_game_desc = game;
    void*** object = reinterpret_cast<void***>(sc);
    void** original = *object;
    if (original != g_vtable + 1) {
        // One entry before the table (RTTI locator) comes along. The tables of DXGI and Encore are followed by other
        // read-only data, so copying past the last method is safe.
        memcpy(g_vtable, original - 1, sizeof(g_vtable));
        void** table = g_vtable + 1;
        o_present = reinterpret_cast<PresentFn>(table[kPresentSlot]);
        o_get_buffer = reinterpret_cast<GetBufferFn>(table[kGetBufferSlot]);
        o_get_desc = reinterpret_cast<GetDescFn>(table[kGetDescSlot]);
        o_resize = reinterpret_cast<ResizeBuffersFn>(table[kResizeBuffersSlot]);
        o_set_fullscreen = reinterpret_cast<SetFullscreenFn>(table[kSetFullscreenSlot]);
        o_resize_target = reinterpret_cast<ResizeTargetFn>(table[kResizeTargetSlot]);
        table[kSetFullscreenSlot] = reinterpret_cast<void*>(&hk_set_fullscreen);
        table[kResizeTargetSlot] = reinterpret_cast<void*>(&hk_resize_target);
        table[kPresentSlot] = reinterpret_cast<void*>(&hk_present);
        table[kGetBufferSlot] = reinterpret_cast<void*>(&hk_get_buffer);
        table[kGetDescSlot] = reinterpret_cast<void*>(&hk_get_desc);
        table[kResizeBuffersSlot] = reinterpret_cast<void*>(&hk_resize_buffers);
        *object = table;
    }
    // The interface layer's colours are 8-bit sRGB: next to HDR10 images DLSS-G would show them far too bright. Opacity
    // alone has no colour space. Set before the first frame, so before the shared textures are made.
    encore_uir::set_ui_alpha_only(true);
    hudless::set_enabled(true);  // the interface's opacity is needed too
    hdr::set_active(true);
}

// ---- Creation -------------------------------------------------------------------------------------------------------
static HRESULT create(CreateSwapChainFn original, void* caller, IDXGIFactory* factory, IUnknown* device,
                      DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** out) {
    ID3D11Device* dev = nullptr;
    if (t_creating || !desc || !out || !device)
        return original(factory, device, desc, out);
    if (!from_game(caller) || FAILED(device->QueryInterface(IID_PPV_ARGS(&dev)))) {
        HMODULE m = nullptr;
        wchar_t name[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(caller), &m))
            GetModuleFileNameW(m, name, MAX_PATH);
        logf("hdr: swap chain left alone: made by %ls, %ux%u", name, desc->BufferDesc.Width, desc->BufferDesc.Height);
        return original(factory, device, desc, out);
    }
    t_creating = true;
    HRESULT hr = E_FAIL;
    const DXGI_SWAP_CHAIN_DESC game = *desc;
    logf("hdr: the game creates its swap chain: %ux%u format %d, %u buffer(s), effect %d, windowed %d, flags 0x%x",
         game.BufferDesc.Width, game.BufferDesc.Height, int(game.BufferDesc.Format), game.BufferCount,
         int(game.SwapEffect), game.Windowed, game.Flags);
    const bool format_ok = game.BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                           game.BufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    if (format_ok && game.SampleDesc.Count == 1)
        wait_for_hooks();
    if (!format_ok || game.SampleDesc.Count != 1) {
        g_state = "Off: unexpected swap chain";
    } else if (!d3d11::status().installed) {  // the stand-in and the highlights need those hooks
        g_state = kTooLate;
    } else if (!hdr::prepare()) {  // usually done by the init thread; waits for it otherwise
        g_state = "Off: setup failed (see the log)";
    } else if (!display_is_hdr(game.OutputWindow)) {
        g_state = "Off: HDR is not switched on in Windows for this display";
    } else {
        DXGI_SWAP_CHAIN_DESC d = game;
        d.BufferDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        d.BufferCount = std::max(2u, game.BufferCount);
        d.BufferUsage |= DXGI_USAGE_RENDER_TARGET_OUTPUT;
        marker(true);
        hr = original(factory, device, &d, out);
        logf("hdr: HDR10 swap chain -> 0x%08lx", hr);
        if (SUCCEEDED(hr) && set_hdr10(*out)) {
            set_levels(g_opt.paper_white, g_opt.menu_white, g_opt.peak);
            hdr::settings().highlights = g_opt.on;
            adopt(*out, dev, game);
            g_state = "Ready";
            logf("hdr: HDR10 output ready, highlights %s, paper white %.0f nits, peak %.0f nits", g_opt.on ? "on" : "off",
                 hdr::settings().paper_white, hdr::settings().peak);
        } else {
            if (SUCCEEDED(hr))
                rel(*out);
            marker(false);
            hr = E_FAIL;
            g_state = "Off: Windows refused the HDR output";
        }
    }
    if (FAILED(hr)) {
        logf("hdr: %s; the game's own swap chain is used", g_state.load());
        *desc = game;
        hr = original(factory, device, desc, out);
    }
    dev->Release();
    t_creating = false;
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_create0(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** o) {
    return create(o_create[0], _ReturnAddress(), f, dev, d, o);
}
static HRESULT STDMETHODCALLTYPE hk_create1(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** o) {
    return create(o_create[1], _ReturnAddress(), f, dev, d, o);
}
static HRESULT STDMETHODCALLTYPE hk_create2(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** o) {
    return create(o_create[2], _ReturnAddress(), f, dev, d, o);
}

// Without RTX Encore the game calls DXGI's CreateSwapChain. With it, Encore either hands out its own factory object or
// (KCD: its renderer finds DXGI by itself) patches DXGI's function to jump to a replacement. Both are hooked at their
// own code, so it does not matter whether Encore has patched DXGI yet. create() acts on the game's call only, once.
static bool hook_create(int i, void* target, void* detour, const char* whose) {
    MH_STATUS s = MH_CreateHook(target, detour, reinterpret_cast<void**>(&o_create[i]));
    if (s == MH_OK)
        s = MH_EnableHook(target);
    logf("hdr: CreateSwapChain of %s hooked (%s)", whose, MH_StatusToString(s));
    return s == MH_OK;
}

static bool hook_factories() {
    bool encore = false;
    void* replacement = nullptr;
    if (void* target = encore_uir::game_create_swap_chain(&encore, &replacement)) {
        const bool object = hook_create(1, target, reinterpret_cast<void*>(&hk_create1), "RTX Encore's factory");
        return replacement && hook_create(2, replacement, reinterpret_cast<void*>(&hk_create2),
                                          "RTX Encore's DXGI replacement") && object;
    }
    if (encore) {
        logf("hdr: this RTX Encore build is unknown");
        return false;
    }
    auto create_factory =
        reinterpret_cast<CreateFactoryFn>(GetProcAddress(GetModuleHandleW(L"dxgi.dll"), "CreateDXGIFactory1"));
    IDXGIFactory* f = nullptr;
    if (!create_factory || FAILED(create_factory(__uuidof(IDXGIFactory), reinterpret_cast<void**>(&f))))
        return false;
    void* target = (*reinterpret_cast<void***>(f))[kCreateSwapChainSlot];
    f->Release();
    return hook_create(0, target, reinterpret_cast<void*>(&hk_create0), "DXGI");
}

void install(const Options& o, const wchar_t* ini) {
    g_ini = ini;
    if (!o.enabled)
        return;
    if (GetPrivateProfileIntW(L"hdr", L"starting", 0, ini)) {
        marker(false);
        g_state = "Off: the last start with HDR did not finish. Restart to try again";
        logf("hdr: the last start with HDR did not reach %d frames: HDR stays off this time", kGoodFrames);
        return;
    }
    if (!GetModuleHandleW(L"dxgi.dll")) {
        g_state = "Off: setup failed (see the log)";
        return;
    }
    g_opt = o;
    g_hooks_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_state = kTooLate;  // what the menu shows if create() never sees the game's window
    if (!hook_factories()) {
        g_opt.enabled = false;
        g_state = "Off: setup failed (see the log)";
    }
}

}  // namespace kc::hdr_output
