#include "encore/encore_uir.h"

#include <windows.h>

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi.h>
#include <intrin.h>

#include <MinHook.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs_dlssg.h>

#include <algorithm>
#include <atomic>
#include <iterator>
#include <cstring>
#include <mutex>
#include <string>

#include "core/log.h"

#pragma intrinsic(_ReturnAddress)

namespace kc::encore_uir {

// ---- The one Encore build this was analysed on --------------------------------------------------------------------
constexpr DWORD kTimestamp = 0x6AFD7776;
constexpr DWORD kSizeOfImage = 0x360A000;
constexpr uintptr_t kInputCopyRva = 0x200E0;       // present-route input copy + slSetTagForFrame (depth, mvec, HUD-less)
constexpr uintptr_t kTrialCallRva = 0x1D2ED;       // the present trial's call site: ... xor r9d,r9d ... call 0x200E0
constexpr uintptr_t kTrialReturnRva = 0x1D308;     // return address of that call
constexpr uintptr_t kSetOptionsPtrRva = 0x1201E70;  // slDLSSGSetOptions pointer used by the present-route options
constexpr uintptr_t kSetTagPtrRva = 0x1201E58;     // slSetTagForFrame pointer (0x20840 calls through it)
constexpr uintptr_t kViewportRva = 0x11BEBD0;      // sl::ViewportHandle the present route tags and sets options on
constexpr uintptr_t kOptionsLoadRva = 0x1F8A0;     // mov rax,[rip+...] -> kSetOptionsPtrRva, inside 0x1F6E0
constexpr uintptr_t kSetTagCallRva = 0x209C1;      // call [rip+...] -> kSetTagPtrRva, inside 0x20840
constexpr uintptr_t kOptionsReturnRvas[] = {0x1F90F, 0x1FA78, 0x1FA9D};  // after each `call rax` in 0x1F6E0

static const uint8_t kTrialCallBytes[] = {0x48, 0xC7, 0x44, 0x24, 0x20, 0x00, 0x00, 0x00, 0x00,  // mov [rsp+20h],0
                                          0x45, 0x33, 0xC9,                                      // xor r9d,r9d
                                          0x4C, 0x8D, 0x45, 0x80,                                // lea r8,[rbp-80h]
                                          0x48, 0x8B, 0xD6, 0x48, 0x8B, 0xCF,                    // mov rdx,rsi / rcx,rdi
                                          0xE8, 0xD8, 0x2D, 0x00, 0x00};                         // call 0x200E0
static const uint8_t kInputCopyPrologue[] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41,
                                             0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C};
static const uint8_t kOptionsLoadBytes[] = {0x48, 0x8B, 0x05, 0xC9, 0x25, 0x1E, 0x01};
static const uint8_t kSetTagCallBytes[] = {0xFF, 0x15, 0x91, 0x14, 0x1E, 0x01};  // call [rip+0x11E1491]
static const uint8_t kCallRax[] = {0xFF, 0xD0};
// sl::DLSSGOptions (Streamline 2.x, as Encore's own option dumper at 0xC4470 reads it).
constexpr uint32_t kDlssgOptionsGuid[4] = {0xFAC5F1CB, 0x4F362DFD, 0x9E3AE6A1, 0xC5565286};
constexpr size_t kOptGuid = 0x08, kOptVersion = 0x18, kOptFlags = 0x28, kOptHudlessFormat = 0x54, kOptUiFormat = 0x58,
                 kOptUir = 0x70;
constexpr uint32_t kFlagFullscreenMenuDetection = 1u << 4;  // sl::DLSSGFlags::eEnableFullscreenMenuDetection
constexpr uint32_t kFlagRetainResourcesWhenOff = 1u << 3;   // sl::DLSSGFlags::eRetainResourcesWhenOff
constexpr size_t kOptMode = 0x20;                           // sl::DLSSGMode (0 = eOff), as 0x1F6E0 writes it
constexpr size_t kOptFrames = 0x24;                         // numFramesToGenerate (multiplier - 1), as 0x1F6E0 writes it
constexpr size_t kOptCopy = 0x78;  // what Encore's 0x1F6E0 initializes (through +0x74)
constexpr uint8_t kSlTrue = 1;
// sl::Resource / sl::ResourceTag as Encore builds them in 0x20840 (GUIDs read from its .rdata).
static const uint8_t kResourceGuid[16] = {0xCF, 0x70, 0x9D, 0x3A, 0x18, 0x24, 0x72, 0x4B,
                                          0x83, 0x91, 0x13, 0xF8, 0x72, 0x1C, 0x72, 0x61};
static const uint8_t kResourceTagGuid[16] = {0xAD, 0x5A, 0x6A, 0x4C, 0x45, 0xB4, 0x6C, 0x49,
                                             0x87, 0xFF, 0x1A, 0xF3, 0x84, 0x5B, 0xE6, 0x53};
constexpr uint32_t kBufferTypeUIColorAndAlpha = 23;  // sl_consts.h order, confirmed by sl.common's name table
// sl.dlss_g 2.14.16 fetches its UI inputs in slot order HUD-less (type 2), UIAlpha (0x45), UI (0x17) at 0x44E77-0x44EB7;
// 24 (the position in sl.common's name table) was never forwarded to NGX.
constexpr uint32_t kBufferTypeUIAlpha = 0x45;
constexpr uint32_t kLifecycleOnlyValidNow = 0;       // Streamline copies on the command list passed with the tag
constexpr uint32_t kStateNonPixelShaderResource = 0x40;
constexpr size_t kSlotFrameToken = 0x20;             // 0x20840: rcx = [slot+20h] for slSetTagForFrame

using InputCopyFn = bool(__fastcall*)(void* trial, void* slot, void* guides, ID3D12Resource* hudless, void* convert);
using SetOptionsFn = int(__fastcall*)(const void* viewport, void* options);
using SetTagFn = int(__fastcall*)(const void* frame, const void* viewport, const void* tags, uint32_t n, void* cmd);

static uintptr_t g_base;
static bool g_active;
static InputCopyFn o_input_copy;
static bool g_options_detour = true;  // [encore] options_detour
void set_options_detour(bool on) { g_options_detour = on; }

static std::atomic<SetOptionsFn> g_real_set_options;
static bool g_menu_detection = true;  // [encore] menu_detection
static bool g_inputs = true;          // [encore] uir: hand HUD-less/UI to DLSS-G and enable UIR (0 = suspension only)
static std::atomic<bool> g_alpha_only;  // [encore] ui_input = alpha: kBufferTypeUIAlpha (R8) instead of color+alpha
static std::atomic<bool> g_suspended;  // frame generation suspended (menus): options mode forced to eOff
static std::atomic<bool> g_menu_paused;  // reason 1: a game menu, map or loading screen (hudless)
static std::atomic<bool> g_user_off;     // reason 2: turned off in Clarity's interface
static std::wstring g_jsonc_path;
static bool g_track_menu;  // Encore's menu is attached this session (encore_backend)

// RTX Encore's own menu is drawn after our HUD-less/UI capture, so DLSS-G would recompose our UI over frames that
// lack it and the menu would look half transparent. While it is open we hand DLSS-G no HUD-less/UI image.
static std::atomic<bool> g_encore_menu_open;
static int g_menu_vk;

