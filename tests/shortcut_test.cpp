// Link as menu_shot.cpp. Feed window messages and render polls independently, without sending OS input.
#include <windows.h>
#include "ui/controls.h"
static HWND window = reinterpret_cast<HWND>(1);
static HWND foreground = window;
static UINT held;
static int toggles;
static HWND fake_foreground() { return foreground; }
static SHORT fake_state(int key) { return UINT(key) == held ? SHORT(0x8000) : 0; }
namespace kc::controls { void fake_toggle() { ++toggles; } }
static LONG message_time;
static LONG fake_message_time() { return message_time ? message_time : LONG(GetTickCount()) + 1; }
#define GetMessageTime fake_message_time
#define GetForegroundWindow fake_foreground
#define GetAsyncKeyState fake_state
#define toggle_fg fake_toggle
#include "../src/ui/overlay.cpp"
#undef toggle_fg
#undef GetAsyncKeyState
#undef GetForegroundWindow
#undef GetMessageTime

namespace kc { State& state() { static State s; return s; } }
static LRESULT CALLBACK sink(HWND, UINT, WPARAM, LPARAM) { return 0; }

int main() {
    using namespace kc;
    using namespace kc::overlay;
    g_window = window;
    g_game_wndproc = sink;
    config().fg_toggle_key = VK_F7;
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        printf("%s %s\n", ok ? "ok" : "FAIL", name);
        failures += !ok;
    };
    auto tap = [](UINT key) {
        wndproc(window, WM_KEYDOWN, key, 1);
        wndproc(window, WM_KEYUP, key, 0xc0000001);
    };
    begin_frame();
    tap(VK_DELETE);
    begin_frame();
    check(g_menu_visible, "menu tap between polls opens");
    begin_frame();
    check(g_menu_visible, "tap consumed once");
    tap(VK_DELETE);
    begin_frame();
    check(!g_menu_visible, "second tap closes");
    tap(VK_F7);
    begin_frame();
    check(toggles == 1, "FG tap between polls");
    toggles = 0;
    held = VK_F7;
    wndproc(window, WM_KEYDOWN, held, 1);
    begin_frame();
    wndproc(window, WM_KEYDOWN, held, 0x40000001);
    begin_frame();
    held = 0;
    wndproc(window, WM_KEYUP, VK_F7, 0xc0000001);
    begin_frame();
    check(toggles == 1, "held key and repeats toggle once");
    tap(VK_F7);
    foreground = nullptr;
    begin_frame();
    foreground = window;
    begin_frame();
    check(toggles == 1, "focus loss discards tap");
    tap(VK_F7);
    wndproc(window, WM_KILLFOCUS, 0, 0);
    begin_frame();
    check(toggles == 1, "brief focus loss between frames discards tap");
    tap(VK_F7);
    config().fg_toggle_key = VK_F6;
    begin_frame();
    check(toggles == 1, "rebinding discards the old pending key");
    config().fg_toggle_key = VK_F7;
    begin_frame();
    g_capturing_key = true;
    tap(VK_F7);
    begin_frame();
    g_capturing_key = false;
    begin_frame();
    check(toggles == 1, "binding capture discards tap");
    held = VK_F7;
    begin_frame();
    check(toggles == 2, "polling alone still works without window messages");
    held = 0;
    begin_frame();
    // Loading: the render thread sees the tap, the window thread handles its message seconds later.
    g_menu_visible = false;
    const LONG pressed_at = LONG(GetTickCount());
    held = VK_DELETE;
    begin_frame();
    check(g_menu_visible, "menu opens while the window thread is busy");
    held = 0;
    begin_frame();
    begin_frame();
    message_time = pressed_at;
    tap(VK_DELETE);
    message_time = 0;
    begin_frame();
    check(g_menu_visible, "the late message of a handled press is ignored");
    Sleep(40);
    tap(VK_DELETE);
    begin_frame();
    check(!g_menu_visible, "the next short tap still closes");
    return failures != 0;
}
