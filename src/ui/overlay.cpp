// F8 settings menu drawn into the game's native back buffer before Present.
//
// Threads: only on_present (render thread) calls ImGui. wndproc just queues the messages ImGui
// needs; on_present replays them before NewFrame with no lock held. Calling ImGui from wndproc
// under a lock deadlocked: ImGui's SetCapture re-enters wndproc synchronously (WM_CAPTURECHANGED).
//
// Mouse in gameplay: the game reads the mouse through raw input and gets no legacy mouse messages then,
// so clicks and the wheel are also taken from WM_INPUT while no legacy mouse message arrives, and the
// cursor is freed by ui/input.cpp. If the OS cursor still does not move, the overlay cursor follows the
// raw mouse motion instead.
#include "ui/overlay.h"

#include <windows.h>

#include <d3d11.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>
#include <imgui_internal.h>  // InputEventsQueue (map_cursor_to_image)

#include <algorithm>
#include <cfloat>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <atomic>
#include <cmath>
#include <iterator>
#include <mutex>
#include <vector>

#include "core/config.h"
#include "core/log.h"
#include "core/nv_drs.h"
#include "core/state.h"
#include "game/aa_mode.h"
#include "game/cvars.h"
#include "game/bounced_light.h"
#include "game/far_shadows.h"
#include "game/renderer.h"
#include "game/symbols.h"
#include "hooks/d3d11_hooks.h"
#include "encore/backend.h"
#include "encore/encore_uir.h"
#include "hooks/hdr_output.h"
#include "renderer/hdr.h"
#include "renderer/hudless.h"
#include "renderer/ui_depth.h"
#include "ui/fonts.h"
#include "renderer/mip_bias.h"
#include "renderer/canary.h"
#include "renderer/frame_limiter.h"
#include "renderer/gpu_timing.h"
#include "renderer/screen_size_fix.h"
#include "renderer/shadow_noise.h"
#include "renderer/velocity_format.h"
#include "renderer/velocity_mask.h"
#include "renderer/taa_dlss.h"
#include "upscaler/dlss.h"
#include "ui/controls.h"
#include "ui/input.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace kc::overlay {

// Guards g_rtv and ImGui rendering. Recursive: ResizeBuffers can re-enter on the render thread.
static std::recursive_mutex g_render_mutex;
static bool g_initialized;
static HWND g_window;
static WNDPROC g_game_wndproc;
static ID3D11Device* g_device;
static ID3D11DeviceContext* g_context;
static ID3D11RenderTargetView* g_rtv;
static ID3D11Resource* g_rtv_target;    // identity of the resource g_rtv views (no reference)
static UINT g_target_w, g_target_h;     // its size
static ULONGLONG g_retry_at;            // init failed: retry after this tick (never disabled for the session)
static int g_init_failures;
static uint64_t g_frame_serial, g_drawn_serial;  // drawn at most once per engine frame
static bool g_drawn;                    // the menu was drawn into the last frame (visible())
static std::atomic<bool> g_menu_visible;   // F8
static bool g_menu_key_down;

static LARGE_INTEGER g_qpc_freq, g_qpc_last;
static float g_frame_ms;

constexpr ULONGLONG kLegacyMouseQuietMs = 500;  // no legacy mouse message for this long: use raw input

struct QueuedMessage {
    UINT msg;
    WPARAM wparam;
    LPARAM lparam;
    // msg == WM_INPUT: the raw mouse report, read on the window thread (the handle dies with the message).
    USHORT raw_buttons;
    SHORT raw_wheel;
    LONG raw_dx, raw_dy;
};
static std::mutex g_queue_mutex;  // only ever held for a push or a swap, never around Win32 calls
static std::vector<QueuedMessage> g_queue;
static std::atomic<DWORD> g_wndproc_thread;
static std::atomic<ULONGLONG> g_last_legacy_mouse;

// Input diagnostics for the debug window.
static struct {
    uint32_t raw_mouse = 0;     // WM_INPUT mouse reports while open
    uint32_t legacy_mouse = 0;  // legacy mouse messages while open
    bool using_raw = false;     // clicks / wheel taken from raw input last frame
    bool virtual_cursor = false;
    float vx = 0, vy = 0;       // virtual cursor, client pixels
    POINT last_real{};
    int stuck_frames = 0;
    uint32_t os_cursor_fed = 0;  // frames the OS cursor position was fed to ImGui by us
} g_in;

static bool is_input_message(UINT msg) {
    return (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || (msg >= WM_KEYFIRST && msg <= WM_KEYLAST) ||
           msg == WM_INPUT;
}

static bool is_legacy_mouse(UINT msg) { return msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST; }

// Messages ImGui's Win32 backend consumes (WM_INPUT is translated separately).
static bool imgui_wants(UINT msg) {
    return (is_input_message(msg) && msg != WM_INPUT) || msg == WM_MOUSELEAVE || msg == WM_SETFOCUS ||
           msg == WM_KILLFOCUS;
}

static bool any_visible() { return g_menu_visible; }

static void queue(const QueuedMessage& m) {
    std::lock_guard lock(g_queue_mutex);
    if (g_queue.size() < 1024)
        g_queue.push_back(m);
}

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (!g_wndproc_thread.exchange(GetCurrentThreadId()))
        logf("overlay: window messages on thread %lu", GetCurrentThreadId());
    cvars::run_main_thread();  // the engine's console, on its own thread (game/cvars.h)
    if (any_visible()) {
        if (is_legacy_mouse(msg))
            g_last_legacy_mouse = GetTickCount64();
        if (imgui_wants(msg)) {
            queue({msg, wparam, lparam, 0, 0, 0, 0});
        } else if (msg == WM_INPUT) {
            RAWINPUT ri;
            UINT size = sizeof(ri);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lparam), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) !=
                    static_cast<UINT>(-1) &&
                ri.header.dwType == RIM_TYPEMOUSE) {
                const RAWMOUSE& m = ri.data.mouse;
                bool relative = (m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
                queue({msg, 0, 0, m.usButtonFlags, static_cast<SHORT>(m.usButtonData), relative ? m.lLastX : 0,
                       relative ? m.lLastY : 0});
            }
        }
        // While the overlay is open the game gets no mouse/keyboard input.
        if (is_input_message(msg))
            return msg == WM_INPUT ? DefWindowProcW(hwnd, msg, wparam, lparam) : 0;
    }
    return CallWindowProcW(g_game_wndproc, hwnd, msg, wparam, lparam);
}

static void raw_buttons(ImGuiIO& io, USHORT flags, SHORT wheel) {
    static const struct { USHORT down, up; int button; } kButtons[] = {
        {RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_LEFT_BUTTON_UP, ImGuiMouseButton_Left},
        {RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_UP, ImGuiMouseButton_Right},
        {RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_UP, ImGuiMouseButton_Middle}};
    for (const auto& b : kButtons) {
        if (flags & b.down)
            io.AddMouseButtonEvent(b.button, true);
        if (flags & b.up)
            io.AddMouseButtonEvent(b.button, false);
    }
    if (flags & RI_MOUSE_WHEEL)
        io.AddMouseWheelEvent(0.0f, float(wheel) / float(WHEEL_DELTA));
}

// Feeds queued window messages to ImGui on the render thread. No lock is held while ImGui runs, so
// anything it does that re-enters wndproc (SetCapture → WM_CAPTURECHANGED) only queues.
// Returns the summed raw mouse motion.
static POINT drain_messages() {
    std::vector<QueuedMessage> messages;
    {
        std::lock_guard lock(g_queue_mutex);
        messages.swap(g_queue);
    }
    ImGuiIO& io = ImGui::GetIO();
    g_in.using_raw = GetTickCount64() - g_last_legacy_mouse > kLegacyMouseQuietMs;
    POINT motion{};
    for (const QueuedMessage& m : messages) {
        if (m.msg != WM_INPUT) {
            if (is_legacy_mouse(m.msg))
                ++g_in.legacy_mouse;
            ImGui_ImplWin32_WndProcHandler(g_window, m.msg, m.wparam, m.lparam);
            continue;
        }
        ++g_in.raw_mouse;
        motion.x += m.raw_dx;
        motion.y += m.raw_dy;
        if (g_in.using_raw)
            raw_buttons(io, m.raw_buttons, m.raw_wheel);
    }
    return motion;
}

// After the Win32 backend's NewFrame: if the OS cursor stays put while the mouse moves (the game keeps
// it pinned some other way), drive the overlay cursor from the raw motion.
static void update_virtual_cursor(POINT motion) {
    POINT real{};
    if (!input::real_cursor_pos(&real) || !ScreenToClient(g_window, &real))
        return;
    bool moved = real.x != g_in.last_real.x || real.y != g_in.last_real.y;
    if (!g_in.virtual_cursor) {
        g_in.stuck_frames = (motion.x || motion.y) && !moved ? g_in.stuck_frames + 1 : 0;
        if (g_in.stuck_frames >= 3) {
            g_in.virtual_cursor = true;
            g_in.vx = float(real.x);
            g_in.vy = float(real.y);
            logf("overlay: OS cursor does not move with the mouse, using a virtual cursor");
        }
    }
    g_in.last_real = real;
    if (!g_in.virtual_cursor) {
        // The Win32 backend stops polling the cursor once it has seen a WM_MOUSEMOVE and then waits for
        // more; when the game switches to raw input only (gameplay, e.g. after a death) none come and the
        // overlay cursor froze while the OS cursor moved. Feed the real position ourselves.
        if (moved) {
            ImGui::GetIO().AddMousePosEvent(float(real.x), float(real.y));
            ++g_in.os_cursor_fed;
        }
        return;
    }
    RECT rc{};
    GetClientRect(g_window, &rc);
    g_in.vx = std::clamp(g_in.vx + float(motion.x), 0.0f, float(std::max<LONG>(rc.right - 1, 0)));
    g_in.vy = std::clamp(g_in.vy + float(motion.y), 0.0f, float(std::max<LONG>(rc.bottom - 1, 0)));
    ImGui::GetIO().AddMousePosEvent(g_in.vx, g_in.vy);
}

static UINT g_gpu_vendor;
static char g_gpu_name[128];

static void read_gpu(ID3D11Device* device) {
    IDXGIDevice* dxgi = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))))
        return;
    IDXGIAdapter* adapter = nullptr;
    if (SUCCEEDED(dxgi->GetAdapter(&adapter))) {
        DXGI_ADAPTER_DESC d;
        if (SUCCEEDED(adapter->GetDesc(&d))) {
            g_gpu_vendor = d.VendorId;
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, g_gpu_name, sizeof(g_gpu_name), nullptr, nullptr);
        }
        adapter->Release();
    }
    dxgi->Release();
    logf("overlay: GPU %s, vendor 0x%04x", g_gpu_name, g_gpu_vendor);
}

// The game's top-level window: the foreground window if it belongs to this process, else the largest visible one.
static HWND find_game_window() {
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg && GetWindowThreadProcessId(fg, &pid) && pid == GetCurrentProcessId() && !GetWindow(fg, GW_OWNER))
        return fg;
    struct Best {
        HWND hwnd = nullptr;
        LONG area = 0;
    } best;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            DWORD owner = 0;
            GetWindowThreadProcessId(hwnd, &owner);
            RECT rc{};
            if (owner == GetCurrentProcessId() && IsWindowVisible(hwnd) && GetClientRect(hwnd, &rc)) {
                auto* b = reinterpret_cast<Best*>(lp);
                const LONG area = (rc.right - rc.left) * (rc.bottom - rc.top);
                if (area > b->area) {
                    b->area = area;
                    b->hwnd = hwnd;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&best));
    return best.hwnd;
}

// Subclasses the game window once: input for the menu and the main-thread work queue (engine console changes).
static void install_wndproc(HWND window) {
    if (g_game_wndproc || !window)
        return;
    g_window = window;
    g_game_wndproc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(g_window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&wndproc)));
    cvars::set_window(g_window);
    logf("overlay: window procedure hooked on %p", g_window);
}

