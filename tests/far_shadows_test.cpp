// far_shadows.cpp against the player's own WHGame.dll, mapped without running any of its code: the signatures match
// once each, the hook lands on the call, then the decisions are run with a stand-in game. Argument: path of WHGame.dll.
#include "../src/game/far_shadows.cpp"

#include <cstdarg>
#include <cstdio>
#include <vector>
namespace kc {
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
}  // namespace kc
using namespace kc::far_shadows;
static int g_fail, g_inits, g_resets;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, m); ++g_fail; } } while (0)
static void fake_init(void*, void**, int types, float box, float dist, int lod, void*) {
    ++g_inits;
    CHECK(types == 7 && box == 100.f * float(lod) && dist == 5.f, "arguments passed through");
}
static void fake_reset(void*, uint8_t f) { ++g_resets; CHECK(f == 1, "reset flag"); }
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    auto* base = reinterpret_cast<uint8_t*>(LoadLibraryExW(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!base) { printf("cannot map\n"); return 2; }
    CHECK(install(base), "install");
    if (g_fail) return 1;
    uint8_t* call = find(base + 0x1000, 0x2f00000, kSigInit, "again") + 9;
    uint8_t* stub = rel32(call + 1);
    CHECK(stub[0] == 0xff && stub[1] == 0x25 && read<void*>(stub, 6) == reinterpret_cast<void*>(&hk_init), "call reaches the hook");
    printf("  table +0x%llx, casters +0x%x, setting +0x%x, reset +0x%llx, original +0x%llx\n", (long long)((uint8_t*)g_table - base),
           g_casters_offset, g_cvar_offset, (long long)((uint8_t*)g_reset - base), (long long)((uint8_t*)g_init - base));
    g_init = fake_init, g_reset = fake_reset;
    std::vector<uint8_t> cv(size_t(g_cvar_offset) + 8);
    uint8_t* cvp = cv.data();
    g_cvars = &cvp;
    *reinterpret_cast<int*>(cvp + g_cvar_offset) = 1;
    static uint8_t fr[5][0x1100], pass[0x40];
    float cam[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    for (int l = 0; l < 5; ++l) {
        *reinterpret_cast<int*>(fr[l] + kLod) = l;
        *reinterpret_cast<void**>(fr[l] + g_casters_offset) = fr[l];
    }
    *reinterpret_cast<const float**>(pass + kCamera) = cam;
    unsigned frame = 1000;
    bool drawn[5];
    auto step = [&] {
        *reinterpret_cast<unsigned*>(pass + kFrameId) = ++frame;
        for (int l = 0; l < 5; ++l) {
            void* f = fr[l];
            const int b = g_inits, r = g_resets;
            hk_init(nullptr, &f, 7, 100.f * float(l), 5.f, l, pass);
            drawn[l] = g_inits != b;
            CHECK((g_resets != r) == !drawn[l], "a skip empties the list, a redraw does not");
            if (g_on && l >= 2)  // the game's own test afterwards must agree with the decision
                CHECK(((frame + unsigned(g_table[l * 2 + 1])) % unsigned(g_table[l * 2]) == 0) == drawn[l], "table agrees");
        }
    };
    for (int i = 0; i < 50; ++i) step();
    CHECK(g_inits == 250 && !g_resets && !memcmp(g_table, kStock, sizeof kStock), "off: the game's own behaviour");
    CHECK(!memcmp(g_empty_jump, g_empty_stock, 6), "off: test untouched");
    set_on(true);
    int n[5] = {};
    step();
    CHECK(drawn[2] && drawn[3] && drawn[4], "first frame draws everything");
    CHECK(!memcmp(g_empty_jump, kNop6, 6), "on: test removed");
    for (int i = 0; i < 40; ++i) step();
    for (int i = 0; i < 1600; ++i) {
        step();
        CHECK(!(drawn[3] && drawn[4]), "never both far cascades");
        for (int l = 0; l < 5; ++l) n[l] += drawn[l];
    }
    printf("  still camera, 1600 frames, redraws: %d %d %d %d %d\n", n[0], n[1], n[2], n[3], n[4]);
    CHECK(n[0] == 1600 && n[1] == 1600 && n[2] == 800, "near cascades unchanged");
    CHECK(n[3] >= 200 && n[3] <= 230 && n[4] >= 100 && n[4] <= 120, "far cascades every 8th and 16th");
    int gap = 0, worst = 0;  // a fast turn: nothing stays stale for long
    for (int i = 0; i < 400; ++i) {
        const float a = float(i) * 0.1f;
        cam[1] = sinf(a), cam[5] = cosf(a);
        step();
        gap = drawn[4] ? 0 : gap + 1;
        worst = gap > worst ? gap : worst;
    }
    printf("  turning 6 degrees a frame: cascade 4 at most %d frames old\n", worst);
    CHECK(worst <= 5, "turning redraws early");
    *reinterpret_cast<int*>(fr[3]) = 1;
    for (int i = 0; i < 20; ++i) { step(); CHECK(drawn[3], "a cached cascade is never skipped"); }
    *reinterpret_cast<int*>(fr[3]) = 0;
    *reinterpret_cast<int*>(cvp + g_cvar_offset) = 0;
    for (int i = 0; i < 20; ++i) { step(); CHECK(drawn[2] && drawn[3] && drawn[4], "sparse update off: always drawn"); }
    *reinterpret_cast<int*>(cvp + g_cvar_offset) = 1;
    set_on(false);
    step();
    CHECK(!memcmp(g_table, kStock, sizeof kStock) && !memcmp(g_empty_jump, g_empty_stock, 6), "off again: everything put back");
    printf(g_fail ? "far_shadows: %d FAILED\n" : "far_shadows: all checks passed\n", g_fail);
    return g_fail != 0;
}
