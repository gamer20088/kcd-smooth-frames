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
static int value, calls;
static int __fastcall get(void*) { return value; }
static void __fastcall set(void*, int v) { value = v; ++calls; }
static void* __fastcall find(void*, const char* name) {
    static void* methods[8]{};
    methods[cvars::kGetIVal] = reinterpret_cast<void*>(&get);
    methods[cvars::kSetInt] = reinterpret_cast<void*>(&set);
    static auto* table = methods;
    return strcmp(name, "mode") == 0 ? &table : nullptr;
}

int main() {
    using namespace cvars;
    int failed = 0;
    auto check = [&](bool ok, const char* what) {
        printf("%s %s\n", ok ? "ok" : "FAIL", what);
        failed += !ok;
    };
    std::vector<unsigned char> image(kConsoleRva + sizeof(void*));
    symbols.module_base = reinterpret_cast<uintptr_t>(image.data());
    symbols.known_build = true;
    memcpy(image.data() + kGuardRva, kGuard, sizeof kGuard);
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
    memcpy(image.data() + kConsoleRva, &con, sizeof con);
    run_main_thread();
    check(!pending() && calls == 1 && get_int("mode", -1) == 2, "only latest request applied once");
    g_state = 0;
    symbols.known_build = false;
    set_int("mode", 3);
    run_main_thread();
    check(!pending() && !set_int("mode", 4) && value != 3, "unknown build rejects further writes");
    return failed != 0;
}
