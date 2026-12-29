// smooth_world.cpp and bounced_light.cpp without the game: the grass and water patches against the player's own
// WHGame.dll (mapped, none of its code runs), then the choice of the bounced light buffer. Argument: path of WHGame.dll.
#include "../src/game/bounced_light.cpp"
#include "../src/game/smooth_world.cpp"

#include <cstdarg>
#include <cstdio>
#include <map>
#include <string>
namespace kc {
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
namespace cvars {
std::map<std::string, int> vars{{"e_svoTI_LowSpecMode", 4}, {"e_svoTI_ResScaleBase", 2}};
int writes;
bool set_int(const char* n, int v) { vars[n] = v; ++writes; return true; }
int get_int(const char* n, int) { return vars[n]; }
int pending() { return 0; }
}  // namespace cvars
}  // namespace kc
static int g_fail;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, m); ++g_fail; } } while (0)
static uint8_t* target(uint8_t* jmp) { int32_t r; memcpy(&r, jmp + 1, 4); return jmp + 5 + r; }

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    auto* base = reinterpret_cast<uint8_t*>(LoadLibraryExW(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!base) { printf("cannot map\n"); return 2; }
    uint8_t* grass = base + STOCK_HOOK_RVA;
    CHECK(!memcmp(grass, HOOK_ORIG, HOOK_LEN), "stock grass code");
    kc::smooth_world::install(base, true, true);
    CHECK(kc::smooth_world::status().grass, "grass patched");
    CHECK(kc::smooth_world::status().water, "water hooked");
    CHECK(grass[0] == 0xE9, "grass jump");
    uint8_t* cave = target(grass);
    CHECK(!memcmp(cave + 7, CAVE + 7, CAVE_TAIL_OFF - 7) && !memcmp(cave, grass - SIG_PRE_LEN, 7), "grass code copied");
    CHECK(cave[CAVE_TAIL_OFF] == 0xE9 && target(cave + CAVE_TAIL_OFF) == grass + HOOK_LEN, "grass code returns behind the hook");
    uint8_t* water = base + 0x2086cfc;
    CHECK(water[0] == 0xE9, "water jump");
    uint8_t* stub = target(water);
    CHECK(stub[0] == 0xFF && stub[1] == 0x25, "water stub");
    CHECK(target(stub - 32 + 7) == water + 7, "water trampoline returns behind the hook");
    CHECK(!kc::smooth_world::patch_grass(base), "a second grass patch is refused");

    using kc::bounced_light::wanted;
    CHECK(wanted(4, 2, 2 / 3.0f) == 2 && wanted(6, 2, 2 / 3.0f) == 3 && wanted(2, 2, 2 / 3.0f) == 1, "Quality");
    CHECK(wanted(4, 2, 0.5f) == 1 && wanted(6, 2, 0.5f) == 2 && wanted(6, 2, 1 / 3.0f) == 1, "Performance and below");
    CHECK(wanted(1, 2, 0.5f) == -1 && wanted(0, 2, 0.5f) == -1 && wanted(4, 2, 1.0f) == -1 && wanted(4, 0, 0.5f) == -1, "left alone");
    for (int m = 0; m <= 8; ++m)
        for (int b = 0; b <= 4; ++b)
            for (float s : {0.33f, 0.5f, 0.58f, 0.667f, 1.0f}) {
                const int w = wanted(m, b, s);
                CHECK(w == -1 || (w >= 1 && w < m && w + b >= 3), "never 0, never coarser, never finer than 1/3");
            }
    auto& v = kc::cvars::vars["e_svoTI_LowSpecMode"];
    auto frames = [](float s) { for (int i = 0; i < 100; ++i) kc::bounced_light::on_present(s); };
    frames(1.0f);
    CHECK(v == 4 && kc::cvars::writes == 0, "no DLSS: nothing written");
    frames(0.667f);
    CHECK(v == 2 && kc::cvars::writes == 1, "Quality: written once");
    frames(0.5f);
    CHECK(v == 1, "Performance, from the game's value and not ours");
    v = 6;  // the game's options were applied
    frames(0.5f);
    CHECK(v == 2, "new preset");
    kc::bounced_light::set_on(false);
    frames(0.5f);
    CHECK(v == 6, "switched off: the game's value is back");
    kc::bounced_light::set_on(true);
    frames(0.5f);
    frames(1.0f);
    CHECK(v == 6, "DLAA: the game's value is back");
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
