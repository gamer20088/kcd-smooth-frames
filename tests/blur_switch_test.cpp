// blur_switch.cpp against the player's own WHGame.dll, mapped without running any of its code. Argument: its path.
// Every place in the code that addresses r_MotionBlur is found by scanning, so a missed reader would fail the test.
#include "../src/game/blur_switch.cpp"

#include <cstdarg>
#include <cstdio>
#include <vector>
namespace kc {
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
}  // namespace kc
using namespace kc::blur_switch;
static int g_fail;
#define CHECK(c, m) do { const bool ok_ = (c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", m); g_fail += !ok_; } while (0)
static std::vector<uint32_t> refs(const uint8_t* base, int64_t target) {
    std::vector<uint32_t> r;
    for (uint32_t at = 0x1000; at < 0x2180000; ++at) {
        int32_t rel;
        memcpy(&rel, base + at, 4);
        if (int64_t(at) + 4 + rel == target) r.push_back(at);
    }
    return r;
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    auto* base = reinterpret_cast<uint8_t*>(LoadLibraryExW(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!base) { printf("cannot map\n"); return 2; }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const auto* build = kc::builds::find(nt->FileHeader.TimeDateStamp);
    if (!build) { printf("unknown build\n"); return 2; }
    const uint32_t variable = build->motion_blur, site = build->blur_sites[1];
    // The variable's registration, the one use that stays on the game's.
    const uint32_t registration = build->timestamp == 0x69ccd815 ? 0x1FB49E4 : 0x1FB10A8;
    std::vector<uint8_t> before(base + 0x1000, base + 0x2180000);
    CHECK(refs(base, variable).size() == 4, "four places address the variable: three readers and its registration");
    set(5);
    CHECK(!available(), "nothing before install");
    DWORD old;
    VirtualProtect(base + site, 1, PAGE_EXECUTE_READWRITE, &old);
    base[site] ^= 1;
    CHECK(!install(base) && !available(), "other code: refused");
    base[site] ^= 1;
    VirtualProtect(base + site, 1, old, &old);
    CHECK(memcmp(before.data(), base + 0x1000, before.size()) == 0, "and nothing was changed");
    CHECK(install(base) && install(base), "installs, once");
    const auto left = refs(base, variable);
    CHECK(left.size() == 1 && left[0] == registration, "only the registration still uses the game's variable");
    CHECK(refs(base, reinterpret_cast<uint8_t*>(const_cast<LONG*>(g_value)) - base).size() == 3, "three readers use ours");
    size_t changed = 0;
    for (size_t i = 0; i < before.size(); ++i) changed += before[i] != base[0x1000 + i];
    CHECK(changed > 0 && changed <= 12, "no other byte of the code changed");
    const int game = *reinterpret_cast<int*>(base + variable);
    set(0); CHECK(*g_value == 0, "off");
    set(2); CHECK(*g_value == 2 && *reinterpret_cast<int*>(base + variable) == game, "on; the game's variable untouched");
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
