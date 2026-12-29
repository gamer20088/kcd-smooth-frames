#pragma once

// The engine's console variables (r_AntialiasingMode, r_VSync, sys_MaxFPS, ...) through its own IConsole, so their
// change callbacks run exactly as when the game's options menu sets them.
//
// IConsole* is the static at WHGame RVA 0x29D1768; IConsole::GetCVar is vtable +0xB8 and ICVar::GetIVal / Set(int)
// are +0x10 / +0x38, RegisterInt is +0x18 (as the r_AntialiasingMode callback 0x1FBE3DC uses them for r_MSAA / r_MSAA_samples).
// Writes are queued and executed on the game's main thread (the window's message thread, where the engine runs its
// console), from the window procedure hook; reads are plain loads of the ICVar's value.
#include <windows.h>

namespace kc::cvars {

// The game window whose procedure runs run_main_thread (writes post WM_NULL to it to be picked up promptly).
void set_window(HWND hwnd);

// Any thread. A variable of our own, created on the main thread before any queued write. Both texts must stay valid.
void register_int(const char* name, const char* help, int value);
// Any thread. Queues `name = value` for the main thread. Returns false if the console is not available.
bool set_int(const char* name, int value);
// Any thread. The current value, or `fallback` if the variable is unknown (the lookup itself runs on the main thread
// once; until then the fallback is returned).
int get_int(const char* name, int fallback);
// Main thread (window procedure): runs the queued writes and pending lookups.
void run_main_thread();
// Number of writes waiting for the main thread (for the interface).
int pending();

}  // namespace kc::cvars