static void setup_look(HWND window);

static bool init(ID3D11Device* device, HWND window) {
    if (!device || !window)
        return false;
    g_device = device;
    g_device->AddRef();
    g_device->GetImmediateContext(&g_context);
    read_gpu(g_device);
    if (!g_game_wndproc)
        g_window = window;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // no imgui.ini in the game folder; settings live in kcd_clarity.ini
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    setup_look(g_window);
    const bool win32 = ImGui_ImplWin32_Init(g_window);
    const bool dx11 = win32 && ImGui_ImplDX11_Init(g_device, g_context);
    if (!dx11) {
        logf("overlay: ImGui backend init failed (window %p, win32 %d)", g_window, win32);
        if (win32)
            ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        g_context->Release();
        g_context = nullptr;
        g_device->Release();
        g_device = nullptr;
        if (!g_game_wndproc)
            g_window = nullptr;
        return false;
    }
    input::install();
    install_wndproc(g_window);
    QueryPerformanceFrequency(&g_qpc_freq);
    QueryPerformanceCounter(&g_qpc_last);
    RECT rc{};
    GetClientRect(g_window, &rc);
    logf("overlay: initialized, window %p (%ldx%ld), menu key 0x%x", g_window, rc.right, rc.bottom,
         config().toggle_key);
    return true;
}

// Lazy init. A failure is retried 3 s later instead of disabling the overlay for the rest of the session.
static bool ensure_init(ID3D11Device* device, HWND window) {
    if (g_initialized)
        return true;
    if (GetTickCount64() < g_retry_at)
        return false;
    g_initialized = init(device, window);
    if (!g_initialized) {
        g_retry_at = GetTickCount64() + 3000;
        if (++g_init_failures <= 5)
            logf("overlay: init failed (device %p, window %p), retrying in 3 s", device, window);
    }
    return g_initialized;
}

static void poll_key(UINT key, bool* was_down, std::atomic<bool>* visible) {
    bool down = false;
    if (GetAsyncKeyState(static_cast<int>(key)) & 0x8000) {
        const HWND foreground = GetForegroundWindow();
        if (g_window) {
            down = foreground == g_window;
        } else if (foreground) {
            // The first F8 press opens the menu and triggers lazy swap-chain initialization.
            // Before then, use the foreground window's process to recognize the game.
            DWORD owner = 0;
            GetWindowThreadProcessId(foreground, &owner);
            down = owner == GetCurrentProcessId();
        }
    }
    if (down && !*was_down)
        *visible = !*visible;
    *was_down = down;
}

static void update_timing() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float ms = float(now.QuadPart - g_qpc_last.QuadPart) * 1000.0f / float(g_qpc_freq.QuadPart);
    g_qpc_last = now;
    g_frame_ms = g_frame_ms == 0.0f ? ms : g_frame_ms * 0.95f + ms * 0.05f;
}

// ---- Look ---------------------------------------------------------------------------------------------------------
// Styled after the game's own menus: near-black warm panels, parchment text, an aged-gold accent, engraved
// capitals for titles (Cinzel) and a book serif for text (EB Garamond), both built into the DLL (ui/fonts.rc).
// Everything scales with the window height. Falls back to Segoe UI, then ImGui's built-in font.
static float g_ui_scale = 1.0f;
static ImFont* g_font_body;  // text
static ImFont* g_font_head;  // emphasised text, values
static ImFont* g_font_caps;  // engraved capitals: section titles, tabs
static ImFont* g_font_big;   // the menu title

namespace col {
static const ImVec4 kAccent(0.84f, 0.67f, 0.40f, 1.0f);     // aged gold
static const ImVec4 kAccentDim(0.55f, 0.44f, 0.27f, 1.0f);  // gold in shadow (lines, frames)
static const ImVec4 kText(0.91f, 0.87f, 0.79f, 1.0f);       // parchment
static const ImVec4 kMuted(0.62f, 0.58f, 0.50f, 1.0f);
static const ImVec4 kGood(0.60f, 0.78f, 0.50f, 1.0f);
static const ImVec4 kWarn(0.93f, 0.70f, 0.34f, 1.0f);
static const ImVec4 kBad(0.87f, 0.42f, 0.33f, 1.0f);
static const ImVec4 kPanel(0.068f, 0.058f, 0.048f, 0.965f);  // the window
static const ImVec4 kSide(0.045f, 0.038f, 0.031f, 1.0f);
static const ImVec4 kFrame(0.135f, 0.112f, 0.088f, 1.0f);    // controls
static const ImVec4 kFrameHover(0.175f, 0.145f, 0.110f, 1.0f);
}  // namespace col

static ImVec4 with_alpha(ImVec4 c, float a) { return ImVec4(c.x, c.y, c.z, a); }
static ImU32 u32(const ImVec4& c, float alpha_mul = 1.0f) {
    return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha_mul));
}

// A font from the DLL's resources; ImGui reads it in place (the resource stays mapped while the DLL is loaded).
static ImFont* resource_font(int id, float px, const ImFontConfig& base) {
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&resource_font), &self))
        return nullptr;
    HRSRC res = FindResourceW(self, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    HGLOBAL data = res ? LoadResource(self, res) : nullptr;
    void* bytes = data ? LockResource(data) : nullptr;
    const DWORD size = res ? SizeofResource(self, res) : 0;
    if (!bytes || !size)
        return nullptr;
    ImFontConfig cfg = base;
    cfg.FontDataOwnedByAtlas = false;
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(bytes, static_cast<int>(size), px, &cfg);
}

static void setup_look(HWND window) {
    RECT rc{};
    GetClientRect(window, &rc);
    g_ui_scale = std::clamp(float(rc.bottom - rc.top) / 1080.0f, 1.0f, 2.0f);
    const float s = g_ui_scale;

    ImGuiIO& io = ImGui::GetIO();
    ImFontConfig cfg;
    cfg.OversampleH = 3;
    cfg.OversampleV = 2;
    static const ImWchar kRanges[] = {0x0020, 0x00FF, 0x2013, 0x2026, 0x2190, 0x2193, 0x2212, 0x2212,
                                      0x2248, 0x2248, 0x2264, 0x2265, 0};
    cfg.GlyphRanges = kRanges;
    g_font_body = resource_font(KC_FONT_GARAMOND_MEDIUM, 20.0f * s, cfg);
    g_font_head = resource_font(KC_FONT_GARAMOND_BOLD, 20.0f * s, cfg);
    g_font_caps = resource_font(KC_FONT_CINZEL_BOLD, 17.0f * s, cfg);
    g_font_big = resource_font(KC_FONT_CINZEL_BOLD, 30.0f * s, cfg);
    if (!g_font_body || !g_font_head || !g_font_caps || !g_font_big) {
        io.Fonts->Clear();
        g_font_body = g_font_head = g_font_caps = g_font_big = nullptr;
        char fonts[MAX_PATH] = {};
        GetWindowsDirectoryA(fonts, MAX_PATH);
        const std::string dir = std::string(fonts) + "\\Fonts\\";
        auto exists = [](const std::string& p) { return GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; };
        if (exists(dir + "segoeui.ttf") && exists(dir + "segoeuib.ttf")) {
            g_font_body = io.Fonts->AddFontFromFileTTF((dir + "segoeui.ttf").c_str(), 17.0f * s, &cfg);
            g_font_head = g_font_caps = io.Fonts->AddFontFromFileTTF((dir + "segoeuib.ttf").c_str(), 18.0f * s, &cfg);
            g_font_big = io.Fonts->AddFontFromFileTTF((dir + "segoeuib.ttf").c_str(), 28.0f * s, &cfg);
        }
        logf("overlay: built-in menu fonts not loaded, using %s", g_font_body ? "Segoe UI" : "ImGui's font");
    }
    if (!g_font_body || !g_font_head || !g_font_caps || !g_font_big) {
        io.Fonts->Clear();
        ImFontConfig d;
        d.SizePixels = 13.0f * s;
        g_font_body = g_font_head = g_font_caps = g_font_big = io.Fonts->AddFontDefault(&d);
    }
    io.FontDefault = g_font_body;

    ImGuiStyle& st = ImGui::GetStyle();
    ImGui::StyleColorsDark(&st);
    st.WindowPadding = ImVec2(26, 20);
    st.FramePadding = ImVec2(10, 5);
    st.ItemSpacing = ImVec2(10, 8);
    st.ItemInnerSpacing = ImVec2(8, 6);
    st.CellPadding = ImVec2(6, 5);
    st.ScrollbarSize = 10;
    st.GrabMinSize = 12;
    // Squarer, carved shapes rather than soft app-like pills.
    st.WindowRounding = 2;
    st.ChildRounding = 2;
    st.FrameRounding = 2;
    st.PopupRounding = 2;
    st.GrabRounding = 1;
    st.ScrollbarRounding = 2;
    st.TabRounding = 0;
    st.WindowBorderSize = 0;  // the frame is drawn by draw_menu_window
    st.ChildBorderSize = 1;
    st.PopupBorderSize = 1;
    st.FrameBorderSize = 1;
    st.DisabledAlpha = 0.45f;
    st.SeparatorTextBorderSize = 1;
    st.SelectableTextAlign = ImVec2(0.0f, 0.5f);
    st.ScaleAllSizes(s);

    ImVec4* c = st.Colors;
    c[ImGuiCol_Text] = col::kText;
    c[ImGuiCol_TextDisabled] = col::kMuted;
    c[ImGuiCol_WindowBg] = col::kPanel;
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.085f, 0.072f, 0.058f, 0.99f);
    c[ImGuiCol_Border] = with_alpha(col::kAccentDim, 0.45f);
    c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_FrameBg] = col::kFrame;
    c[ImGuiCol_FrameBgHovered] = col::kFrameHover;
    c[ImGuiCol_FrameBgActive] = ImVec4(0.21f, 0.17f, 0.12f, 1);
    c[ImGuiCol_Button] = col::kFrame;
    c[ImGuiCol_ButtonHovered] = col::kFrameHover;
    c[ImGuiCol_ButtonActive] = with_alpha(col::kAccent, 0.45f);
    c[ImGuiCol_Header] = with_alpha(col::kAccent, 0.18f);
    c[ImGuiCol_HeaderHovered] = with_alpha(col::kAccent, 0.26f);
    c[ImGuiCol_HeaderActive] = with_alpha(col::kAccent, 0.34f);
    c[ImGuiCol_CheckMark] = col::kAccent;
    c[ImGuiCol_SliderGrab] = col::kAccent;
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.95f, 0.80f, 0.52f, 1);
    c[ImGuiCol_Separator] = with_alpha(col::kAccentDim, 0.35f);
    c[ImGuiCol_SeparatorHovered] = with_alpha(col::kAccent, 0.5f);
    c[ImGuiCol_SeparatorActive] = col::kAccent;
    c[ImGuiCol_ResizeGrip] = with_alpha(col::kAccentDim, 0.25f);
    c[ImGuiCol_ResizeGripHovered] = with_alpha(col::kAccent, 0.45f);
    c[ImGuiCol_ResizeGripActive] = col::kAccent;
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = with_alpha(col::kAccentDim, 0.35f);
    c[ImGuiCol_ScrollbarGrabHovered] = with_alpha(col::kAccentDim, 0.6f);
    c[ImGuiCol_ScrollbarGrabActive] = with_alpha(col::kAccent, 0.7f);
    c[ImGuiCol_TableRowBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt] = with_alpha(col::kAccent, 0.025f);
    c[ImGuiCol_TableBorderLight] = with_alpha(col::kAccentDim, 0.15f);
    c[ImGuiCol_PlotHistogram] = col::kAccent;
    c[ImGuiCol_NavHighlight] = col::kAccent;
    c[ImGuiCol_TextSelectedBg] = with_alpha(col::kAccent, 0.30f);
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.6f);
}