// rtx-encore.jsonc "menuKey" (virtual-key code Encore's menu writes), 0 if absent.
static int read_encore_menu_key() {
    HANDLE h = CreateFileW(g_jsonc_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    std::string text(64 * 1024, '\0');
    DWORD n = 0;
    ReadFile(h, text.data(), static_cast<DWORD>(text.size()), &n, nullptr);
    CloseHandle(h);
    text.resize(n);
    const size_t k = text.find("\"menuKey\"");
    if (k == std::string::npos)
        return 0;
    const int vk = atoi(text.c_str() + text.find(':', k) + 1);
    return vk > 0 && vk < 255 ? vk : 0;
}

bool encore_menu_open() { return g_encore_menu_open.load(); }
// Our menu is part of the UI inputs (hudless marks it). Only a frame where that was impossible goes to DLSS-G without
// HUD-less/UI inputs (frame generation keeps running and interpolates the whole image).
static std::atomic<bool> g_overlay_open;
// DLSS-G evaluations (one per generated frame) and the frame counts DLSS-G was last asked for.
static std::atomic<uint64_t> g_fg_evals;
static std::atomic<unsigned> g_fg_mfc, g_fg_mfc_max;
FgStats fg_stats() {
    FgStats f;
    f.active = g_active;
    if (!g_active)
        return f;
    f.suspended = g_suspended.load();
    f.menu_paused = g_menu_paused.load();
    f.user_off = g_user_off.load();
    f.encore_menu = g_encore_menu_open.load();
    f.overlay = g_overlay_open.load();
    f.runtime_max = static_cast<int>(*reinterpret_cast<const uint32_t*>(g_base + 0x11CAEC0));
    f.generated_per_frame = g_fg_mfc.load(std::memory_order_relaxed);
    f.generated_max = g_fg_mfc_max.load(std::memory_order_relaxed);
    f.evaluations = g_fg_evals.load(std::memory_order_relaxed);
    return f;
}

void set_overlay_open(bool open) {
    if (g_overlay_open.exchange(open) != open)
        logf("encore_uir: menu %s: HUD-less/UI inputs %s", open ? "not markable" : "closed or marked",
             open ? "paused (frame generation continues)" : "resumed");
}

// Diagnostics (read-only): the Encore values that decide the multiplier limit, logged when they change.
//   0x1922361 D157 midpoint-fix qualification (pre-Blackwell MFG), 0x11CAEC0 runtime maximum factor,
//   0x11D4F80 menu capability struct (+0 route, +8 maximum factor the menu offers).
static void log_encore_mfg_state() {
    static uint32_t last[4] = {~0u, ~0u, ~0u, ~0u};
    const uint32_t now[4] = {*reinterpret_cast<const uint8_t*>(g_base + 0x1922361),
                             *reinterpret_cast<const uint32_t*>(g_base + 0x11CAEC0),
                             *reinterpret_cast<const uint32_t*>(g_base + 0x11D4F80),
                             *reinterpret_cast<const uint32_t*>(g_base + 0x11D4F88)};
    if (memcmp(now, last, sizeof(now)) == 0)
        return;
    memcpy(last, now, sizeof(now));
    logf("encore_uir: Encore MFG state: midpoint-fix %u, runtime maximum %u, menu route %u, menu maximum %u", now[0],
         now[1], now[2], now[3]);
}

// Encore's menu visibility: the byte SetMenuVisible (0x3FE6A0) writes with xchg and every UI backend reads before
// drawing the menu window, e.g. 0x3FB7E6: movzx eax, byte [rip+0x1542463] -> 0x193DC50. Encore's D3D11 UI backend
// (0x421020) composites the menu into the image DLSS-G receives; our HUD-less/UI alpha lack it, so with them DLSS-G
// recomposes generated frames without the menu (it looks half transparent). While it is visible we hand over no
// HUD-less/UI image and DLSS-G interpolates the full frame, menu included.
constexpr uintptr_t kMenuVisibleRva = 0x193DC50;
constexpr uintptr_t kMenuReaderRva = 0x3FB7E6;
static const uint8_t kMenuReaderBytes[] = {0x0F, 0xB6, 0x05, 0x63, 0x24, 0x54, 0x01};
static const volatile uint8_t* g_menu_visible;  // null: version guard failed, key-tracking fallback

// Render thread, once per frame.
static void update_encore_menu() {
    static bool init, toggled, was_down;
    if (!init) {
        init = true;
        if (memcmp(reinterpret_cast<const void*>(g_base + kMenuReaderRva), kMenuReaderBytes,
                   sizeof(kMenuReaderBytes)) == 0)
            g_menu_visible = reinterpret_cast<const volatile uint8_t*>(g_base + kMenuVisibleRva);
        g_menu_vk = read_encore_menu_key();
        if (!g_menu_vk)
            g_menu_vk = VK_INSERT;
        logf("encore_uir: RTX Encore menu visibility from %s",
             g_menu_visible ? "Encore's menu state (0x193DC50)" : "its key (fallback: version guard mismatch)");
    }
    bool open;
    if (g_menu_visible) {
        open = *g_menu_visible != 0;
    } else {  // fallback: menu key toggles, Escape closes
        const bool down = (GetAsyncKeyState(g_menu_vk) & 0x8000) != 0;
        if (down && !was_down)
            toggled = !toggled;
        was_down = down;
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000)
            toggled = false;
        open = toggled;
    }
    if (g_encore_menu_open.exchange(open) != open)
        logf("encore_uir: RTX Encore menu %s: HUD-less/UI inputs %s%s", open ? "visible" : "hidden",
             open ? "paused (DLSS-G interpolates the full frame)" : "resumed",
             g_suspended.load() ? "; frame generation paused for a game menu" : "");
}

void set_ui_alpha_only(bool on) { g_alpha_only = on; }
void set_inputs(bool on) { g_inputs = on; }
bool ui_alpha_only() { return g_alpha_only; }
static DXGI_FORMAT ui_fmt() { return g_alpha_only ? DXGI_FORMAT_R8_UNORM : kUiFormat; }

// Forces mode eOff (keeping resources) while suspended; `p` keeps Encore's mode otherwise.
static void apply_suspension(uint8_t* p) {
    if (!g_suspended.load())
        return;
    const uint32_t off = 0;
    memcpy(p + kOptMode, &off, sizeof(off));
    uint32_t flags;
    memcpy(&flags, p + kOptFlags, sizeof(flags));
    flags |= kFlagRetainResourcesWhenOff;
    memcpy(p + kOptFlags, &flags, sizeof(flags));
}

void set_menu_detection(bool on) { g_menu_detection = on; }

// NVIDIA (ProgrammingGuideDLSS_G.md): with kBufferTypeUIColorAndAlpha tagged, eEnableFullscreenMenuDetection lets
// DLSS-G stop generating frames on full-screen menus (map, inventory).
static void patch_flags(uint8_t* p) {
    if (!g_menu_detection)
        return;
    uint32_t flags;
    memcpy(&flags, p + kOptFlags, sizeof(flags));
    flags |= kFlagFullscreenMenuDetection;
    memcpy(p + kOptFlags, &flags, sizeof(flags));
}

