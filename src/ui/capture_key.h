#pragma once

#include <windows.h>

namespace kc {

// Ctrl+Shift+F10 in the game: saves diagnostic pictures next to the DLL (about 60 MB). Not F10 alone: players have
// that key on other things (Steam screenshots), and every press stalled the game and filled its folder.
inline bool capture_keys_down() {
    const auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (!down(VK_F10) || !down(VK_CONTROL) || !down(VK_SHIFT))
        return false;
    DWORD owner = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &owner);
    return owner == GetCurrentProcessId();
}

}  // namespace kc