// A gold hairline that fades out at both ends, with a small diamond in the middle when `jewel` is set: the game's
// menus separate their headings and panels with lines like it.
static void ornament_line(ImDrawList* dl, ImVec2 a, ImVec2 b, float alpha, bool jewel) {
    const ImU32 mid = u32(col::kAccentDim, alpha), end = u32(col::kAccentDim, 0.0f);
    const float cx = (a.x + b.x) * 0.5f;
    dl->AddRectFilledMultiColor(ImVec2(a.x, a.y), ImVec2(cx, a.y + 1), end, mid, mid, end);
    dl->AddRectFilledMultiColor(ImVec2(cx, a.y), ImVec2(b.x, a.y + 1), mid, end, end, mid);
    if (jewel) {
        const float r = 3.5f * g_ui_scale, y = a.y + 0.5f;
        dl->AddQuadFilled(ImVec2(cx, y - r), ImVec2(cx + r, y), ImVec2(cx, y + r), ImVec2(cx - r, y),
                          u32(col::kAccent, alpha));
    }
}

// Engraved corner brackets on a rectangle.
static void corner_marks(ImDrawList* dl, ImVec2 a, ImVec2 b, float len, ImU32 c) {
    const float t = std::max(1.0f, g_ui_scale);
    dl->AddLine(a, ImVec2(a.x + len, a.y), c, t);
    dl->AddLine(a, ImVec2(a.x, a.y + len), c, t);
    dl->AddLine(ImVec2(b.x, a.y), ImVec2(b.x - len, a.y), c, t);
    dl->AddLine(ImVec2(b.x, a.y), ImVec2(b.x, a.y + len), c, t);
    dl->AddLine(ImVec2(a.x, b.y), ImVec2(a.x + len, b.y), c, t);
    dl->AddLine(ImVec2(a.x, b.y), ImVec2(a.x, b.y - len), c, t);
    dl->AddLine(b, ImVec2(b.x - len, b.y), c, t);
    dl->AddLine(b, ImVec2(b.x, b.y - len), c, t);
}

// ---- Widgets --------------------------------------------------------------------------------------------------------

static void tooltip(const char* text) {
    if (!text || !ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
        return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 26.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

// Section title with a hairline under it; an optional pill on the same line.
static void section(const char* title, const char* badge = nullptr, const ImVec4& badge_col = col::kMuted);

static void note(const ImVec4& c, const char* fmt, ...) {
    char buf[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(buf);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// Settings are drawn as label | control rows; the label carries the tooltip. The label column has a fixed width
// that fits the longest label, and labels wrap instead of being clipped if the window is made very narrow.
static bool rows_begin(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg))
        return false;
    const float avail = ImGui::GetContentRegionAvail().x;
    ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthFixed, std::min(232 * g_ui_scale, avail * 0.46f));
    ImGui::TableSetupColumn("control", ImGuiTableColumnFlags_WidthStretch);
    return true;
}
static void rows_end() { ImGui::EndTable(); }
static void row(const char* label, const char* tip, const ImVec4* color = nullptr) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    if (color)
        ImGui::PushStyleColor(ImGuiCol_Text, *color);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(label);
    ImGui::PopTextWrapPos();
    if (color)
        ImGui::PopStyleColor();
    tooltip(tip);  // hover the name
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
}

// Read-only row: label | value text.
static void value_row(const char* label, const char* tip, const ImVec4& c, const char* fmt, ...) {
    char buf[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(buf, sizeof(buf), fmt, a);
    va_end(a);
    row(label, tip);
    ImGui::AlignTextToFramePadding();
    ImGui::PushStyleColor(ImGuiCol_Text, c);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(buf);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

// A pill switch.
static bool toggle(const char* id, bool* v) {
    const float h = ImGui::GetFrameHeight() * 0.82f, w = h * 1.85f;
    ImVec2 p = ImGui::GetCursorScreenPos();
    p.y += (ImGui::GetFrameHeight() - h) * 0.5f;
    ImGui::InvisibleButton(id, ImVec2(w, ImGui::GetFrameHeight()));
    const bool clicked = ImGui::IsItemClicked();
    if (clicked)
        *v = !*v;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool hov = ImGui::IsItemHovered();
    // A slotted bar with a square knob: gold when on, dark wood when off.
    const ImVec4 bg = *v ? with_alpha(col::kAccent, hov ? 0.95f : 0.85f) : (hov ? col::kFrameHover : col::kFrame);
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), u32(bg), 2 * g_ui_scale);
    dl->AddRect(p, ImVec2(p.x + w, p.y + h), u32(*v ? col::kAccent : col::kAccentDim, *v ? 1.0f : 0.55f),
                2 * g_ui_scale);
    const float k = h - 6 * g_ui_scale;  // knob side
    const float kx = *v ? p.x + w - 3 * g_ui_scale - k : p.x + 3 * g_ui_scale;
    const ImVec2 k0(kx, p.y + 3 * g_ui_scale), k1(kx + k, p.y + 3 * g_ui_scale + k);
    dl->AddRectFilled(k0, k1, u32(*v ? ImVec4(0.10f, 0.08f, 0.05f, 1) : col::kMuted), 1 * g_ui_scale);
    return clicked;
}

// Toggle bound to a bool setting; saves the config on change.
static bool toggle_setting(const char* id, bool* v) {
    if (!toggle(id, v))
        return false;
    config_save();
    return true;
}

// Rounded label; pad_y < 0 makes it as tall as a frame (to sit beside controls).
static float pill_width(const char* text) { return ImGui::CalcTextSize(text).x + 18 * g_ui_scale; }
static void pill(const char* text, const ImVec4& c, float pad_y = -1) {
    if (pad_y < 0)
        pad_y = ImGui::GetStyle().FramePadding.y;
    const ImVec2 pad(9 * g_ui_scale, pad_y);
    const ImVec2 ts = ImGui::CalcTextSize(text);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + ts.x + pad.x * 2, p.y + ts.y + pad.y * 2), ImGui::GetColorU32(with_alpha(c, 0.16f)),
                      (ts.y + pad.y * 2) * 0.5f);
    dl->AddText(ImVec2(p.x + pad.x, p.y + pad.y), ImGui::GetColorU32(c), text);
    ImGui::Dummy(ImVec2(ts.x + pad.x * 2, ts.y + pad.y * 2));
}

static void section(const char* title, const char* badge, const ImVec4& badge_col) {
    const float s = g_ui_scale;
    ImGui::Dummy(ImVec2(0, 10 * s));
    ImGui::PushFont(g_font_caps);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(col::kAccent, "%s", title);
    ImGui::PopFont();
    if (badge) {
        ImGui::SameLine(0, 10 * s);
        pill(badge, badge_col);
    }
    // A hairline from the left that fades out to the right.
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    ImGui::GetWindowDrawList()->AddRectFilledMultiColor(p, ImVec2(p.x + w, p.y + 1), u32(col::kAccentDim, 0.8f),
                                                        u32(col::kAccentDim, 0.0f), u32(col::kAccentDim, 0.0f),
                                                        u32(col::kAccentDim, 0.8f));
    ImGui::Dummy(ImVec2(0, 4 * s));
}

// ---- Rates ----------------------------------------------------------------------------------------------------------
// Base: frames the game renders (RT_EndFrame cadence). Generated: DLSS-G evaluations per second (one per generated
// frame). Presented: their sum while frame generation runs.
struct Rates {
    float base = 0, generated = 0, presented = 0, base_ms = 0;  // smoothed, whole frames per second
    float raw_base = 0, raw_generated = 0, raw_ms = 0;          // last half-second window / per-frame EMA (diagnostics)
};
static Rates g_rates;

// Readable rates: counted over half-second windows, shown as the average of the last two (about 1 s), so the numbers
// change twice a second and are whole. The last window's raw values stay available for Diagnostics.
static void update_rates() {
    static LARGE_INTEGER freq, start;
    static uint64_t frames, evals0;
    static float prev_base = -1, prev_gen = -1;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (!freq.QuadPart)
        QueryPerformanceFrequency(&freq);
    const encore_uir::FgStats f = encore_uir::fg_stats();
    if (!start.QuadPart || f.evaluations < evals0) {
        start = now;
        evals0 = f.evaluations;
        frames = 0;
    }
    ++frames;
    g_rates.raw_ms = g_frame_ms;
    const double dt = double(now.QuadPart - start.QuadPart) / double(freq.QuadPart);
    if (dt < 0.5)
        return;
    const float base = float(frames / dt);
    const float gen = f.active && !f.suspended ? float(double(f.evaluations - evals0) / dt) : 0.0f;
    g_rates.raw_base = base;
    g_rates.raw_generated = gen;
    const float b = prev_base < 0 ? base : 0.5f * (base + prev_base);
    const float g = prev_gen < 0 ? gen : 0.5f * (gen + prev_gen);
    prev_base = base;
    prev_gen = gen;
    g_rates.base = std::round(b);
    g_rates.generated = std::round(g);
    g_rates.presented = g_rates.base + g_rates.generated;
    g_rates.base_ms = b > 0 ? 1000.0f / b : 0.0f;
    start = now;
    evals0 = f.evaluations;
    frames = 0;
}

// While the menu is closed. With frame generation: rendered rate, the estimated output rate (rendered + DLSS-G
// evaluations, not a display measurement) and the multiplier DLSS-G is running.
static void draw_fps_corner() {
    const ImGuiIO& io = ImGui::GetIO();
    const float m = 10 * g_ui_scale;
    const int c = config().fps_corner;
    const ImVec2 pos(c & 1 ? io.DisplaySize.x - m : m, c & 2 ? io.DisplaySize.y - m : m);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, ImVec2(c & 1 ? 1.0f : 0.0f, c & 2 ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(0.55f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10 * g_ui_scale, 5 * g_ui_scale));
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    const encore_uir::FgStats f = encore_uir::fg_stats();
    if (g_rates.generated > 0.5f)
        ImGui::Text("%3.0f rendered  \xC2\xB7  ~%3.0f output  \xC2\xB7  %ux", g_rates.base, g_rates.presented,
                    f.generated_per_frame + 1);
    else
        ImGui::Text("%3.0f fps", g_rates.base);
    ImGui::End();
    ImGui::PopStyleVar();
}

static std::string key_name(UINT vk);

// Launch hint: "Press <menu key> for KCD Smooth Frames" for a few seconds once the game draws, until the menu opens.
static ULONGLONG g_hint_start;
static bool g_hint_done;
static float hint_alpha() {
    if (g_hint_done || !config().start_hint)
        return 0.0f;
    const ULONGLONG now = GetTickCount64();
    if (!g_hint_start)
        g_hint_start = now;
    const float t = float(now - g_hint_start) / 1000.0f;
    constexpr float kShow = 8.0f, kFade = 1.5f;
    if (t >= kShow) {
        g_hint_done = true;
        return 0.0f;
    }
    return t > kShow - kFade ? (kShow - t) / kFade : 1.0f;
}
static bool hint_pending() { return !g_hint_done && config().start_hint; }

static void draw_start_hint(float a) {
    const ImGuiIO& io = ImGui::GetIO();
    const float s = g_ui_scale;
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 28 * s), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.78f * a);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, a);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * s, 9 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 2 * s);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Border, with_alpha(col::kAccentDim, 0.8f * a));
    ImGui::Begin("##hint", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    ImGui::TextUnformatted("Press");
    ImGui::SameLine();
    ImGui::PushFont(g_font_head);
    ImGui::TextColored(col::kAccent, "%s", key_name(config().toggle_key).c_str());
    ImGui::PopFont();
    ImGui::SameLine();
    ImGui::TextUnformatted("for KCD Smooth Frames");
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(4);
}

// ---- Controls shared by the pages -----------------------------------------------------------------------------------

// A combo over fixed labels; returns true when the selection changed.
static bool combo(const char* id, int* idx, const char* const* items, int n) {
    bool changed = false;
    if (ImGui::BeginCombo(id, items[std::clamp(*idx, 0, n - 1)])) {
        for (int i = 0; i < n; ++i)
            if (ImGui::Selectable(items[i], *idx == i) && *idx != i) {
                *idx = i;
                changed = true;
            }
        ImGui::EndCombo();
    }
    return changed;
}