// ---- Shared ring of HUD-less + UI textures ---------------------------------------------------------------------------
// Created on Encore's D3D12 device (the guides' device) by the present thread, opened on D3D11 by the render thread.
// ready fence:   D3D11 signals after both copies of a frame; the guides' queue waits for it before the tag copies.
// release fence: the guides' queue signals after Streamline's copies; D3D11 waits for it before reusing a slot.
constexpr int kRing = 3;
struct Shared {
    std::mutex m;
    UINT want_w = 0, want_h = 0;
    DXGI_FORMAT want_fmt = DXGI_FORMAT_UNKNOWN;
    bool broken = false;
    uint32_t gen = 0;
    // D3D12 side (present thread).
    ID3D12Device* dev12 = nullptr;
    ID3D12Resource* hud12[kRing] = {};
    ID3D12Resource* ui12[kRing] = {};
    ID3D12CommandAllocator* alloc[kRing] = {};
    UINT64 alloc_done[kRing] = {};  // release value after which alloc[i] may be reset
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence* ready12 = nullptr;
    ID3D12Fence* release12 = nullptr;
    UINT64 release_value = 0;
    UINT have_w = 0, have_h = 0;
    DXGI_FORMAT have_fmt = DXGI_FORMAT_UNKNOWN;
    HANDLE hud_h[kRing] = {}, ui_h[kRing] = {}, ready_h = nullptr, release_h = nullptr;
    UINT64 consumed = 0;
    // D3D11 side (render thread).
    ID3D11Texture2D* hud11[kRing] = {};
    ID3D11ShaderResourceView* hud_srv11[kRing] = {};
    ID3D11Texture2D* ui11[kRing] = {};
    ID3D11Fence* ready11 = nullptr;
    ID3D11Fence* release11 = nullptr;
    uint32_t gen11 = 0;
    UINT64 value11 = 0;
    int next_slot = 0;
    int cur_slot = -1;           // slot holding this frame's HUD-less copy
    UINT64 slot_free[kRing] = {};  // release value that frees each slot (written by the present thread)
    // Published by the render thread for the present thread.
    uint32_t ready_gen = 0;
    UINT64 ready_value = 0;
    int ready_slot = -1;
    // Options re-send (present thread).
    uint8_t last_opts[0x100] = {};
    bool have_opts = false;
    uint32_t sent_hud_fmt = 0, sent_ui_fmt = 0;
    // Stats.
    uint64_t submitted = 0, tagged = 0, ui_tagged = 0, missing = 0, ui_skipped = 0, reused_wait = 0;
};
static Shared g_s;
static std::atomic<uint64_t> g_options_patched;

bool active() { return g_active; }

static DXGI_FORMAT typed(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_B8G8R8X8_TYPELESS: return DXGI_FORMAT_B8G8R8X8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return f;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

template <class T> static void release(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}
static void close(HANDLE& h) {
    if (h) {
        CloseHandle(h);
        h = nullptr;
    }
}

static void release12() {
    for (int i = 0; i < kRing; ++i) {
        release(g_s.hud12[i]);
        release(g_s.ui12[i]);
        release(g_s.alloc[i]);
        close(g_s.hud_h[i]);
        close(g_s.ui_h[i]);
        g_s.alloc_done[i] = 0;
    }
    release(g_s.list);
    release(g_s.ready12);
    release(g_s.release12);
    close(g_s.ready_h);
    close(g_s.release_h);
}

static HRESULT shared_texture(DXGI_FORMAT fmt, ID3D12Resource** tex, HANDLE* h) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = g_s.want_w;
    rd.Height = g_s.want_h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // Simultaneous access: written by D3D11, read by Streamline's copy on D3D12; the layout does not depend on the
    // state the tags declare (NON_PIXEL_SHADER_RESOURCE).
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    HRESULT hr = g_s.dev12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_SHARED, &rd, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, IID_PPV_ARGS(tex));
    if (SUCCEEDED(hr))
        hr = g_s.dev12->CreateSharedHandle(*tex, nullptr, GENERIC_ALL, nullptr, h);
    return hr;
}

// Present thread, g_s.m held.
static bool create12() {
    release12();
    HRESULT hr = S_OK;
    for (int i = 0; i < kRing && SUCCEEDED(hr); ++i) {
        hr = shared_texture(g_s.want_fmt, &g_s.hud12[i], &g_s.hud_h[i]);
        if (SUCCEEDED(hr))
            hr = shared_texture(ui_fmt(), &g_s.ui12[i], &g_s.ui_h[i]);
        if (SUCCEEDED(hr))
            hr = g_s.dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_s.alloc[i]));
    }
    if (SUCCEEDED(hr))
        hr = g_s.dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_s.alloc[0], nullptr,
                                          IID_PPV_ARGS(&g_s.list));
    if (SUCCEEDED(hr))
        hr = g_s.list->Close();
    if (SUCCEEDED(hr))
        hr = g_s.dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_s.ready12));
    if (SUCCEEDED(hr))
        hr = g_s.dev12->CreateSharedHandle(g_s.ready12, nullptr, GENERIC_ALL, nullptr, &g_s.ready_h);
    if (SUCCEEDED(hr))
        hr = g_s.dev12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&g_s.release12));
    if (SUCCEEDED(hr))
        hr = g_s.dev12->CreateSharedHandle(g_s.release12, nullptr, GENERIC_ALL, nullptr, &g_s.release_h);
    ++g_s.gen;
    g_s.consumed = 0;
    g_s.release_value = 0;
    if (FAILED(hr)) {
        release12();
        g_s.broken = true;
        logf("encore_uir: D3D12 HUD-less/UI ring %ux%u format %d failed 0x%08lx; UIR off for this session",
             g_s.want_w, g_s.want_h, (int)g_s.want_fmt, hr);
        return false;
    }
    g_s.have_w = g_s.want_w;
    g_s.have_h = g_s.want_h;
    g_s.have_fmt = g_s.want_fmt;
    logf("encore_uir: D3D12 HUD-less (format %d) + UI (format %d) ring x%d, %ux%u, device %p (generation %u)",
         (int)g_s.have_fmt, (int)ui_fmt(), kRing, g_s.have_w, g_s.have_h, g_s.dev12, g_s.gen);
    return true;
}

// Present thread: once the formats are known, re-send Encore's last present-route options with them, so DLSS-G
// (re)creates its UIR resources for the real HUD-less and UI formats.
static void resend_options_if_needed(const void* viewport) {
    const uint32_t hud = static_cast<uint32_t>(g_s.have_fmt), ui = static_cast<uint32_t>(ui_fmt());
    if (!g_s.have_opts || !hud || (g_s.sent_hud_fmt == hud && g_s.sent_ui_fmt == ui))
        return;
    SetOptionsFn real = g_real_set_options.load();
    if (!real)
        return;
    alignas(16) uint8_t opts[sizeof(g_s.last_opts)];
    memcpy(opts, g_s.last_opts, sizeof(opts));
    opts[kOptUir] = kSlTrue;
    patch_flags(opts);
    apply_suspension(opts);
    memcpy(opts + kOptHudlessFormat, &hud, sizeof(hud));
    memcpy(opts + kOptUiFormat, &ui, sizeof(ui));
    int r = real(viewport, opts);
    g_s.sent_hud_fmt = hud;
    g_s.sent_ui_fmt = ui;
    logf("encore_uir: present-route DLSS-G options re-sent with hudLessBufferFormat %u, uiBufferFormat %u: %d", hud,
         ui, r);
}

