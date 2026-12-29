#include "core/thread_freeze.h"

#include <windows.h>

#include <atomic>
#include <cstring>

#include "core/log.h"

namespace kc::thread_freeze {

namespace {
// The real functions: this DLL's own imports are redirected as well.
using ThreadFn = DWORD(WINAPI*)(HANDLE);
ThreadFn g_suspend, g_resume;
std::atomic<DWORD> g_owner;  // the thread that holds the lock through suspended threads; changed with the lock held
int g_held;                  // its suspended threads, one lock level each

DWORD WINAPI suspend(HANDLE thread) {
    const HANDLE heap = GetProcessHeap();
    const bool locked = HeapLock(heap) != 0;
    const DWORD r = g_suspend(thread);
    const DWORD error = GetLastError();
    if (locked) {
        if (r != DWORD(-1)) {
            g_owner = GetCurrentThreadId();
            ++g_held;
        } else {
            HeapUnlock(heap);
        }
    }
    SetLastError(error);
    return r;
}

DWORD WINAPI resume(HANDLE thread) {
    const DWORD r = g_resume(thread);
    const DWORD error = GetLastError();
    if (g_owner == GetCurrentThreadId()) {  // also when it failed: better let go early than never
        if (--g_held == 0)
            g_owner = 0;
        HeapUnlock(GetProcessHeap());
    }
    SetLastError(error);
    return r;
}

void** import_slot(uint8_t* base, const char* name) {
    const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress)
        return nullptr;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (!d->OriginalFirstThunk)
            continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* slots = reinterpret_cast<void**>(base + d->FirstThunk);
        for (size_t i = 0; names[i].u1.AddressOfData; ++i)
            if (!IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal) &&
                !strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData)->Name, name))
                return slots + i;
    }
    return nullptr;
}

bool write(void** slot, void* value) {
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
        return false;
    InterlockedExchangePointer(slot, value);
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}
}  // namespace

bool guard(void* module) {
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    g_suspend = reinterpret_cast<ThreadFn>(GetProcAddress(kernel, "SuspendThread"));
    g_resume = reinterpret_cast<ThreadFn>(GetProcAddress(kernel, "ResumeThread"));
    if (!g_suspend || !g_resume)
        return false;
    void** s = import_slot(static_cast<uint8_t*>(module), "SuspendThread");
    void** r = import_slot(static_cast<uint8_t*>(module), "ResumeThread");
    // ResumeThread first: a lock is never taken without the call that gives it back in place.
    return s && r && write(r, reinterpret_cast<void*>(&resume)) && write(s, reinterpret_cast<void*>(&suspend));
}

void install(const std::wstring& dir) {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&install), &self);
    const HMODULE encore = GetModuleHandleW((dir + L"version.dll").c_str());
    const bool is_encore = encore && GetProcAddress(encore, "Encore_GetMenuStatus");
    const bool ours = self && guard(self), theirs = is_encore && guard(encore);
    logf("thread freeze guard: this mod %s, RTX Encore %s", ours ? "on" : "OFF",
         theirs ? "on" : is_encore ? "OFF" : "not loaded");
}

}  // namespace kc::thread_freeze