// Settings read only at game start. Encore's are listed by controls::restart_pending(); HUD protection and 16-bit
// object motion are NativeFG's own, compared with their values when this session began.
struct StartupValues {
    bool uir, v16;
};
static const StartupValues& startup_values() {
    static const StartupValues v{config().encore_uir, config().velocity16};
    return v;
}
static std::string restart_pending_all() {
    std::string s = controls::restart_pending();
    auto add = [&s](const char* name) { s += s.empty() ? name : std::string(", ") + name; };
    if (config().encore_uir != startup_values().uir)
        add("HUD protection");
    if (config().velocity16 != startup_values().v16)
        add("16-bit object motion");
    return s;
}

// Row for a setting read at game start: the control is followed by a "Next start" badge, which turns into
// "Restart needed" (and the label orange) once it differs from what this session runs with.
static const char* const kBadgeIdle = "Next start";
static const char* const kBadgePending = "Restart needed";
static bool g_row_pending;
static void row_restart(const char* label, const char* tip, const char* pending_name) {
    g_row_pending = restart_pending_all().find(pending_name) != std::string::npos;
    row(label, tip, g_row_pending ? &col::kWarn : nullptr);
    const float bw = std::max(pill_width(kBadgeIdle), pill_width(kBadgePending));
    ImGui::SetNextItemWidth(-(bw + ImGui::GetStyle().ItemSpacing.x));
}
static void restart_badge() {
    const char* text = g_row_pending ? kBadgePending : kBadgeIdle;
    const float bw = std::max(pill_width(kBadgeIdle), pill_width(kBadgePending));
    ImGui::SameLine();
    const float rem = ImGui::GetContentRegionAvail().x;
    if (rem > bw)
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - bw + (bw - pill_width(text)));
    pill(text, g_row_pending ? col::kWarn : col::kMuted);
    tooltip("Applies the next time the game starts.");
}

static bool group(const char* title, bool open_by_default = false) {
    ImGui::Dummy(ImVec2(0, 4 * g_ui_scale));
    ImGui::PushStyleColor(ImGuiCol_Header, with_alpha(col::kAccent, 0.06f));
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, with_alpha(col::kAccent, 0.12f));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, with_alpha(col::kAccent, 0.18f));
    ImGui::PushStyleColor(ImGuiCol_Text, col::kAccent);
    ImGui::PushFont(g_font_caps);
    const bool open = ImGui::CollapsingHeader(title, open_by_default ? ImGuiTreeNodeFlags_DefaultOpen : 0);
    ImGui::PopFont();
    ImGui::PopStyleColor(4);
    return open;
}

static bool g_capturing_key;
static UINT* g_capture_target;

static std::string key_name(UINT vk) {
    if (!vk)
        return "None";
    char name[64] = {};
    UINT sc = MapVirtualKeyA(vk, MAPVK_VK_TO_VSC);
    LONG lp = static_cast<LONG>(sc << 16);
    if (vk == VK_INSERT || vk == VK_DELETE || vk == VK_HOME || vk == VK_END || vk == VK_PRIOR || vk == VK_NEXT ||
        (vk >= VK_LEFT && vk <= VK_DOWN))
        lp |= 1 << 24;  // extended key
    if (!sc || !GetKeyNameTextA(lp, name, sizeof(name)))
        snprintf(name, sizeof(name), "Key 0x%02X", vk);
    return name;
}