// Render thread (the thread Encore sets options on in KCD): suspend or resume frame generation by re-sending
// Encore's last present-route options with mode eOff (resources retained) or with Encore's own mode.
// Two independent reasons: a game menu / map / loading screen (hudless) and the user's own switch (Clarity's
// interface). Frame generation runs only when neither holds.
static void update_suspension();
void set_fg_suspended(bool on) {
    g_menu_paused = on;
    update_suspension();
}
void set_fg_enabled(bool on) {
    if (g_user_off.exchange(!on) != !on)
        logf("encore_uir: frame generation %s in Clarity's interface", on ? "enabled" : "turned off");
    update_suspension();
}
bool fg_enabled() { return !g_user_off.load(); }

static void update_suspension() {
    const bool on = g_menu_paused.load() || g_user_off.load();
    if (!g_active || g_suspended.exchange(on) == on)
        return;
    std::lock_guard lock(g_s.m);
    SetOptionsFn real = g_real_set_options.load();
    if (!g_s.have_opts || !real) {
        logf("encore_uir: frame generation %s requested before Encore set options; applied on its next call",
             on ? "suspension" : "resume");
        return;
    }
    alignas(16) uint8_t opts[sizeof(g_s.last_opts)];
    memcpy(opts, g_s.last_opts, sizeof(opts));
    apply_suspension(opts);
    uint32_t mode;
    memcpy(&mode, opts + kOptMode, sizeof(mode));
    const int r = real(reinterpret_cast<const void*>(g_base + kViewportRva), opts);
    logf("encore_uir: frame generation %s: DLSS-G options mode %u -> %d", on ? "suspended" : "resumed", mode, r);
}

// Render thread, once per frame (hudless::on_end_frame).
void on_frame() {
    if (!g_active)
        return;
    if (g_track_menu)  // only while Encore's menu module is attached
        update_encore_menu();
    log_encore_mfg_state();
}

// Present thread, inside the present trial, before Encore's tag copies. Returns this frame's HUD-less texture (and
// sets *ui_slot) after making the guides' queue wait for the D3D11 copies, or null (stock behaviour).
static ID3D12Resource* consume(void* guides, int* ui_slot) {
    *ui_slot = -1;
    auto* g = static_cast<IUnknown**>(guides);
    IUnknown* queue_unk = g[0];  // ID3D12CommandQueue: executes the tag copy list
    IUnknown* depth_unk = g[1];  // ID3D12Resource: depth guide
    if (!queue_unk || !depth_unk)
        return nullptr;
    std::lock_guard lock(g_s.m);
    if (g_s.broken)
        return nullptr;
    if (!g_s.dev12) {
        ID3D12Resource* depth = nullptr;
        if (FAILED(depth_unk->QueryInterface(IID_PPV_ARGS(&depth))))
            return nullptr;
        HRESULT hr = depth->GetDevice(IID_PPV_ARGS(&g_s.dev12));
        depth->Release();
        if (FAILED(hr)) {
            g_s.broken = true;
            logf("encore_uir: guides' D3D12 device unavailable 0x%08lx; UIR off", hr);
            return nullptr;
        }
        logf("encore_uir: Encore present-route D3D12 device %p", g_s.dev12);
    }
    if (g_s.want_fmt != DXGI_FORMAT_UNKNOWN &&
        (!g_s.hud12[0] || g_s.want_w != g_s.have_w || g_s.want_h != g_s.have_h || g_s.want_fmt != g_s.have_fmt)) {
        if (create12())
            resend_options_if_needed(reinterpret_cast<const void*>(g_base + kViewportRva));
        return nullptr;  // the render thread opens the ring next frame
    }
    if (!g_s.hud12[0] || g_s.ready_gen != g_s.gen || g_s.ready_value <= g_s.consumed || g_s.ready_slot < 0) {
        ++g_s.missing;
        return nullptr;
    }
    if (g_s.ready12->GetCompletedValue() < g_s.ready_value) {
        ID3D12CommandQueue* queue = nullptr;
        if (FAILED(queue_unk->QueryInterface(IID_PPV_ARGS(&queue))))
            return nullptr;
        const HRESULT hr = queue->Wait(g_s.ready12, g_s.ready_value);
        queue->Release();
        if (FAILED(hr)) {
            ++g_s.missing;
            return nullptr;
        }
    }
    g_s.consumed = g_s.ready_value;
    ++g_s.tagged;
    *ui_slot = g_s.ready_slot;
    return g_s.hud12[g_s.ready_slot];
}

// Present thread, after Encore's input copy succeeded: tag the UI layer on our own list (Streamline copies it there),
// execute it on the guides' queue, then signal the release fence for the slot.
static void tag_ui_and_release(void* slot_ctx, void* guides, int slot) {
    auto* queue_unk = static_cast<IUnknown**>(guides)[0];
    ID3D12CommandQueue* queue = nullptr;
    if (FAILED(queue_unk->QueryInterface(IID_PPV_ARGS(&queue))))
        return;
    std::lock_guard lock(g_s.m);
    auto set_tag = *reinterpret_cast<SetTagFn*>(g_base + kSetTagPtrRva);
    const void* frame = *reinterpret_cast<void**>(static_cast<uint8_t*>(slot_ctx) + kSlotFrameToken);
    bool ui_ok = false;
    if (set_tag && frame && g_s.release12->GetCompletedValue() >= g_s.alloc_done[slot] &&
        SUCCEEDED(g_s.alloc[slot]->Reset()) && SUCCEEDED(g_s.list->Reset(g_s.alloc[slot], nullptr))) {
        alignas(16) uint8_t res[0x80] = {};
        memcpy(res + 0x08, kResourceGuid, 16);
        *reinterpret_cast<uint64_t*>(res + 0x18) = 1;      // version
        res[0x20] = 0;                                     // ResourceType::eTex2d
        *reinterpret_cast<void**>(res + 0x28) = g_s.ui12[slot];
        *reinterpret_cast<uint32_t*>(res + 0x40) = kStateNonPixelShaderResource;
        alignas(16) uint8_t tag[0x40] = {};
        memcpy(tag + 0x08, kResourceTagGuid, 16);
        *reinterpret_cast<uint64_t*>(tag + 0x18) = 1;      // version
        *reinterpret_cast<void**>(tag + 0x20) = res;
        *reinterpret_cast<uint32_t*>(tag + 0x28) = g_alpha_only ? kBufferTypeUIAlpha : kBufferTypeUIColorAndAlpha;
        *reinterpret_cast<uint32_t*>(tag + 0x2C) = kLifecycleOnlyValidNow;
        *reinterpret_cast<uint32_t*>(tag + 0x38) = g_s.have_w;  // extent {top, left, width, height}
        *reinterpret_cast<uint32_t*>(tag + 0x3C) = g_s.have_h;
        int r = set_tag(frame, reinterpret_cast<const void*>(g_base + kViewportRva), tag, 1, g_s.list);
        if (SUCCEEDED(g_s.list->Close()) && r == 0) {
            ID3D12CommandList* lists[] = {g_s.list};
            queue->ExecuteCommandLists(1, lists);
            ui_ok = true;
            ++g_s.ui_tagged;
        } else if (g_s.ui_skipped < 4) {
            logf("encore_uir: UI color/alpha tag refused: %d", r);
        }
    }
    if (!ui_ok)
        ++g_s.ui_skipped;
    queue->Signal(g_s.release12, ++g_s.release_value);
    queue->Release();
    g_s.alloc_done[slot] = g_s.release_value;
    g_s.slot_free[slot] = g_s.release_value;
    if (g_s.tagged == 1 || g_s.tagged % 3600 == 0)
        logf("encore_uir: tagged HUD-less %llu / UI %llu (UI skipped %llu) present-trial frames, %llu without a fresh "
             "image, copies %llu, slot waits %llu, options patched %llu", g_s.tagged, g_s.ui_tagged, g_s.ui_skipped,
             g_s.missing, g_s.submitted, g_s.reused_wait, g_options_patched.load());
}

