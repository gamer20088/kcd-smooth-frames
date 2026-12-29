#pragma once

#include <string>

// Hooking code (MinHook, Detours) suspends every other thread while it patches. RTX Encore's allocates memory in
// between: when a suspended thread was just inside the heap, the allocation waits for it for ever and the game hangs at
// start. Two such freezes at once (Encore's and ours) can also suspend each
// other. Guarded code takes the process heap's lock before its first SuspendThread and gives it back with the last
// ResumeThread: no suspended thread can hold the heap, and only one freeze runs at a time.
namespace kc::thread_freeze {

// Redirects `module`'s imports of SuspendThread / ResumeThread. False: it does not import both.
bool guard(void* module);
// This DLL and, when loaded, RTX Encore (version.dll in `dir`, which ends in a backslash). Before the first hook.
void install(const std::wstring& dir);

}  // namespace kc::thread_freeze