static void capture_key() {
    static bool prev[256];
    static bool armed;
    if (!g_capturing_key || !g_capture_target) {
        armed = false;
        return;
    }
    bool now[256] = {};
    for (int vk = 8; vk < 256; ++vk)
        now[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (!armed) {  // the click that started it is not taken
        memcpy(prev, now, sizeof(prev));
        armed = true;
        return;
    }
    for (int vk = 8; vk < 256; ++vk) {
        if (!now[vk] || prev[vk])
            continue;
        if (vk == VK_ESCAPE) {
            g_capturing_key = false;
            break;
        }
        if (vk == VK_BACK && g_capture_target != &config().toggle_key) {  // Backspace clears an optional key
            *g_capture_target = 0;
        } else {
            if (vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == VK_XBUTTON1 || vk == VK_XBUTTON2 ||
                vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LSHIFT || vk == VK_RSHIFT ||
                vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LMENU || vk == VK_RMENU || vk == VK_LWIN ||
                vk == VK_RWIN || vk == VK_RETURN)
                continue;
            *g_capture_target = static_cast<UINT>(vk);
        }
        config_save();
        g_menu_key_down = true;  // the key is down right now: do not act on it
        g_capturing_key = false;
        logf("overlay: key set to 0x%02X (%s)", *g_capture_target, key_name(*g_capture_target).c_str());
        break;
    }
    memcpy(prev, now, sizeof(prev));
}

static void key_button(const char* id, UINT* key) {
    char label[96];
    if (g_capturing_key && g_capture_target == key)
        snprintf(label, sizeof(label), "Press a key...##%s", id);
    else
        snprintf(label, sizeof(label), "%s##%s", key_name(*key).c_str(), id);
    if (ImGui::Button(label, ImVec2(-FLT_MIN, 0))) {
        g_capturing_key = !(g_capturing_key && g_capture_target == key);
        g_capture_target = key;
    }
}

static int refresh_hz() {
    static ULONGLONG at;
    static int hz;
    if (GetTickCount64() - at > 2000) {
        at = GetTickCount64();
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (GetMonitorInfoW(MonitorFromWindow(g_window, MONITOR_DEFAULTTONEAREST), &mi) &&
            EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
            hz = int(dm.dmDisplayFrequency);
    }
    return hz;
}

// ---- Shared wording ---------------------------------------------------------------------------------------------------

static const char* const kTipRendered = "Frames the game renders per second, counted at the end of each game frame.";
static const char* const kTipOutput =
    "Rendered frames plus DLSS-G frame generation evaluations per second. An estimate: it is not measured at the "
    "display, so frames the driver paces, drops or holds back are not seen here.";
static const char* const kTipRunning =
    "Frames per rendered frame in DLSS-G's last evaluation (generated frames + 1). Can differ from the request "
    "(Dynamic mode, a menu pause, or the frame generation backend's own limits).";

// The multiplier DLSS-G is actually running, as text and a colour.
static void running_state(const encore_uir::FgStats& f, const controls::Fg& fg, char* out, size_t n, ImVec4* c) {
    *c = col::kMuted;
    if (!f.active)
        snprintf(out, n, "Unavailable");
    else if (f.user_off || fg.mode == 0)
        snprintf(out, n, "Off");
    else if (f.menu_paused)
        snprintf(out, n, "Paused (menu)");
    else if (f.suspended)
        snprintf(out, n, "Suspended");
    else if (f.generated_per_frame == 0)
        snprintf(out, n, "Not generating");
    else {
        snprintf(out, n, "%ux", f.generated_per_frame + 1);
        *c = fg.mode == 1 && f.generated_per_frame + 1 != unsigned(fg.multiplier) ? col::kWarn : col::kGood;
    }
}

// ---- Graphics -------------------------------------------------------------------------------------------------------

static void page_graphics() {
    using controls::Aa;
    const dlss::Status& d = dlss::status();
    const taa_dlss::Status& st = taa_dlss::status();
    taa_dlss::Settings& s = taa_dlss::settings();
    const bool dlss_ok = d.available || !d.init_tried;
    const Aa cur = controls::aa();

    section("Anti-aliasing");
    if (rows_begin("##aa")) {
        row("Method", "DLSS: more FPS. DLAA: best image, at full resolution. Game AA: whatever the game's own graphics "
                      "options say.");
        if (ImGui::BeginCombo("##aa_method", controls::aa_name(cur))) {
            static const char* const kLabels[] = {"DLSS   (more FPS)", "DLAA   (best image)", "Game AA"};
            for (int i = 0; i < static_cast<int>(Aa::Count); ++i) {
                const Aa a = static_cast<Aa>(i);
                ImGui::BeginDisabled(controls::aa_is_dlss(a) && !dlss_ok);
                if (ImGui::Selectable(kLabels[i], a == cur))
                    controls::set_aa(a);
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
        if (cur == Aa::Dlss) {
            row("Render quality", "Internal resolution before DLSS upscales.");
            static const char* const kQ[] = {"Quality", "Balanced", "Performance", "Ultra Performance"};
            int q = controls::dlss_quality() - 1;
            if (combo("##dlss_q", &q, kQ, 4))
                controls::set_dlss_quality(q + 1);
        }
        {
            const bool unused = controls::aa_is_dlss(cur);
            ImGui::BeginDisabled(unused);
            value_row("Game's own setting", "Anti-aliasing in the game's graphics options. While DLSS or DLAA is on it "
                                            "has no effect; it applies again with Game AA.",
                      unused ? col::kMuted : col::kText, "%s%s", aa::name(controls::game_aa()),
                      unused ? "   (not used)" : "   (change it in the game's options)");
            ImGui::EndDisabled();
        }
        if (controls::aa_is_dlss(cur)) {
            if (d.feature_created && d.running_preset[0] && strcmp(d.running_preset, "E") != 0)
                value_row("DLSS model", "This mod uses model E, the best one for this game. Something else is running.",
                          col::kWarn, "%s%s", d.running_preset,
                          d.preset_overridden ? "  (NVIDIA driver override)" : "  (E not available here)");
            if (d.init_tried && !d.available)
                value_row("Status", nullptr, col::kBad, "DLSS is not available on this system");
            else if (st.menu_stabilized)
                value_row("Resolution", nullptr, col::kMuted, "Pause menu (background stabilised)");
            else if (st.last_ok)
                value_row("Resolution", "Render resolution, then output resolution.", col::kMuted, "%u x %u  to  %u x %u",
                          st.render_width, st.render_height, st.target_width, st.target_height);
            else if (*st.last_error)
                value_row("Status", nullptr, col::kBad, "DLSS off: %s", st.last_error);
        }
        rows_end();
    }
    if (!controls::aa_game_vectors(cur))
        note(col::kWarn, "The game's current mode gives no motion data: frame generation estimates it. SMAA 2TX is better.");

    section("Image");
    if (rows_begin("##iq")) {
        if (cur == Aa::Dlaa) {
            row("Motion blur", "The game's camera blur. Try off if the sky corners turn grainy while turning.");
            if (toggle_setting("##dlaa_mb", &config().dlaa_motion_blur))
                s.dlaa_motion_blur = config().dlaa_motion_blur;
        }
        if (cur == Aa::Dlss) {
            row("Motion blur", "Drawn on the finished picture, so it stays smooth. Starts as the game's own option.");
            bool blur = taa_dlss::motion_blur_on();
            if (toggle("##dlss_mb", &blur)) {
                s.dlss_motion_blur = config().dlss_motion_blur = blur;
                config_save();
            }
            row("Fine bounced light", "Keeps the soft light in shaded places from turning blocky under DLSS. Costs a "
                                      "little speed on the lower Lighting settings.");
            if (toggle_setting("##gi", &config().fine_bounced_light))
                bounced_light::set_on(config().fine_bounced_light);
            row("Texture sharpness", "Texture detail at the output resolution. 0 is right for most; negative is "
                                     "sharper but can shimmer.");
            ImGui::BeginDisabled(!s.mip_bias);
            if (ImGui::SliderFloat("##mip_off", &s.mip_bias_offset, -1.5f, 1.5f, "%+.2f")) {
                config().mip_bias_offset = s.mip_bias_offset;
                config_save();
            }
            ImGui::EndDisabled();
        }
        row("Camera-cut guard", "On a dialogue cut or a teleport, frame generation blends the two frames instead of "
                                "warping one into the other. A very fast turn at a low frame rate can count as a cut.");
        if (toggle_setting("##cut", &config().cut_guard))
            s.cut_guard = config().cut_guard;
        if (far_shadows::available()) {
            row("Lighter far shadows", "A few percent more FPS: shadows more than about 27 m away are redrawn less "
                                       "often. Those shadows can move in small steps. Applies at once.");
            if (toggle_setting("##far_shadows", &config().far_shadows))
                far_shadows::set_on(config().far_shadows);
        }
        rows_end();
    }
}

// ---- Frame generation -----------------------------------------------------------------------------------------------

static void page_frame_generation() {
    const encore_uir::FgStats f = encore_uir::fg_stats();
    section("Frame generation");
    if (!f.active) {
        note(col::kMuted, "Frame generation backend not detected.");
        return;
    }
    controls::Fg fg = controls::fg();
    if (rows_begin("##fg")) {
        row("Mode", "Fixed: a set multiplier. Dynamic: the multiplier adapts to a target frame rate.");
        static const char* const kModes[] = {"Off", "Fixed", "Dynamic"};
        if (combo("##fg_mode", &fg.mode, kModes, 3))
            controls::set_fg(fg);
        if (fg.mode == 1) {
            row("Multiplier", "Frames shown per rendered frame. 5x and 6x are experimental.");
            static const char* const kMult[] = {"2x", "3x", "4x", "5x (experimental)", "6x (experimental)"};
            int m = fg.multiplier - 2;
            if (combo("##fg_mult", &m, kMult, 5)) {
                fg.multiplier = m + 2;
                controls::set_fg(fg);
            }
        } else if (fg.mode == 2) {
            row("Target (FPS)", "Output frame rate Dynamic mode aims for; 0 = the display's refresh rate. Press Enter "
                                "to apply.");
            int t = fg.target_fps;
            if (ImGui::InputInt("##fg_target", &t, 1, 10, ImGuiInputTextFlags_EnterReturnsTrue)) {
                fg.target_fps = std::clamp(t, 0, 1000);
                controls::set_fg(fg);
            }
            row("Allow 5x and 6x", "Lets Dynamic mode go above 4x.");
            bool six = fg.up_to_6x;
            if (toggle("##fg_six", &six)) {
                fg.up_to_6x = six;
                controls::set_fg(fg);
            }
        }
        if (fg.mode != 0) {
            controls::EncoreStartup e = controls::encore_startup();
            row_restart("Frame protection", "Cleans up tearing and ghosting on thin objects and moving shadows in "
                                            "generated frames. Costs a little GPU time.",
                        "Frame protection");
            if (toggle("##fprot", &e.frame_protection))
                controls::set_encore_startup(e);
            restart_badge();
        }
        rows_end();
    }
    if (fg.mode == 1 && fg.multiplier > 2 && !encore::capabilities().multiplier_path)
        note(col::kWarn, "Multipliers above 2x apply from the next game start.");
    if (fg.mode == 1 && !f.suspended && f.generated_per_frame > 0 && f.generated_per_frame + 1 != unsigned(fg.multiplier))
        note(col::kWarn, "DLSS-G is running %ux, not the requested %dx.", f.generated_per_frame + 1, fg.multiplier);
    note(col::kMuted, "Frame generation pauses by itself on the map, menus and loading screens.");
}

// ---- Display --------------------------------------------------------------------------------------------------------

// True when the NVIDIA driver profile forces Vertical Sync for the game (anything but "application setting");
// `name` gets the driver's value.
static bool driver_vsync(std::string* name) {
    constexpr uint32_t kAppControlled = 0x60925292;
    const nv_drs::Profile* p = nv_drs::current();
    if (!p || !p->read || !p->vsync.id || p->vsync.value == kAppControlled)
        return false;
    *name = nv_drs::vsync_name(p->vsync.value);
    return true;
}

// The NVIDIA driver's synchronisation settings for this game (core/nv_drs.h): read once at start, never written.
// Drawn in its own framed panel so it is not mistaken for settings NativeFG or RTX Encore change.
static void driver_panel(int hz) {
    using namespace nv_drs;
    const float s = g_ui_scale;
    ImGui::Dummy(ImVec2(0, 8 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12 * s, 10 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8 * s);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0.18f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.09f));
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
    ImGui::BeginChild("##driver", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    ImGui::PushFont(g_font_head);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("NVIDIA driver profile");
    ImGui::PopFont();
    ImGui::SameLine(0, 10 * s);
    pill("Read only", col::kMuted);
    tooltip("What the NVIDIA driver applies to KingdomCome.exe this session. KCD Smooth Frames reads these and never changes "
            "them; set them in the NVIDIA app.");

    const Profile* p = current();
    if (!p) {
        note(col::kMuted, "Reading the driver profile...");
    } else if (!p->read) {
        note(col::kMuted, "Driver settings could not be read: %s.", p->error.c_str());
    } else {
        auto where = [](const Setting& st) {
            return st.location == Location::CurrentProfile ? "game profile"
                   : st.location == Location::Global       ? "global"
                                                           : "default";
        };
        constexpr uint32_t kAppControlled = 0x60925292;
        const bool vsync_forced = p->vsync.id && p->vsync.value != kAppControlled;
        const bool vsync_on = vsync_forced && p->vsync.value == 0x47814940;
        const bool gsync = p->vrr_mode.id && p->vrr_mode.value != 0 && (!p->vrr_app.id || p->vrr_app.value == 0);
        if (rows_begin("##driver_rows")) {
            if (vsync_forced)
                value_row("Vertical Sync", "Anything but \"application setting\" overrides the game's own V-Sync.",
                          col::kMuted, "%s (%s)", vsync_name(p->vsync.value).c_str(), where(p->vsync));
            else
                value_row("Vertical Sync", "Anything but \"application setting\" overrides the game's own V-Sync.",
                          col::kMuted, "Application setting (the game decides)");
            value_row("G-SYNC", "Driver G-SYNC mode, and the game's G-SYNC application state if its profile changes it.",
                      col::kMuted, "%s (%s)%s%s",
                      p->vrr_mode.id ? vrr_mode_name(p->vrr_mode.value).c_str() : "Default", where(p->vrr_mode),
                      p->vrr_app.id && p->vrr_app.value ? ", game: " : "",
                      p->vrr_app.id && p->vrr_app.value ? vrr_app_name(p->vrr_app.value).c_str() : "");
            if (p->frame_limit.id && (p->frame_limit.value & 0xFFFF))
                value_row("Max frame rate", "NVIDIA driver frame cap.", col::kMuted, "%u FPS (%s)",
                          p->frame_limit.value & 0xFFFF, where(p->frame_limit));
            else
                value_row("Max frame rate", "NVIDIA driver frame cap.", col::kMuted, "Off");
            rows_end();
        }
        if (gsync && vsync_on && hz > 0)
            note(col::kMuted, "G-SYNC with driver V-Sync: keep any frame limit below %d FPS.", hz);
        note(col::kMuted, "Read at game start; NVIDIA app changes apply after a restart.");
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor(2);
}

// The brightness range in use: the 8-bit image up to paper white, then the highlights up to the peak (log scale).
static void hdr_range_bar(float paper, float peak) {
    const float s = g_ui_scale, w = ImGui::GetContentRegionAvail().x, h = 10 * s, line = ImGui::GetTextLineHeight();
    if (w < 40 * s)
        return;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    const ImVec2 a(p0.x, p0.y + 7 * s), b(p0.x + w, a.y + h);
    constexpr float kLow = 20.0f;  // nits at the left end
    const float top = std::max(peak, paper);
    const float x = std::clamp(a.x + w * std::log(paper / kLow) / std::log(top / kLow), a.x, b.x);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImU32 dark = u32(col::kFrame), paper_c = u32(col::kText, 0.75f), gold = u32(col::kAccent);
    dl->AddRectFilledMultiColor(a, ImVec2(x, b.y), dark, paper_c, paper_c, dark);
    dl->AddRectFilledMultiColor(ImVec2(x, a.y), b, paper_c, gold, gold, paper_c);
    dl->AddRect(a, b, u32(col::kAccentDim, 0.8f));
    dl->AddRectFilled(ImVec2(x - s, a.y - 3 * s), ImVec2(x + s, b.y + 3 * s), u32(col::kText));
    const float ty = b.y + 5 * s;
    const char* left = "Image";
    const char* right = "Sun, sky, fire";
    const float rw = ImGui::CalcTextSize(right).x;
    dl->AddText(ImVec2(a.x, ty), u32(col::kMuted), left);
    if (ImGui::CalcTextSize(left).x + rw + 12 * s < w)
        dl->AddText(ImVec2(b.x - rw, ty), u32(col::kAccent), right);
    ImGui::Dummy(ImVec2(w, ty - p0.y + line + 3 * s));
}

static void page_display() {
    const int hz = refresh_hz();
    Config& c = config();

    section("HDR");
    if (rows_begin("##hdr")) {
        row("HDR", "Real HDR10 output: the sun, sky, fire and reflections keep the brightness the game's own image cuts "
                   "off. Applies at once. Needs an HDR display with HDR switched on in Windows before the game starts.");
        if (toggle_setting("##hdr_on", &c.hdr_enabled))
            hdr_output::set_on(c.hdr_enabled);
        if (hdr::active()) {
            const float peak = hdr::settings().peak;
            row("Image brightness", "Brightness of the game world's normally lit surfaces (paper white). 200 suits "
                                    "most rooms; lower it in the dark, raise it in daylight. Applies at once.");
            if (ImGui::SliderInt("##hdr_paper", &c.hdr_paper_white, 80, 500, "%d nits", ImGuiSliderFlags_AlwaysClamp))
                hdr_output::set_levels(c.hdr_paper_white, c.hdr_menu_white, c.hdr_peak);
            if (ImGui::IsItemDeactivatedAfterEdit())
                config_save();
            row("Menu brightness", "Brightness of the interface alone: inventory, map, menus, HUD and this window. "
                                   "Lower it if menus glare. Loading and title screens follow it too.");
            if (ImGui::SliderInt("##hdr_menu", &c.hdr_menu_white, 80, 500, "%d nits", ImGuiSliderFlags_AlwaysClamp))
                hdr_output::set_levels(c.hdr_paper_white, c.hdr_menu_white, c.hdr_peak);
            if (ImGui::IsItemDeactivatedAfterEdit())
                config_save();
            if (c.hdr_enabled) {
                value_row("Highlights", "The brightest the sun, fire and reflections get. Read from the display when it "
                                        "reports it.", col::kMuted, "Up to %.0f nits (%s)", peak,
                          c.hdr_peak > 0 ? "set in kcd_clarity.ini"
                          : hdr_output::display_peak() > 0 ? "your display's peak"
                                                           : "typical; your display reports none");
                row("Range", "How the display's brightness is shared: left of the mark the normal image, right of it "
                             "the highlights.");
                hdr_range_bar(hdr::settings().paper_white, peak);
                if (peak < 2 * hdr::settings().paper_white)
                    value_row("", nullptr, col::kWarn, "Little room left for highlights: lower the image brightness.");
            } else {
                value_row("Highlights", nullptr, col::kMuted, "Off: the game's normal image");
            }
        } else if (c.hdr_enabled) {
            value_row("Status", "HDR in Windows: Win+Alt+B, or Settings > System > Display. Then restart the game.",
                      col::kWarn, "%s", hdr_output::state_text());
        }
        rows_end();
    }

    section("Frame rate limit");
    if (rows_begin("##pacing")) {
        row("Frame limit", "Caps frames on screen per second. With frame generation it caps output frames and limits "
                           "rendering to limit / multiplier, following multiplier changes and Dynamic mode.");
        bool on = c.limiter_fps > 0;
        static int value = 0;
        if (value <= 0)
            value = c.limiter_fps > 0 ? c.limiter_fps : (hz ? hz / 2 : 120);
        if (toggle("##lim_on", &on))
            controls::set_limiter(on ? value : 0);
        if (c.limiter_fps > 0) {
            row("Limit (FPS)", "Press Enter to apply.");
            if (ImGui::InputInt("##lim_v", &value, 1, 10, ImGuiInputTextFlags_EnterReturnsTrue))
                controls::set_limiter(std::clamp(value, 1, 1000));
            value = std::clamp(value, 1, 1000);
            if (hz >= 60) {
                row("Presets", "The refresh rate and its divisors: they pace most evenly without V-Sync or VRR.");
                const float gap = ImGui::GetStyle().ItemSpacing.x;
                const float bw = std::max(1.0f, (ImGui::GetContentRegionAvail().x - 3 * gap) / 4.0f);
                for (int div = 1; div <= 4; ++div) {
                    const int v = hz / div;
                    char b[24];
                    snprintf(b, sizeof(b), "%d##p%d", v, div);
                    if (div > 1)
                        ImGui::SameLine(0, gap);
                    if (ImGui::Button(b, ImVec2(bw, 0))) {
                        value = v;
                        controls::set_limiter(v);
                    }
                }
            }
            value_row("Rendering capped at", "With frame generation: the limit divided by the running multiplier.",
                      col::kMuted, "%.0f fps", std::round(frame_limiter::rendered_limit()));
        }
        rows_end();
    }

    if (encore::capabilities().present) {
        section("Sync and latency");
        if (rows_begin("##sync")) {
            row("NVIDIA Reflex", "Lower input latency. Boost also keeps GPU clocks up when the CPU is the limit (more "
                                 "power). The game has no Reflex of its own, so Off is the game's behaviour.");
            static const char* const kReflex[] = {"Off", "On", "On + Boost"};
            int r = controls::reflex_mode();
            if (combo("##reflex", &r, kReflex, 3))
                controls::set_reflex_mode(r);
            std::string forced;
            if (driver_vsync(&forced))
                value_row("V-Sync", "The NVIDIA driver profile forces Vertical Sync for this game (below), so the "
                                    "game's own V-Sync setting is overridden.",
                          col::kText, "NVIDIA driver: %s", forced.c_str());
            else
                value_row("V-Sync", "Set in the game's own options. The NVIDIA driver can override it in the NVIDIA "
                                    "app (Vertical sync for this game).",
                          col::kText, "Game setting");
            rows_end();
        }
    }

    section("Performance overlay");
    if (rows_begin("##ov")) {
        row("FPS counter", "Shown while this window is closed: rendered frame rate, and with frame generation the "
                           "estimated output frame rate and running multiplier.");
        toggle_setting("##fps", &config().show_fps);
        row("Position", nullptr);
        static const char* const kPos[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
        ImGui::BeginDisabled(!config().show_fps);
        if (combo("##fps_pos", &config().fps_corner, kPos, 4))
            config_save();
        ImGui::EndDisabled();
        rows_end();
    }

    driver_panel(hz);
}

// ---- Advanced -------------------------------------------------------------------------------------------------------

static void segment_bar(const char* label, float ms, float total, const ImVec4& c) {
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.32f);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float wbar = ImGui::GetContentRegionAvail().x - 80 * g_ui_scale;
    const float hb = ImGui::GetTextLineHeight() * 0.6f;
    const float y = p.y + (ImGui::GetTextLineHeight() - hb) * 0.5f;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + wbar, y + hb), ImGui::GetColorU32(col::kFrame), hb * 0.5f);
    const float f = total > 0 ? std::clamp(ms / total, 0.0f, 1.0f) : 0.0f;
    if (f > 0)
        dl->AddRectFilled(ImVec2(p.x, y), ImVec2(p.x + std::max(wbar * f, hb), y + hb), ImGui::GetColorU32(c), hb * 0.5f);
    ImGui::Dummy(ImVec2(wbar, ImGui::GetTextLineHeight()));
    ImGui::SameLine();
    ImGui::Text("%.2f ms", ms);
}

static void diagnostics() {
    const gpu_timing::Stats& g = gpu_timing::stats();
    if (gpu_timing::enabled() && g.valid) {
        segment_bar("Scene", g.scene_ms, g.frame_ms, ImVec4(0.45f, 0.62f, 0.85f, 1));
        segment_bar("AA / DLSS", g.dlss_ms, g.frame_ms, col::kAccent);
        segment_bar("Post + UI", g.post_ms, g.frame_ms, ImVec4(0.55f, 0.75f, 0.60f, 1));
        note(col::kMuted, "GPU %.2f ms, CPU %.2f ms per rendered frame", g.frame_ms, g.cpu_ms);
    }
    note(col::kMuted, "Raw (last 0.5 s): rendered %.1f fps, DLSS-G evaluations %.1f /s, frame %.2f ms", g_rates.raw_base,
         g_rates.raw_generated, g_rates.raw_ms);
    const sym::Status& ss = sym::status();
    const dlss::Status& d = dlss::status();
    const taa_dlss::Status& st = taa_dlss::status();
    const encore_uir::FgStats f = encore_uir::fg_stats();
    note(col::kMuted, "Game %s, %d functions, %d missing", ss.known_build ? "known build" : "untested build", ss.resolved,
         ss.missing);
    note(col::kMuted, "Engine AA %s, TAA pattern %d", aa::name(aa::active()), game::snapshot().taa_pattern);
    note(col::kMuted, "DLSS %s, %llu calls, %llu skipped", d.available ? "ready" : "unavailable", d.evaluations,
         static_cast<unsigned long long>(st.skipped_calls));
    const encore::Capabilities& ec = encore::capabilities();
    note(col::kMuted, "FG backend %s (%s), %s GPU, FG %s %s, up to %dx; interop %s; its menu %s",
         ec.present ? ec.version.c_str() : "not found", ec.status ? "status file" : "no status file", ec.gpu.c_str(),
         ec.fg_state.c_str(), ec.fg_dll.c_str(), ec.max_multiplier, f.active ? "on" : "off",
         ec.menu_hidden ? "hidden" : ec.restart_to_hide ? "hidden from the next start" : "shown (recovery)");
    note(col::kMuted, "F10: DLSS capture (kcd_dlss_*_1..4.bmp). Recovery: [ui] replace_encore_menu=0.");
}

static void about() {
    note(col::kText, "KCD Smooth Frames " KC_VERSION);
    note(col::kMuted, "Native motion vectors, DLAA, DLSS and frame generation for Kingdom Come: Deliverance.");
    ImGui::Dummy(ImVec2(0, 4 * g_ui_scale));
    note(col::kMuted, "Based on KCD1 Clarity by eonflux7 (MIT).");
    note(col::kMuted, "Frame generation by RTX Encore (SilyNoMeta), controlled through its settings file.");
    note(col::kMuted, "NVIDIA DLSS and Streamline under NVIDIA's licenses. Dear ImGui (MIT), MinHook (BSD 2-Clause).");
    note(col::kMuted, "Cinzel and EB Garamond fonts (SIL Open Font License 1.1).");
    note(col::kMuted, "Unofficial. Not affiliated with Warhorse Studios, Deep Silver, NVIDIA or the RTX Encore project.");
}

static void page_advanced() {
    section("Controls");
    if (rows_begin("##keys")) {
        row("Menu key", "Opens and closes this window. Click, then press a key (Esc cancels).");
        key_button("menu_key", &config().toggle_key);
        row("Frame generation key", "Turns frame generation on and off while playing. Click, then press a key; "
                                    "Backspace clears, Esc cancels.");
        key_button("fg_key", &config().fg_toggle_key);
        row("Launch hint", "Shows \"Press <menu key> for KCD Smooth Frames\" for a few seconds when the game starts.");
        toggle_setting("##start_hint", &config().start_hint);
        rows_end();
    }

    if (group("Diagnostics"))
        diagnostics();
    if (group("About"))
        about();
}

// ---- Window ---------------------------------------------------------------------------------------------------------

enum class Page { Graphics, FrameGen, Display, Advanced, Count };
static Page g_page = Page::Graphics;

// Status card: small caption over a value; click = go to its page.
static void stat_card(const char* id, const char* caption, const char* value, const ImVec4& vc, const char* tip,
                      Page page, float w) {
    const float s = g_ui_scale;
    const float h = g_font_caps->FontSize * 0.72f + g_font_head->FontSize * 1.08f + 21 * s;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##card", ImVec2(w, h));
    const bool hov = ImGui::IsItemHovered();
    ImGui::PopID();
    tooltip(tip);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // A dark inset plate with a gold rule on top; the caption in small engraved capitals.
    const ImVec2 q(p.x + w, p.y + h);
    dl->AddRectFilledMultiColor(p, q, u32(col::kFrame, hov ? 0.95f : 0.70f), u32(col::kFrame, hov ? 0.95f : 0.70f),
                                u32(col::kSide, 0.9f), u32(col::kSide, 0.9f));
    dl->AddRect(p, q, u32(hov ? col::kAccent : col::kAccentDim, hov ? 0.75f : 0.40f), 2 * s);
    dl->AddLine(ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, p.y + 1), u32(col::kAccent, hov ? 0.7f : 0.35f));
    dl->PushClipRect(p, ImVec2(q.x - 8 * s, q.y), true);
    const float cap = g_font_caps->FontSize * 0.72f;
    dl->AddText(g_font_caps, cap, ImVec2(p.x + 12 * s, p.y + 8 * s), u32(col::kMuted), caption);
    dl->AddText(g_font_head, g_font_head->FontSize * 1.08f, ImVec2(p.x + 12 * s, p.y + 11 * s + cap),
                u32(vc), value);
    dl->PopClipRect();
    if (clicked) {
        g_page = page;
    }
}

static void status_cards() {
    const encore_uir::FgStats f = encore_uir::fg_stats();
    const controls::Fg fg = controls::fg();
    const controls::Aa a = controls::aa();
    char rendered[32], output[32], running[48], aa_text[48];
    snprintf(rendered, sizeof(rendered), "%.0f fps", g_rates.base);
    if (g_rates.generated > 0.5f)
        snprintf(output, sizeof(output), "~%.0f fps", g_rates.presented);
    else
        snprintf(output, sizeof(output), "%.0f fps", g_rates.base);
    ImVec4 run_col;
    running_state(f, fg, running, sizeof(running), &run_col);
    if (run_col.x == col::kMuted.x && run_col.y == col::kMuted.y)
        run_col = col::kText;
    if (f.active && fg.mode == 1 && !f.suspended && f.generated_per_frame > 0 &&
        f.generated_per_frame + 1 != unsigned(fg.multiplier)) {
        const size_t n = strlen(running);
        snprintf(running + n, sizeof(running) - n, " (%dx set)", fg.multiplier);
    }
    if (a == controls::Aa::Dlss) {
        static const char* const kQ[] = {"", "Quality", "Balanced", "Performance", "Ultra Perf."};
        snprintf(aa_text, sizeof(aa_text), "DLSS %s", kQ[std::clamp(controls::dlss_quality(), 1, 4)]);
    } else {
        snprintf(aa_text, sizeof(aa_text), "%s", a == controls::Aa::Game ? aa::name(controls::game_aa()) : controls::aa_name(a));
    }

    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float avail = ImGui::GetContentRegionAvail().x;
    const bool two_rows = avail < 600 * g_ui_scale;  // narrow window: 2 x 2 so values are never clipped
    const float w = two_rows ? (avail - gap) * 0.5f : (avail - 3 * gap) * 0.25f;
    stat_card("rendered", "Rendered", rendered, col::kText, kTipRendered, Page::FrameGen, w);
    ImGui::SameLine(0, gap);
    stat_card("output", "Output (estimated)", output, g_rates.generated > 0.5f ? col::kText : col::kMuted, kTipOutput,
              Page::FrameGen, w);
    if (!two_rows)
        ImGui::SameLine(0, gap);
    stat_card("fg", "Frame generation", running, run_col, kTipRunning, Page::FrameGen, w);
    ImGui::SameLine(0, gap);
    stat_card("aa", "Anti-aliasing", aa_text, col::kText, "Graphics tab.", Page::Graphics, w);
}

// Shown on every page while a startup setting differs from what this session runs with.
static void restart_banner(const std::string& pending) {
    const float s = g_ui_scale;
    char text[512];
    snprintf(text, sizeof(text), "Restart the game to apply: %s", pending.c_str());
    const ImVec2 pad(12 * s, 7 * s);
    const float w = ImGui::GetContentRegionAvail().x;
    const float th = ImGui::CalcTextSize(text, nullptr, false, w - pad.x * 2).y;
    const ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + th + pad.y * 2), ImGui::GetColorU32(with_alpha(col::kWarn, 0.10f)), 2 * s);
    dl->AddRect(p, ImVec2(p.x + w, p.y + th + pad.y * 2), ImGui::GetColorU32(with_alpha(col::kWarn, 0.45f)), 2 * s);
    const ImVec2 local = ImGui::GetCursorPos();
    ImGui::SetCursorPos(ImVec2(local.x + pad.x, local.y + pad.y));
    ImGui::PushStyleColor(ImGuiCol_Text, col::kWarn);
    ImGui::PushTextWrapPos(local.x + w - pad.x);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
    ImGui::SetCursorPos(local);
    ImGui::Dummy(ImVec2(w, th + pad.y * 2));
}