// Render thread, g_s.m held: opens the current generation on D3D11. False if not ready.
static bool open11(ID3D11DeviceContext* ctx) {
    if (g_s.gen11 == g_s.gen && g_s.hud11[0])
        return true;
    if (!g_s.hud12[0] || !g_s.ready_h)
        return false;
    for (int i = 0; i < kRing; ++i) {
        release(g_s.hud_srv11[i]);
        release(g_s.hud11[i]);
        release(g_s.ui11[i]);
    }
    release(g_s.ready11);
    release(g_s.release11);
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    ID3D11Device1* dev1 = nullptr;
    ID3D11Device5* dev5 = nullptr;
    HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&dev1));
    if (SUCCEEDED(hr))
        hr = dev->QueryInterface(IID_PPV_ARGS(&dev5));
    for (int i = 0; i < kRing && SUCCEEDED(hr); ++i) {
        hr = dev1->OpenSharedResource1(g_s.hud_h[i], IID_PPV_ARGS(&g_s.hud11[i]));
        if (SUCCEEDED(hr))
            dev->CreateShaderResourceView(g_s.hud11[i], nullptr, &g_s.hud_srv11[i]);  // optional
        if (SUCCEEDED(hr))
            hr = dev1->OpenSharedResource1(g_s.ui_h[i], IID_PPV_ARGS(&g_s.ui11[i]));
    }
    if (SUCCEEDED(hr))
        hr = dev5->OpenSharedFence(g_s.ready_h, IID_PPV_ARGS(&g_s.ready11));
    if (SUCCEEDED(hr))
        hr = dev5->OpenSharedFence(g_s.release_h, IID_PPV_ARGS(&g_s.release11));
    release(dev5);
    release(dev1);
    dev->Release();
    if (FAILED(hr)) {
        g_s.broken = true;
        logf("encore_uir: opening the shared ring on D3D11 failed 0x%08lx; UIR off", hr);
        return false;
    }
    for (int i = 0; i < kRing; ++i) {
        close(g_s.hud_h[i]);
        close(g_s.ui_h[i]);
        g_s.slot_free[i] = 0;
    }
    close(g_s.ready_h);
    close(g_s.release_h);
    g_s.gen11 = g_s.gen;
    g_s.value11 = 0;
    g_s.next_slot = 0;
    g_s.cur_slot = -1;
    logf("encore_uir: D3D11 side of the ring open (generation %u)", g_s.gen11);
    return true;
}

// Render thread, g_s.m held: the slot this frame's HUD-less image goes into, or -1.
static int acquire_slot(ID3D11DeviceContext* ctx, UINT w, UINT h, DXGI_FORMAT f) {
    if (g_s.broken)
        return -1;
    g_s.want_w = w;
    g_s.want_h = h;
    g_s.want_fmt = f;
    g_s.cur_slot = -1;
    if (!g_s.hud12[0] || g_s.have_w != w || g_s.have_h != h || g_s.have_fmt != f || !open11(ctx))
        return -1;  // the present thread (re)creates the ring
    const int slot = g_s.next_slot;
    if (g_s.slot_free[slot] && g_s.release11->GetCompletedValue() < g_s.slot_free[slot]) {
        ID3D11DeviceContext4* ctx4 = nullptr;
        if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4))))
            return -1;
        const HRESULT hr = ctx4->Wait(g_s.release11, g_s.slot_free[slot]);
        ctx4->Release();
        if (FAILED(hr))
            return -1;
        ++g_s.reused_wait;
    }
    return slot;
}

ID3D11Texture2D* begin_hudless(ID3D11DeviceContext* ctx, UINT w, UINT h, DXGI_FORMAT f) {
    if (!g_active || !g_inputs || g_encore_menu_open.load() || !ctx)
        return nullptr;
    std::lock_guard lock(g_s.m);
    const int slot = acquire_slot(ctx, w, h, f);
    if (slot < 0)
        return nullptr;
    g_s.cur_slot = slot;
    return g_s.hud11[slot];
}

ID3D11ShaderResourceView* copy_hudless(ID3D11DeviceContext* ctx, ID3D11Resource* src) {
    if (!g_active || !g_inputs || g_encore_menu_open.load() || !ctx || !src)
        return nullptr;
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(src->QueryInterface(IID_PPV_ARGS(&tex))))
        return nullptr;
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    tex->Release();
    DXGI_FORMAT f = typed(d.Format);
    if (f == DXGI_FORMAT_UNKNOWN || d.SampleDesc.Count != 1 || d.ArraySize != 1 || d.MipLevels != 1)
        return nullptr;
    std::lock_guard lock(g_s.m);
    const int slot = acquire_slot(ctx, d.Width, d.Height, f);
    if (slot < 0)
        return nullptr;
    ctx->CopyResource(g_s.hud11[slot], src);
    g_s.cur_slot = slot;
    // UI closure compares raw encoded values. Keep its private UNORM copy for typed sRGB input.
    if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)
        return nullptr;
    auto* view = g_s.hud_srv11[slot];
    if (view)
        view->AddRef();
    return view;
}

void finish_frame(ID3D11DeviceContext* ctx, ID3D11Resource* ui) {
    if (!g_active || !g_inputs || g_encore_menu_open.load() || g_overlay_open.load() || !ctx || !ui)
        return;
    std::lock_guard lock(g_s.m);
    if (g_s.broken || g_s.cur_slot < 0 || g_s.gen11 != g_s.gen)
        return;
    const int slot = g_s.cur_slot;
    g_s.cur_slot = -1;
    ID3D11DeviceContext4* ctx4 = nullptr;
    if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(&ctx4))))
        return;
    ctx->CopyResource(g_s.ui11[slot], ui);
    ++g_s.value11;
    ctx4->Signal(g_s.ready11, g_s.value11);
    ctx4->Release();
    ctx->Flush();  // the D3D12 queue waits for this value; make sure it reaches the GPU
    g_s.ready_gen = g_s.gen11;
    g_s.ready_value = g_s.value11;
    g_s.ready_slot = slot;
    g_s.next_slot = (slot + 1) % kRing;
    ++g_s.submitted;
}

// ---- Hooks ----------------------------------------------------------------------------------------------------------
static bool __fastcall hk_input_copy(void* trial, void* slot, void* guides, ID3D12Resource* hudless, void* convert) {
    int ui_slot = -1;
    if (!hudless && guides && reinterpret_cast<uintptr_t>(_ReturnAddress()) == g_base + kTrialReturnRva) {
        if (ID3D12Resource* h = consume(guides, &ui_slot))
            hudless = h;
    }
    const bool ok = o_input_copy(trial, slot, guides, hudless, convert);
    if (ui_slot >= 0) {
        if (ok) {
            tag_ui_and_release(slot, guides, ui_slot);
        } else {
            // Encore refused this frame's inputs: free the slot without a UI tag.
            IUnknown* q = static_cast<IUnknown**>(guides)[0];
            ID3D12CommandQueue* queue = nullptr;
            if (q && SUCCEEDED(q->QueryInterface(IID_PPV_ARGS(&queue)))) {
                std::lock_guard lock(g_s.m);
                queue->Signal(g_s.release12, ++g_s.release_value);
                g_s.slot_free[ui_slot] = g_s.alloc_done[ui_slot] = g_s.release_value;
                queue->Release();
            }
        }
    }
    return ok;
}

