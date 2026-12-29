// The diagnostic capture must not react to F10 alone (Steam screenshots and other mods use it), nor outside the game.
#include <windows.h>

#include <cstdio>

static bool g_f10, g_ctrl, g_shift, g_front;
static SHORT fake_key(int vk) {
    return SHORT((vk == VK_F10 && g_f10) || (vk == VK_CONTROL && g_ctrl) || (vk == VK_SHIFT && g_shift) ? 0x8000 : 0);
}
static DWORD fake_owner(HWND, DWORD* pid) {
    *pid = g_front ? GetCurrentProcessId() : 4;
    return 1;
}
#define GetAsyncKeyState fake_key
#define GetWindowThreadProcessId fake_owner
#include "ui/capture_key.h"

int main() {
    int bad = 0;
    for (int i = 0; i < 16; ++i) {
        g_f10 = i & 1, g_ctrl = i & 2, g_shift = i & 4, g_front = i & 8;
        const bool ok = kc::capture_keys_down() == (i == 15);
        bad += !ok;
        printf("%s F10 %d Ctrl %d Shift %d in front %d\n", ok ? "PASS" : "FAIL", g_f10, g_ctrl, g_shift, g_front);
    }
    printf("capture_key_test: %d failures\n", bad);
    return bad != 0;
}