// Tabs in engraved capitals across the top, like the game's options screen: the chosen one in gold with a short
// underline and a diamond, the others in parchment. Returns the page to draw.
static Page page_tabs() {
    const float s = g_ui_scale;
    static const char* const kTabs[] = {"Graphics", "Frame Generation", "Display", "Advanced"};
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float pad_x = 14 * s, h = g_font_caps->FontSize + 16 * s;
    const ImVec2 row0 = ImGui::GetCursorScreenPos();
    const float row_w = ImGui::GetContentRegionAvail().x;
    // Shrink the padding if the window is too narrow for all four at full size.
    float text_w = 0;
    for (const char* t : kTabs)
        text_w += g_font_caps->CalcTextSizeA(g_font_caps->FontSize, FLT_MAX, 0, t).x;
    const int n = static_cast<int>(Page::Count);
    const float px = std::clamp((row_w - text_w) / (2.0f * n), 4 * s, pad_x);
    for (int i = 0; i < n; ++i) {
        const Page page = static_cast<Page>(i);
        const ImVec2 ts = g_font_caps->CalcTextSizeA(g_font_caps->FontSize, FLT_MAX, 0, kTabs[i]);
        if (i)
            ImGui::SameLine(0, 0);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##tab", ImVec2(ts.x + 2 * px, h)))
            g_page = page;
        const bool hov = ImGui::IsItemHovered();
        ImGui::PopID();
        const bool sel = g_page == page;
        if (hov && !sel)
            dl->AddRectFilledMultiColor(p, ImVec2(p.x + ts.x + 2 * px, p.y + h), u32(col::kAccent, 0.0f),
                                        u32(col::kAccent, 0.0f), u32(col::kAccent, 0.07f), u32(col::kAccent, 0.07f));
        const ImVec4 tc = sel ? col::kAccent : hov ? col::kText : col::kMuted;
        dl->AddText(g_font_caps, g_font_caps->FontSize, ImVec2(p.x + px, p.y + (h - ts.y) * 0.5f - 2 * s), u32(tc),
                    kTabs[i]);
        if (sel) {
            const float y = p.y + h - 3 * s, cx = p.x + px + ts.x * 0.5f;
            ornament_line(dl, ImVec2(p.x + px * 0.5f, y), ImVec2(p.x + ts.x + px * 1.5f, y), 1.0f, false);
            const float r = 3 * s;
            dl->AddQuadFilled(ImVec2(cx, y - r), ImVec2(cx + r, y), ImVec2(cx, y + r), ImVec2(cx - r, y),
                              u32(col::kAccent));
        }
    }
    const float y = ImGui::GetCursorScreenPos().y;
    dl->AddLine(ImVec2(row0.x, y), ImVec2(row0.x + row_w, y), u32(col::kAccentDim, 0.45f));
    ImGui::Dummy(ImVec2(0, 4 * s));
    return g_page;
}