static int __fastcall hk_set_options(const void* viewport, void* options) {
    const auto ra = reinterpret_cast<uintptr_t>(_ReturnAddress());
    bool ours = false;
    for (uintptr_t r : kOptionsReturnRvas)
        ours = ours || ra == g_base + r;
    if (ours && options) {
        auto* p = static_cast<uint8_t*>(options);
        uint64_t version;
        memcpy(&version, p + kOptVersion, sizeof(version));
        if (memcmp(p + kOptGuid, kDlssgOptionsGuid, sizeof(kDlssgOptionsGuid)) == 0 && version >= 4) {
            const uint8_t before = p[kOptUir];
            if (g_inputs) {
                p[kOptUir] = kSlTrue;
                patch_flags(p);
            }
            uint32_t hud, ui = static_cast<uint32_t>(ui_fmt());
            {
                std::lock_guard lock(g_s.m);
                hud = static_cast<uint32_t>(g_s.have_fmt);
                if (hud && g_inputs) {
                    memcpy(p + kOptHudlessFormat, &hud, sizeof(hud));
                    memcpy(p + kOptUiFormat, &ui, sizeof(ui));
                }
                memcpy(g_s.last_opts, p, kOptCopy);  // Encore's own mode, before any suspension
                memset(g_s.last_opts + kOptCopy, 0, sizeof(g_s.last_opts) - kOptCopy);
                g_s.have_opts = true;
                g_s.sent_hud_fmt = hud;
                g_s.sent_ui_fmt = hud ? ui : 0;
            }
            apply_suspension(p);
            uint64_t n = ++g_options_patched;
            if (n <= 8)
                logf("encore_uir: present-route DLSS-G options (v%llu, call +0x%llx): enableUserInterfaceRecomposition "
                     "%u -> 1, hudLessBufferFormat %u, uiBufferFormat %u, flags 0x%x", version,
                     (unsigned long long)(ra - g_base), before, hud, hud ? ui : 0,
                     *reinterpret_cast<uint32_t*>(p + kOptFlags));
        }
    }
    SetOptionsFn real = g_real_set_options.load();
    int r = real ? real(viewport, options) : -1;
    if (ours && g_options_patched.load() <= 8)
        logf("encore_uir: slDLSSGSetOptions -> %d", r);
    return r;
}

// ---- NGX probe: what DLSS-G actually receives ----------------------------------------------------------------------
using NgxCreateFn = NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*,
                                               NVSDK_NGX_Handle**);
using NgxEvalFn = NVSDK_NGX_Result(__cdecl*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*,
                                             const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
static NgxCreateFn o_ngx_create;
static NgxEvalFn o_ngx_eval;

static int get_uir(const NVSDK_NGX_Parameter* p) {
    int v = -1;
    if (NVSDK_NGX_FAILED(p->Get(NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled, &v)))
        return -1;
    return v;
}

static NVSDK_NGX_Result __cdecl hk_ngx_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature id,
                                              NVSDK_NGX_Parameter* p, NVSDK_NGX_Handle** out) {
    NVSDK_NGX_Result r = o_ngx_create(list, id, p, out);
    if (id == NVSDK_NGX_Feature_FrameGeneration && p)
        logf("ngx probe: DLSS-G CreateFeature -> 0x%08x, UserInterfaceRecompositionEnabled %d", (unsigned)r,
             get_uir(p));
    return r;
}

static NVSDK_NGX_Result __cdecl hk_ngx_eval(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* h,
                                            const NVSDK_NGX_Parameter* p, PFN_NVSDK_NGX_ProgressCallback cb) {
    if (p) {
        ID3D12Resource* bb = nullptr;
        if (NVSDK_NGX_SUCCEED(p->Get(NVSDK_NGX_DLSSG_Parameter_Backbuffer, &bb)) && bb) {
            ID3D12Resource* hud = nullptr;
            ID3D12Resource* ui = nullptr;
            ID3D12Resource* ui_alpha = nullptr;
            p->Get(NVSDK_NGX_DLSSG_Parameter_HUDLess, &hud);
            p->Get(NVSDK_NGX_DLSSG_Parameter_UI, &ui);
            p->Get(NVSDK_NGX_DLSSG_Parameter_UIAlpha, &ui_alpha);
            unsigned frames = 0, frames_max = 0;
            p->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, &frames);
            p->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &frames_max);
            const int uir = get_uir(p);
            g_fg_evals.fetch_add(1, std::memory_order_relaxed);
            g_fg_mfc.store(frames, std::memory_order_relaxed);
            g_fg_mfc_max.store(frames_max, std::memory_order_relaxed);
            static int last = -100;
            static uint64_t n;
            const int key = (hud ? 1 : 0) | (ui ? 2 : 0) | (ui_alpha ? 1024 : 0) | ((uir & 0xFF) << 2) |
                            static_cast<int>((frames & 0xF) << 12) | static_cast<int>((frames_max & 0xF) << 16);
            ++n;
            // One early sample to check intro pacing against evaluation #1 before the first scene.
            if (key != last || n == 121 || n % 3600 == 0) {
                logf("ngx probe: DLSS-G evaluate #%llu: HUDLess %s, UI %s, UIAlpha %s, UserInterfaceRecompositionEnabled %d, "
                     "MultiFrameCount %u (max %u)", n, hud ? "set" : "none", ui ? "set" : "none",
                     ui_alpha ? "set" : "none", uir, frames, frames_max);
                last = key;
            }
        }
    }
    return o_ngx_eval(list, h, p, cb);
}

static bool hook_ngx() {
    HMODULE ngx = GetModuleHandleW(L"_nvngx.dll");
    if (!ngx)
        return false;
    void* c = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_CreateFeature"));
    void* e = reinterpret_cast<void*>(GetProcAddress(ngx, "NVSDK_NGX_D3D12_EvaluateFeature"));
    MH_STATUS sc = c ? MH_CreateHook(c, &hk_ngx_create, reinterpret_cast<void**>(&o_ngx_create)) : MH_ERROR_NOT_EXECUTABLE;
    MH_STATUS se = e ? MH_CreateHook(e, &hk_ngx_eval, reinterpret_cast<void**>(&o_ngx_eval)) : MH_ERROR_NOT_EXECUTABLE;
    if (sc == MH_OK)
        MH_EnableHook(c);
    if (se == MH_OK)
        MH_EnableHook(e);
    logf("ngx probe: _nvngx.dll %p D3D12 CreateFeature %s, EvaluateFeature %s", ngx, MH_StatusToString(sc),
         MH_StatusToString(se));
    return true;
}

