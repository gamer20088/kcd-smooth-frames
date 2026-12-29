#include "game/cvars.h"

#include <windows.h>

#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "core/log.h"
#include "game/symbols.h"

namespace kc::cvars {

namespace {

constexpr uintptr_t kConsoleRva = 0x29D1768;
// r_AntialiasingMode's change callback (0x1FBE43B): mov rcx,[IConsole]; lea rdx,"r_MSAA"; mov [AA active],eax;
// mov rax,[rcx]; call [rax+0B8h] (GetCVar). Checked before the console is used.
constexpr uintptr_t kGuardRva = 0x1FBE43B;
// Read from WHGame.dll's file bytes (dumpbin's listing shows only 6 bytes per line, which hid the disp32 high bytes).
const uint8_t kGuard[] = {0x48, 0x8B, 0x0D, 0x26, 0x33, 0xA1, 0x00, 0x48, 0x8D, 0x15, 0xD7, 0x84, 0x7E, 0x00, 0x89,
                          0x05, 0x75, 0x18, 0x5D, 0x01, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xB8, 0x00, 0x00, 0x00};
constexpr size_t kRegisterInt = 0x18 / 8, kGetCVar = 0xB8 / 8, kGetIVal = 0x10 / 8, kSetInt = 0x38 / 8;

using RegisterIntFn = void*(__fastcall*)(void* console, const char* name, int value, int flags, const char* help, void* changed);
using GetCVarFn = void*(__fastcall*)(void* console, const char* name);
using GetIValFn = int(__fastcall*)(void* cvar);
using SetIntFn = void(__fastcall*)(void* cvar, int value);

std::mutex g_m;
std::vector<std::pair<std::string, int>> g_writes;
struct Own {
    const char *name, *help;
    int value;
};
std::vector<Own> g_own;  // to be registered
std::vector<std::string> g_lookups;
std::unordered_map<std::string, void*> g_cache;  // nullptr: looked up, unknown
int g_state;  // 0 untried, 1 ok, -1 unavailable
HWND g_window;

void* console() {
    if (g_state < 0)
        return nullptr;
    const sym::Status& s = sym::status();
    if (!s.module_base || !s.known_build) {
        g_state = -1;
        return nullptr;
    }
    if (g_state == 0) {
        const bool ok = memcmp(reinterpret_cast<const void*>(s.module_base + kGuardRva), kGuard, sizeof(kGuard)) == 0;
        g_state = ok ? 1 : -1;
        logf("cvars: engine console %s", ok ? "available" : "code differs; settings that need it are off");
        if (!ok)
            return nullptr;
    }
    return *reinterpret_cast<void* volatile*>(s.module_base + kConsoleRva);
}

template <class F> F vfn(void* obj, size_t index) { return reinterpret_cast<F>((*reinterpret_cast<void***>(obj))[index]); }

}  // namespace

void set_window(HWND hwnd) {
    std::lock_guard lock(g_m);
    g_window = hwnd;
}

void register_int(const char* name, const char* help, int value) {
    std::lock_guard lock(g_m);
    g_own.push_back({name, help, value});
}

bool set_int(const char* name, int value) {
    HWND window;
    {
        std::lock_guard lock(g_m);
        if (g_state < 0)
            return false;
        for (auto& w : g_writes)
            if (w.first == name) {
                w.second = value;  // the latest request wins
                name = nullptr;
                break;
            }
        if (name)
            g_writes.emplace_back(name, value);
        window = g_window;
    }
    if (window)
        PostMessageW(window, WM_NULL, 0, 0);  // wake the main thread's message loop
    return true;
}

int get_int(const char* name, int fallback) {
    void* cv = nullptr;
    {
        std::lock_guard lock(g_m);
        auto it = g_cache.find(name);
        if (it == g_cache.end()) {
            bool queued = false;
            for (const auto& l : g_lookups)
                queued = queued || l == name;
            if (!queued)
                g_lookups.emplace_back(name);
            return fallback;
        }
        cv = it->second;
    }
    return cv ? vfn<GetIValFn>(cv, kGetIVal)(cv) : fallback;
}

int pending() {
    std::lock_guard lock(g_m);
    return static_cast<int>(g_writes.size());
}

void run_main_thread() {
    void* con;
    std::vector<std::pair<std::string, int>> writes;
    std::vector<std::string> lookups;
    std::vector<Own> own;
    {
        std::lock_guard lock(g_m);
        if (g_writes.empty() && g_lookups.empty() && g_own.empty())
            return;
        // Protect the build check (g_state) with the same lock as set_int. Leave requests queued
        // while the known engine is initializing, so a newer request can still replace them.
        con = console();
        if (!con && g_state >= 0)
            return;
        writes.swap(g_writes);
        lookups.swap(g_lookups);
        own.swap(g_own);
    }
    if (!con)
        return;
    for (const Own& o : own) {
        void* cv = vfn<GetCVarFn>(con, kGetCVar)(con, o.name);
        if (!cv)
            cv = vfn<RegisterIntFn>(con, kRegisterInt)(con, o.name, o.value, 0, o.help, nullptr);
        logf("cvars: %s %s", o.name, cv ? "registered" : "could not be registered");
        std::lock_guard lock(g_m);
        g_cache[o.name] = cv;
    }
    auto lookup = [&](const std::string& n) -> void* {
        {
            std::lock_guard lock(g_m);
            auto it = g_cache.find(n);
            if (it != g_cache.end())
                return it->second;
        }
        void* cv = vfn<GetCVarFn>(con, kGetCVar)(con, n.c_str());
        std::lock_guard lock(g_m);
        g_cache[n] = cv;
        if (!cv)
            logf("cvars: %s not found", n.c_str());
        return cv;
    };
    for (const auto& n : lookups)
        lookup(n);
    for (const auto& [n, v] : writes) {
        void* cv = lookup(n);
        if (!cv)
            continue;
        const int before = vfn<GetIValFn>(cv, kGetIVal)(cv);
        vfn<SetIntFn>(cv, kSetInt)(cv, v);
        logf("cvars: %s %d -> %d (now %d)", n.c_str(), before, v, vfn<GetIValFn>(cv, kGetIVal)(cv));
    }
}

}  // namespace kc::cvars