// The window: a full-screen shade behind it (a pause screen, faded in), a dark panel with a double gold frame and
// corner marks, the title in engraved capitals over an ornamental rule, the status plates, the tabs, the page and
// a footer with the key hint.
static void draw_menu_window() {
    const float s = g_ui_scale;
    ImGuiIO& io = ImGui::GetIO();

    // Fade in over ~140 ms each time the menu opens (it is only drawn while open, so a gap in frames = reopened).
    static int last_frame = -10;
    static double opened_at;
    if (ImGui::GetFrameCount() != last_frame + 1)
        opened_at = ImGui::GetTime();
    last_frame = ImGui::GetFrameCount();
    const float fade = std::clamp(float(ImGui::GetTime() - opened_at) / 0.14f, 0.0f, 1.0f);
    const float ease = fade * fade * (3.0f - 2.0f * fade);

    ImDrawList* bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilledMultiColor(ImVec2(0, 0), io.DisplaySize, IM_COL32(6, 4, 2, int(120 * ease)),
                                IM_COL32(6, 4, 2, int(120 * ease)), IM_COL32(4, 3, 2, int(185 * ease)),
                                IM_COL32(4, 3, 2, int(185 * ease)));

    ImGui::SetNextWindowSize(ImVec2(std::min(820 * s, io.DisplaySize.x - 40), std::min(680 * s, io.DisplaySize.y - 40)),
                             ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSizeConstraints(ImVec2(std::min(580 * s, io.DisplaySize.x), std::min(440 * s, io.DisplaySize.y)),
                                        io.DisplaySize);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_FirstUseEver,
                            ImVec2(0.5f, 0.5f));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.35f + 0.65f * ease);
    ImGui::Begin("KCD Smooth Frames###main", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    // Frame: outer gold line, inner faint line, corner marks.
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 a = ImGui::GetWindowPos();
        const ImVec2 b(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
        const float in = 5 * s;
        dl->AddRectFilledMultiColor(a, ImVec2(b.x, a.y + 90 * s), u32(col::kAccent, 0.05f), u32(col::kAccent, 0.05f),
                                    u32(col::kAccent, 0.0f), u32(col::kAccent, 0.0f));
        dl->AddRect(ImVec2(a.x + 0.5f, a.y + 0.5f), ImVec2(b.x - 0.5f, b.y - 0.5f), u32(col::kAccentDim, 0.85f), 2 * s);
        dl->AddRect(ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), u32(col::kAccentDim, 0.30f), 1 * s);
        corner_marks(dl, ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), 18 * s, u32(col::kAccent, 0.9f));
    }

    // Title over an ornamental rule.
    {
        const char* title = "KCD Smooth Frames";
        ImGui::PushFont(g_font_big);
        const float tw = ImGui::CalcTextSize(title).x;
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - tw) * 0.5f);
        ImGui::TextColored(col::kAccent, "%s", title);
        ImGui::PopFont();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ornament_line(ImGui::GetWindowDrawList(), ImVec2(p.x + w * 0.18f, p.y + 2 * s),
                      ImVec2(p.x + w * 0.82f, p.y + 2 * s), 1.0f, true);
        ImGui::Dummy(ImVec2(0, 12 * s));
    }

    status_cards();
    const std::string pending = restart_pending_all();
    if (!pending.empty()) {
        ImGui::Dummy(ImVec2(0, 2 * s));
        restart_banner(pending);
    }
    const sym::Status& ss = sym::status();
    if (ss.missing)
        note(col::kBad, "%d engine functions not found: inactive (unsupported game version?)", ss.missing);
    ImGui::Dummy(ImVec2(0, 6 * s));

    const Page page = page_tabs();
    const float footer_h = ImGui::GetTextLineHeightWithSpacing() + 12 * s;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4 * s, 2 * s));
    ImGui::BeginChild("##page", ImVec2(0, -footer_h), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleVar();
    switch (page) {
    case Page::Graphics: page_graphics(); break;
    case Page::FrameGen: page_frame_generation(); break;
    case Page::Display: page_display(); break;
    case Page::Advanced: page_advanced(); break;
    default: break;
    }
    ImGui::Dummy(ImVec2(0, 6 * s));
    ImGui::EndChild();

    // Footer: the key hint, centred under a rule.
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x;
        ornament_line(ImGui::GetWindowDrawList(), ImVec2(p.x, p.y + 3 * s), ImVec2(p.x + w, p.y + 3 * s), 0.8f, false);
        ImGui::Dummy(ImVec2(0, 8 * s));
        char hint[160];
        snprintf(hint, sizeof(hint), "%s closes this menu  \xC2\xB7  settings save automatically",
                 key_name(config().toggle_key).c_str());
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (w - ImGui::CalcTextSize(hint).x) * 0.5f));
        ImGui::TextDisabled("%s", hint);
    }
    capture_key();
    ImGui::End();
    ImGui::PopStyleVar();
}

bool visible() { return g_menu_visible && g_drawn; }

void begin_frame() {
    static bool first = true;
    if (first) {
        g_menu_visible = config().show_on_start;
        first = false;
        startup_values();  // what this session runs with, before anything can change it
        if (config().vsync_to_game && controls::vsync() != 0) {  // config_rev 4: V-Sync is the game's (or driver's)
            logf("overlay: V-Sync override (%s) cleared: the game's own V-Sync setting applies",
                 controls::vsync() == 1 ? "off" : "on");
            controls::set_vsync(0);
        }
        config().vsync_to_game = false;
    }
    ++g_frame_serial;
    poll_key(config().toggle_key, &g_menu_key_down, &g_menu_visible);
    // Optional frame generation on/off key (same focus rule as the menu key).
    static bool fg_down;
    const UINT fk = config().fg_toggle_key;
    const bool down = fk && !g_capturing_key && (GetAsyncKeyState(static_cast<int>(fk)) & 0x8000) &&
                      g_window && GetForegroundWindow() == g_window;
    if (down && !fg_down)
        controls::toggle_fg();
    fg_down = down;
}

static DXGI_FORMAT typed_rtv_format(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// The Win32 backend works in window client coordinates; the menu is drawn into the presented image. They differ when
// Windows scales the game (DPI-unaware process at a display scale above 100 %: client 2048x1152, image 2560x1440),
// which put the menu's cursor away from the pointer. Lay the menu out in image pixels and scale this frame's
// mouse positions (queued from `first` on) by image / client. No-op when the sizes match.
static void map_cursor_to_image(int first) {
    RECT rc{};
    if (!g_target_w || !g_target_h || !GetClientRect(g_window, &rc) || rc.right <= 0 || rc.bottom <= 0)
        return;
    if (UINT(rc.right) == g_target_w && UINT(rc.bottom) == g_target_h)
        return;
    const float sx = float(g_target_w) / float(rc.right), sy = float(g_target_h) / float(rc.bottom);
    static bool logged;
    if (!logged) {
        logged = true;
        logf("overlay: window client %ldx%ld but image %ux%u (Windows DPI scaling?); menu cursor scaled %.3f x %.3f",
             rc.right, rc.bottom, g_target_w, g_target_h, sx, sy);
    }
    ImGui::GetIO().DisplaySize = ImVec2(float(g_target_w), float(g_target_h));
    ImVector<ImGuiInputEvent>& q = ImGui::GetCurrentContext()->InputEventsQueue;
    for (int i = std::max(first, 0); i < q.Size; ++i) {
        ImGuiInputEvent& e = q[i];
        if (e.Type == ImGuiInputEventType_MousePos && e.MousePos.PosX != -FLT_MAX) {
            e.MousePos.PosX *= sx;
            e.MousePos.PosY *= sy;
        }
    }
}

static ID3D11RenderTargetView* make_rtv(ID3D11Resource* target, HRESULT* result) {
    ID3D11RenderTargetView* rtv = nullptr;
    HRESULT hr = g_device->CreateRenderTargetView(target, nullptr, &rtv);
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(hr) && SUCCEEDED(target->QueryInterface(IID_PPV_ARGS(&tex)))) {
        D3D11_TEXTURE2D_DESC td;  // typeless image: view it with the matching typed format
        tex->GetDesc(&td);
        tex->Release();
        D3D11_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = typed_rtv_format(td.Format);
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        if (rd.Format != DXGI_FORMAT_UNKNOWN)
            hr = g_device->CreateRenderTargetView(target, &rd, &rtv);
    }
    *result = hr;
    return rtv;
}