// ---- Hidden DLAA: keep Encore's capture, skip the inference ---------------------------------------------------------
// Encore reads the game's motion vectors and depth from our D3D11 DLSS call: it hooks _nvngx.dll's
// NVSDK_NGX_D3D11_EvaluateFeature(_C) (installer 0x14EC40; hooks 0x0DA010 / 0x0DB8A0) and, after its own capture,
// calls the real function through its trampolines at 0x18DA890 / 0x18DA898 (call sites 0x6FE33 / 0x6FD79, then its
// completion callback with the result). With the game's own AA on screen the DLAA output is never shown, so the
// inference (~1 ms at 1440p on Ampere) is pure cost. We put a pass-through under Encore's hook: Encore still sees and
// captures every call; only the inference is skipped while requested, and the call reports success.
constexpr uintptr_t kNgxTrampolineRvas[2] = {0x18DA890, 0x18DA898};
constexpr uintptr_t kNgxTrampolineCallRvas[2] = {0x6FE33, 0x6FD79};  // FF 15 rel32 -> the trampoline slot
using Ngx11EvalFn = NVSDK_NGX_Result(__cdecl*)(void* ctx, const void* handle, const void* params, void* callback);
static std::atomic<Ngx11EvalFn> g_ngx11_real[2];
static std::atomic<bool> g_skip_sr;
static std::atomic<uint64_t> g_sr_skipped, g_sr_passed;
static int g_ngx11_state;  // 0 untried, 1 guards ok, -1 guards differ

template <int I>
static NVSDK_NGX_Result __cdecl hk_ngx11_eval(void* ctx, const void* handle, const void* params, void* callback) {
    if (g_skip_sr.load(std::memory_order_relaxed)) {
        g_sr_skipped.fetch_add(1, std::memory_order_relaxed);
        return NVSDK_NGX_Result_Success;
    }
    g_sr_passed.fetch_add(1, std::memory_order_relaxed);
    return g_ngx11_real[I].load()(ctx, handle, params, callback);
}

// Render thread, before each of our DLSS evaluations: (re)inserts the pass-through if Encore (re)created its hooks.
bool ensure_sr_passthrough() {
    if (!g_active || g_ngx11_state < 0)
        return false;
    if (g_ngx11_state == 0) {
        bool ok = true;
        for (int i = 0; i < 2; ++i) {
            const auto* p = reinterpret_cast<const uint8_t*>(g_base + kNgxTrampolineCallRvas[i]);
            int32_t rel;
            memcpy(&rel, p + 2, sizeof(rel));
            ok = ok && p[0] == 0xFF && p[1] == 0x15 && kNgxTrampolineCallRvas[i] + 6 + rel == kNgxTrampolineRvas[i];
        }
        g_ngx11_state = ok ? 1 : -1;
        if (!ok) {
            logf("encore_uir: Encore's NGX D3D11 call sites differ; hidden DLAA keeps running");
            return false;
        }
    }
    void* const mine[2] = {reinterpret_cast<void*>(&hk_ngx11_eval<0>), reinterpret_cast<void*>(&hk_ngx11_eval<1>)};
    bool any = false;
    for (int i = 0; i < 2; ++i) {
        auto* slot = reinterpret_cast<void* volatile*>(g_base + kNgxTrampolineRvas[i]);
        void* cur = *slot;
        if (cur == mine[i]) {
            any = true;
            continue;
        }
        if (!cur)
            continue;  // that export is not hooked by Encore
        g_ngx11_real[i].store(reinterpret_cast<Ngx11EvalFn>(cur));
        if (InterlockedCompareExchangePointer(const_cast<void**>(slot), mine[i], cur) == cur) {
            logf("encore_uir: pass-through under Encore's NGX D3D11 evaluate %s (trampoline %p)", i ? "_C" : "", cur);
            any = true;
        }
    }
    return any;
}
void set_skip_sr_inference(bool on) { g_skip_sr.store(on, std::memory_order_relaxed); }
uint64_t sr_inferences_skipped() { return g_sr_skipped.load(std::memory_order_relaxed); }

// Wraps slDLSSGSetOptions and installs the NGX probe once _nvngx.dll is loaded, before DLSS-G is created.
// Encore resolves the pointer at Streamline start (0x1F0C0) and clears it on reset (0x1BD20). Whatever module owns
// the resolved function becomes Encore's "active wrapper" (0x118D00 -> 0x1835F40), and its runtime multiplier
// ceiling (0x137FF0 -> 0x11CAEC0) is that module's admitted maximumFactor. Swapping the pointer to our hook made
// Encore admit this DLL ("provider-not-qualified", maximumFactor 2): the 3x-6x greyout. options_detour = 1 hooks the
// function in place instead, so the pointer, and Encore's wrapper, stay sl.dlss_g (admitted at 6x).
static DWORD WINAPI options_watch(LPVOID) {
    auto* slot = reinterpret_cast<void* volatile*>(g_base + kSetOptionsPtrRva);
    void* const mine = reinterpret_cast<void*>(&hk_set_options);
    void* hooked[4] = {};  // detoured targets (a reloaded sl.dlss_g gets a new one; old ones are never touched)
    bool wrapped = false, probed = false, detour = g_options_detour;
    for (;;) {
        void* cur = *slot;
        if (cur && cur != mine && detour) {
            bool known = false;
            for (void* h : hooked)
                known = known || h == cur;
            if (!known) {
                SetOptionsFn tramp = nullptr;
                MH_STATUS c = MH_CreateHook(cur, mine, reinterpret_cast<void**>(&tramp));
                MH_STATUS e = c == MH_OK ? MH_EnableHook(cur) : c;
                HMODULE owner = nullptr;
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   static_cast<LPCWSTR>(cur), &owner);
                wchar_t name[MAX_PATH] = L"?";
                if (owner)
                    GetModuleFileNameW(owner, name, MAX_PATH);
                const wchar_t* base = wcsrchr(name, L'\\');
                logf("encore_uir: slDLSSGSetOptions %p (%ls) detoured in place %s/%s; Encore's pointer left unchanged",
                     cur, base ? base + 1 : name, MH_StatusToString(c), MH_StatusToString(e));
                for (void*& h : hooked)
                    if (!h) {
                        h = cur;
                        break;
                    }
                if (e == MH_OK) {
                    g_real_set_options.store(tramp);
                    wrapped = true;
                } else {
                    if (c == MH_OK)
                        MH_RemoveHook(cur);
                    detour = false;  // keep UIR working through the pointer swap (multiplier ceiling stays 2x)
                    logf("encore_uir: detour failed; falling back to the pointer swap");
                    continue;
                }
            }
        } else if (cur && cur != mine &&
                   InterlockedCompareExchangePointer(const_cast<void**>(slot), mine, cur) == cur) {
            g_real_set_options.store(reinterpret_cast<SetOptionsFn>(cur));
            logf("encore_uir: slDLSSGSetOptions pointer %p wrapped (options_detour 0: Encore admits this DLL as wrapper)",
                 cur);
            wrapped = true;
        }
        if (!probed)
            probed = hook_ngx();
        Sleep(wrapped && probed ? 50 : 1);
    }
}

// Encore's menu module is attached (it must be, for the DX11 route's multiplier) but unreachable (encore_backend sets
// its key to 255). Its visible state is still tracked: if it ever shows, the UI inputs are withheld while it is drawn.
void set_track_encore_menu(bool on) { g_track_menu = on; }
const std::wstring& jsonc_path() { return g_jsonc_path; }

static bool matches(uintptr_t rva, const uint8_t* bytes, size_t n) {
    return memcmp(reinterpret_cast<const void*>(g_base + rva), bytes, n) == 0;
}

