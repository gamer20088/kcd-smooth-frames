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

// The addresses are in builds.h. The guard is r_AntialiasingMode's change callback: mov rcx,[IConsole];
// lea rdx,"r_MSAA"; mov [AA active],eax; mov rax,[rcx]; call [rax+0B8h] (GetCVar). Checked before the console is used.
constexpr size_t kGetCVar = 0xB8 / 8, kGetIVal = 0x10 / 8, kSetInt = 0x38 / 8;

using GetCVarFn = void*(__fastcall*)(void* console, const char* name);
using GetIValFn = int(__fastcall*)(void* cvar);
using SetIntFn = void(__fastcall*)(void* cvar, int value);

std::mutex g_m;
std::vector<std::pair<std::string, int>> g_writes;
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
        const bool ok = memcmp(reinterpret_cast<const void*>(s.module_base + s.build->guard), s.build->guard_bytes,
                               sizeof(s.build->guard_bytes)) == 0;
        g_state = ok ? 1 : -1;
        logf("cvars: engine console %s", ok ? "available" : "code differs; settings that need it are off");
        if (!ok)
            return nullptr;
    }
    return *reinterpret_cast<void* volatile*>(s.module_base + s.build->console);
}

template <class F> F vfn(void* obj, size_t index) { return reinterpret_cast<F>((*reinterpret_cast<void***>(obj))[index]); }

}  // namespace

void set_window(HWND hwnd) { g_window = hwnd; }

bool set_int(const char* name, int value) {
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
    }
    if (g_window)
        PostMessageW(g_window, WM_NULL, 0, 0);  // wake the main thread's message loop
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
    std::vector<std::pair<std::string, int>> writes;
    std::vector<std::string> lookups;
    {
        std::lock_guard lock(g_m);
        if (g_writes.empty() && g_lookups.empty())
            return;
        writes.swap(g_writes);
        lookups.swap(g_lookups);
    }
    void* con = console();
    if (!con)
        return;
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