// Our own draws: no UI replay, no interface draw counting. The DX11 backend restores pipeline state itself, except the
// render targets we bind.
static void paint(ID3D11RenderTargetView* rtv, ImDrawData* data) {
    d3d11::ScopedInside inside;
    ID3D11RenderTargetView* saved_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* saved_dsv = nullptr;
    g_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved_rtvs, &saved_dsv);
    g_context->OMSetRenderTargets(1, &rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(data);
    g_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved_rtvs, saved_dsv);
    for (auto* r : saved_rtvs)
        if (r)
            r->Release();
    if (saved_dsv)
        saved_dsv->Release();
}

static uint64_t g_built_serial = ~0ull;  // frame the draw data below belongs to
static bool g_built;                     // it holds something to draw
static ImDrawList* g_shade;              // the shade behind the menu (ImGui's background list), null = none
static Marks g_marks;

// Where this frame's draw lists put pixels (the shade apart).
static void collect_marks(ImDrawData* data) {
    g_marks.n = 0;
    g_marks.shade = g_shade != nullptr;
    const float W = data->DisplaySize.x, H = data->DisplaySize.y;
    for (const ImDrawList* dl : data->CmdLists) {
        if (dl == g_shade || dl->VtxBuffer.empty())
            continue;
        ImVec2 a(FLT_MAX, FLT_MAX), b(-FLT_MAX, -FLT_MAX), ca = a, cb = b;
        for (const ImDrawVert& v : dl->VtxBuffer) {
            a = ImVec2(std::min(a.x, v.pos.x), std::min(a.y, v.pos.y));
            b = ImVec2(std::max(b.x, v.pos.x), std::max(b.y, v.pos.y));
        }
        for (const ImDrawCmd& c : dl->CmdBuffer) {
            if (!c.ElemCount)
                continue;
            ca = ImVec2(std::min(ca.x, c.ClipRect.x), std::min(ca.y, c.ClipRect.y));
            cb = ImVec2(std::max(cb.x, c.ClipRect.z), std::max(cb.y, c.ClipRect.w));
        }
        const D3D11_RECT r{LONG(std::floor(std::clamp(std::max(a.x, ca.x), 0.0f, W))),
                           LONG(std::floor(std::clamp(std::max(a.y, ca.y), 0.0f, H))),
                           LONG(std::ceil(std::clamp(std::min(b.x, cb.x), 0.0f, W))),
                           LONG(std::ceil(std::clamp(std::min(b.y, cb.y), 0.0f, H)))};
        if (r.left >= r.right || r.top >= r.bottom)
            continue;
        if (g_marks.n < Marks::kMax) {
            g_marks.rect[g_marks.n++] = r;
        } else {  // more lists than ever seen: grow the last one
            D3D11_RECT& l = g_marks.rect[Marks::kMax - 1];
            l = {std::min(l.left, r.left), std::min(l.top, r.top), std::max(l.right, r.right),
                 std::max(l.bottom, r.bottom)};
        }
    }
}

// HDR: our own menu follows the menu brightness too. Drawn into the scene's range, so only downwards.
static void dim(ImDrawData* data) {
    const float k = hdr::active() ? std::min(hdr::ui_gain(), 1.0f) : 1.0f;
    if (k == 1.0f)
        return;
    const auto scale = [k](ImU32 c, int shift) { return ImU32(float(c >> shift & 0xFF) * k + 0.5f) << shift; };
    for (ImDrawList* dl : data->CmdLists)
        if (dl != g_shade)
            for (ImDrawVert& v : dl->VtxBuffer)
                v.col = (v.col & IM_COL32_A_MASK) | scale(v.col, IM_COL32_R_SHIFT) | scale(v.col, IM_COL32_G_SHIFT) |
                        scale(v.col, IM_COL32_B_SHIFT);
}

// Lays out this engine frame's menu / counter / hint, once. False: nothing to draw.
static bool build() {
    if (g_built_serial == g_frame_serial)
        return g_built;
    g_built_serial = g_frame_serial;
    g_built = false;
    g_shade = nullptr;
    update_timing();
    const bool visible = g_menu_visible;
    if (visible && !input::status().captured) {  // just opened
        g_in.virtual_cursor = false;
        g_in.stuck_frames = 0;
        g_in.raw_mouse = g_in.legacy_mouse = g_in.os_cursor_fed = 0;
        input::real_cursor_pos(&g_in.last_real);
        ScreenToClient(g_window, &g_in.last_real);
    }
    if (!visible && input::status().captured)  // just closed
        logf("overlay: input while open: mouse reports raw %u, legacy %u; cursor %s, OS position fed %u frames",
             g_in.raw_mouse, g_in.legacy_mouse, g_in.virtual_cursor ? "virtual" : "OS", g_in.os_cursor_fed);
    input::set_captured(visible);
    if (!visible && !config().show_fps && !hint_pending())
        return false;
    update_rates();

    const int first_event = ImGui::GetCurrentContext()->InputEventsQueue.Size;  // older ones are already scaled
    POINT motion = drain_messages();
    ImGui::GetIO().MouseDrawCursor = visible;
    ImGui_ImplDX11_NewFrame();
    {
        input::OwnCalls own;  // the backend's cursor calls see the real cursor
        ImGui_ImplWin32_NewFrame();
    }
    if (visible)
        update_virtual_cursor(motion);
    map_cursor_to_image(first_event);
    ImGui::NewFrame();
    if (visible)
        draw_menu_window();
    else if (config().show_fps)
        draw_fps_corner();
    if (visible)
        g_hint_done = true;  // the menu was found: no hint any more
    else if (const float ha = hint_alpha(); ha > 0.0f)
        draw_start_hint(ha);
    if (visible)
        g_shade = ImGui::GetBackgroundDrawList();
    ImGui::Render();
    collect_marks(ImGui::GetDrawData());
    dim(ImGui::GetDrawData());
    g_built = true;
    return true;
}

// Renders into `target` (render thread). Returns true if the menu was drawn.
static bool render(ID3D11Resource* target) {
    std::lock_guard lock(g_render_mutex);
    if (!build())
        return false;
    if (g_rtv && g_rtv_target != target) {
        g_rtv->Release();
        g_rtv = nullptr;
    }
    if (!g_rtv) {
        HRESULT hr;
        g_rtv = make_rtv(target, &hr);
        if (!g_rtv) {
            static int fails;
            if (++fails <= 4)
                logf("overlay: CreateRenderTargetView on %p failed 0x%08lx", target, hr);
            return false;
        }
        g_rtv_target = target;
        g_target_w = g_target_h = 0;
        if (ID3D11Texture2D* tex = nullptr; SUCCEEDED(target->QueryInterface(IID_PPV_ARGS(&tex)))) {
            D3D11_TEXTURE2D_DESC td;
            tex->GetDesc(&td);
            tex->Release();
            g_target_w = td.Width;
            g_target_h = td.Height;
        }
        logf("overlay: drawing into %p", target);
    }
    paint(g_rtv, ImGui::GetDrawData());
    return g_shade != nullptr;
}

const Marks* prepare(ID3D11DeviceContext* ctx, UINT width, UINT height) {
    if (!g_menu_visible && !config().show_fps && !hint_pending())
        return nullptr;
    if (!g_initialized) {
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        ensure_init(dev, find_game_window());
        dev->Release();
        if (!g_initialized)
            return nullptr;  // nothing is drawn either
    }
    std::lock_guard lock(g_render_mutex);
    if (!g_target_w) {
        g_target_w = width;
        g_target_h = height;
    }
    return build() ? &g_marks : nullptr;
}

void draw_shade(ID3D11DeviceContext*, ID3D11Resource* target) {
    std::lock_guard lock(g_render_mutex);
    if (g_built_serial != g_frame_serial || !g_shade)
        return;
    HRESULT hr;
    ID3D11RenderTargetView* rtv = make_rtv(target, &hr);
    if (!rtv)
        return;
    const ImDrawData* all = ImGui::GetDrawData();
    ImDrawData d;
    d.Valid = true;
    d.DisplayPos = all->DisplayPos;
    d.DisplaySize = all->DisplaySize;
    d.FramebufferScale = all->FramebufferScale;
    d.OwnerViewport = all->OwnerViewport;
    d.CmdLists.push_back(g_shade);
    d.CmdListsCount = 1;
    d.TotalVtxCount = g_shade->VtxBuffer.Size;
    d.TotalIdxCount = g_shade->IdxBuffer.Size;
    paint(rtv, &d);
    rtv->Release();
}

// The window procedure is hooked early (not only once the menu opens) so engine console changes reach the game's
// main thread from the start. Only a real game-sized window of this process qualifies (not a splash screen).
static void ensure_wndproc() {
    static ULONGLONG next_try;
    if (!g_game_wndproc && GetTickCount64() >= next_try) {
        next_try = GetTickCount64() + 1000;
        HWND w = find_game_window();
        RECT rc{};
        if (w && GetClientRect(w, &rc) && rc.right >= 800 && rc.bottom >= 600)
            install_wndproc(w);
    }
}

// RT_EndFrame, after the interface and the UI layer: draws into the image the game is about to present. Under RTX
// Encore's present route the game's Present never reaches a D3D11 swap chain through the DXGI hook, so the old
// Present-only path never initialized the overlay (F8 only toggled the frame generation pause).
void on_end_frame() {
    ensure_wndproc();
    if (!g_menu_visible && !config().show_fps && !hint_pending()) {
        if (g_initialized && input::status().captured)
            input::set_captured(false);
        g_drawn = false;
        return;
    }
    if (g_drawn_serial == g_frame_serial)
        return;
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11Resource* target = hudless::final_target(&ctx);
    if (!target)
        return;  // final image not tracked (no Encore integration): the Present hook draws instead
    if (!g_initialized) {
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        ensure_init(dev, find_game_window());
        dev->Release();
        if (!g_initialized)
            return;
    }
    g_drawn_serial = g_frame_serial;
    g_drawn = render(target);
}

bool wants_hdr_image() {
    ensure_wndproc();
    if (g_menu_visible || config().show_fps || hint_pending())
        return true;
    if (g_initialized && input::status().captured)
        input::set_captured(false);
    g_drawn = false;
    return false;
}

void draw_hdr_image(ID3D11DeviceContext* ctx, ID3D11Resource* target) {
    if (!g_initialized) {
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        ensure_init(dev, find_game_window());
        dev->Release();
        if (!g_initialized)
            return;
    }
    g_drawn_serial = g_frame_serial;
    g_drawn = render(target);
}

void on_present(IDXGISwapChain* swapchain) {
    if (g_drawn_serial == g_frame_serial || (!g_menu_visible && !config().show_fps && !hint_pending()))
        return;
    if (!g_initialized) {
        ID3D11Device* dev = nullptr;
        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(swapchain->GetDevice(IID_PPV_ARGS(&dev))))
            return;
        swapchain->GetDesc(&desc);
        ensure_init(dev, desc.OutputWindow);
        dev->Release();
        if (!g_initialized)
            return;
    }
    DXGI_SWAP_CHAIN_DESC desc;
    if (FAILED(swapchain->GetDesc(&desc)) || desc.OutputWindow != g_window)
        return;  // some other swapchain (not the game window)
    ID3D11Texture2D* back_buffer = nullptr;
    if (FAILED(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))))
        return;
    back_buffer->Release();  // identity only; the view holds its own reference
    g_drawn_serial = g_frame_serial;
    g_drawn = render(back_buffer);
}

void on_resize_begin() {
    std::lock_guard lock(g_render_mutex);
    if (g_rtv) {
        g_rtv->Release();
        g_rtv = nullptr;
        g_rtv_target = nullptr;
    }
}

}  // namespace kc::overlay