// Encore's menu frame (RVA 0x3F8630) draws the "##RTXEncore startup" banner while fewer than 7000 ms have passed
// since its menu started: `cmp rax,1B58h; jae <after the banner>`. Turning the jae into a jmp skips the banner and
// nothing else (the code after it runs as it does once the 7 s are over). Patched in memory, never on disk.
constexpr uintptr_t kBannerJaeRva = 0x3F8D8D;
static const uint8_t kBannerJae[] = {0x48, 0x3D, 0x58, 0x1B, 0x00, 0x00, 0x0F, 0x83, 0xCE, 0x00, 0x00, 0x00};

bool hide_startup_banner() {
    if (!g_active)
        return false;
    const uintptr_t at = kBannerJaeRva - 6;  // from the cmp
    if (matches(at, kBannerJae, 6) && *reinterpret_cast<const uint8_t*>(g_base + kBannerJaeRva) == 0x90)
        return true;  // already patched
    if (!matches(at, kBannerJae, sizeof(kBannerJae))) {
        logf("encore_uir: startup banner code not as analysed; banner left");
        return false;
    }
    auto* p = reinterpret_cast<uint8_t*>(g_base + kBannerJaeRva);
    DWORD old = 0;
    if (!VirtualProtect(p, 2, PAGE_EXECUTE_READWRITE, &old))
        return false;
    p[0] = 0x90;  // nop
    p[1] = 0xE9;  // jmp rel32 ending where the jae ended: same target
    VirtualProtect(p, 2, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 2);
    logf("encore_uir: Encore's startup banner skipped");
    return true;
}

// Guard for request_gate(): the callback's reads of the three gates and the multiplier, as RIP-relative loads whose
// targets must resolve to the globals below (checked once).
static bool rip_target_is(uintptr_t insn_rva, size_t len, uintptr_t want_rva) {
    const int32_t rel = *reinterpret_cast<const int32_t*>(g_base + insn_rva + len - 4);
    return insn_rva + len + rel == want_rva;
}

RequestGate request_gate() {
    RequestGate g;
    if (!g_active)
        return g;
    static const bool ok = [] {
        static const uint8_t movzx_eax[] = {0x0F, 0xB6, 0x05};
        static const uint8_t mov_ebp[] = {0x8B, 0x2D};
        static const uint8_t movzx_r14d[] = {0x44, 0x0F, 0xB6, 0x35};
        const bool r = matches(0x115848, mov_ebp, 2) && rip_target_is(0x115848, 6, 0x11C89A0) &&
                       matches(0x11584E, movzx_r14d, 4) && rip_target_is(0x11584E, 8, 0x18347BA) &&
                       matches(0x11593A, movzx_eax, 3) && rip_target_is(0x11593A, 7, 0x11C8A4C) &&
                       matches(0x115945, movzx_eax, 3) && rip_target_is(0x115945, 7, 0x183A0D6);
        logf("encore_uir: multiplier request gate %s", r ? "readable (Encore's callback 0x115830)" : "guard mismatch; unknown");
        return r;
    }();
    if (!ok)
        return g;
    g.known = true;
    g.multiplier = static_cast<int>(*reinterpret_cast<const volatile uint32_t*>(g_base + 0x11C89A0));
    g.dynamic = *reinterpret_cast<const volatile uint8_t*>(g_base + 0x18347BA) != 0;
    g.game_mode = *reinterpret_cast<const volatile uint8_t*>(g_base + 0x11C8A4C) != 0;
    g.shortcuts_off = *reinterpret_cast<const volatile uint8_t*>(g_base + 0x183A0D6) != 0;
    g.requested = g.game_mode || g.shortcuts_off || g.dynamic ? 2 : std::clamp(g.multiplier, 1, 6);
    return g;
}

constexpr uintptr_t kFactoryTableRva = 0x90B5C8;  // vtable of Encore's IDXGIFactory proxy

constexpr uintptr_t kDxgiReplacementRva = 0x1A5A10;  // DXGI's CreateSwapChain jumps here (seen in the running game)
constexpr uint8_t kDxgiReplacementBytes[] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
                                             0x48, 0x8D, 0x6C, 0x24, 0xF8, 0x48, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00};

void* game_create_swap_chain(bool* loaded, void** replacement) {
    *replacement = nullptr;
    wchar_t exe[MAX_PATH];
    std::wstring path(exe, GetModuleFileNameW(nullptr, exe, MAX_PATH));
    HMODULE mod = GetModuleHandleW((path.substr(0, path.find_last_of(L"\\/") + 1) + L"version.dll").c_str());
    *loaded = mod && GetProcAddress(mod, "RTXEncore_ClaimsProcess");
    if (!*loaded)
        return nullptr;
    const auto base = reinterpret_cast<uintptr_t>(mod);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kTimestamp || nt->OptionalHeader.SizeOfImage != kSizeOfImage)
        return nullptr;
    if (!memcmp(reinterpret_cast<const void*>(base + kDxgiReplacementRva), kDxgiReplacementBytes, sizeof(kDxgiReplacementBytes)))
        *replacement = reinterpret_cast<void*>(base + kDxgiReplacementRva);
    const uintptr_t f = reinterpret_cast<const uintptr_t*>(base + kFactoryTableRva)[10];
    return f > base && f < base + kSizeOfImage ? reinterpret_cast<void*>(f) : nullptr;
}

bool install() {
    wchar_t exe[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring path(exe, n);
    path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"version.dll";
    HMODULE mod = GetModuleHandleW(path.c_str());
    if (!mod || !GetProcAddress(mod, "RTXEncore_ClaimsProcess")) {
        logf("encore_uir: RTX Encore (version.dll next to the game) not loaded; off");
        return false;
    }
    g_base = reinterpret_cast<uintptr_t>(mod);
    g_jsonc_path = path.substr(0, path.find_last_of(L"\\/") + 1) + L"rtx-encore.jsonc";
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    const bool build = nt->FileHeader.TimeDateStamp == kTimestamp && nt->OptionalHeader.SizeOfImage == kSizeOfImage;
    bool code = build && matches(kTrialCallRva, kTrialCallBytes, sizeof(kTrialCallBytes)) &&
                matches(kInputCopyRva, kInputCopyPrologue, sizeof(kInputCopyPrologue)) &&
                matches(kOptionsLoadRva, kOptionsLoadBytes, sizeof(kOptionsLoadBytes)) &&
                matches(kSetTagCallRva, kSetTagCallBytes, sizeof(kSetTagCallBytes));
    for (uintptr_t r : kOptionsReturnRvas)
        code = code && matches(r - 2, kCallRax, sizeof(kCallRax));
    if (!code) {
        logf("encore_uir: version.dll %p timestamp 0x%08lx size 0x%lx is not the analysed RTX Encore 2.5.0 build "
             "(build %d); off", mod, nt->FileHeader.TimeDateStamp, nt->OptionalHeader.SizeOfImage, build);
        return false;
    }
    void* target = reinterpret_cast<void*>(g_base + kInputCopyRva);
    MH_STATUS c = MH_CreateHook(target, &hk_input_copy, reinterpret_cast<void**>(&o_input_copy));
    MH_STATUS e = c == MH_OK ? MH_EnableHook(target) : c;
    logf("encore_uir: RTX Encore 2.5.0 at %p matches; present-route input copy hook %s/%s", mod,
         MH_StatusToString(c), MH_StatusToString(e));
    if (e != MH_OK)
        return false;
    g_active = true;
    HANDLE t = CreateThread(nullptr, 0, options_watch, nullptr, 0, nullptr);
    if (t)
        CloseHandle(t);
    return true;
}

}  // namespace kc::encore_uir
