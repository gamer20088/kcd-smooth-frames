// Stand-in console, no game or window. Compile with /std:c++20 /EHsc /Isrc and user32.lib.
#include "../src/game/cvars.cpp"
#include <cstdio>
#include <thread>

namespace kc {
static sym::Status symbols;
const sym::Status& sym::status() { return symbols; }
void logf(const char*, ...) {}
}

using namespace kc;
static int value, calls, registered;
static int __fastcall get(void*) { return value; }
static void __fastcall set(void*, int v) { value = v; ++calls; }
static void* __fastcall find(void*, const char* name) {
    static void* methods[8]{};
    methods[cvars::kGetIVal] = reinterpret_cast<void*>(&get);
    methods[cvars::kSetInt] = reinterpret_cast<void*>(&set);
    static auto* table = methods;
    return strcmp(name, "mode") == 0 ? &table : nullptr;
}

static void* ours_methods[8]{nullptr, nullptr, reinterpret_cast<void*>(&get), nullptr,
                             nullptr, nullptr, nullptr, reinterpret_cast<void*>(&set)};
static void** ours = ours_methods;

int main() {
    using namespace cvars;
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        printf("%s %s\n", ok ? "ok" : "FAIL", what);
        failed += !ok;
    };
    for (const builds::Build& b : builds::kBuilds) {  // the guard's own operands must lead to the listed addresses
        int32_t console, active;
        memcpy(&console, b.guard_bytes + 3, 4);
        memcpy(&active, b.guard_bytes + 16, 4);
        uint32_t mode = 0;
        for (const auto& d : b.data)
            if (d.id == builds::Id::g_AntialiasingModeActive)
                mode = d.rva;
        check(b.guard + 7 + console == b.console && b.guard + 20 + active == mode && builds::find(b.timestamp) == &b, b.name);
    }
    check(!builds::find(0), "no other build is known");
    const builds::Build& build = builds::kBuilds[0];
    std::vector<unsigned char> image(build.console + sizeof(void*));
    symbols.build = &build;
    symbols.module_base = reinterpret_cast<uintptr_t>(image.data());
    symbols.known_build = true;
    memcpy(image.data() + build.guard, build.guard_bytes, sizeof build.guard_bytes);
    std::thread render([] {
        set_int("mode", 1);
        set_int("mode", 2);
    });
    render.join();
    run_main_thread();
    check(pending() == 1 && !calls, "request waits for console initialization");
    void* methods[kGetCVar + 1]{};
    methods[kGetCVar] = reinterpret_cast<void*>(&find);
    auto* table = methods;
    auto** con = &table;
    memcpy(image.data() + build.console, &con, sizeof con);
    run_main_thread();
    check(!pending() && calls == 1 && get_int("mode", -1) == 2, "only latest request applied once");
    get_int("ours", -1);
    run_main_thread();  // looked up too early: unknown
    methods[kRegisterInt] = reinterpret_cast<void*>(+[](void*, const char* n, int v, int flags, const char*, void* cb) -> void* {
        registered += strcmp(n, "ours") == 0 && v == 7 && !flags && !cb;
        return &ours;
    });
    register_int("ours", "help", 7);
    set_int("ours", 5);
    run_main_thread();
    check(registered == 1 && calls == 2 && value == 5 && get_int("ours", -1) == 5, "own variable registered, then written");
    g_state = 0;
    symbols.known_build = false;
    set_int("mode", 3);
    run_main_thread();
    check(!pending() && !set_int("mode", 4) && value != 3, "unknown build rejects further writes");
    return failed != 0;
}
