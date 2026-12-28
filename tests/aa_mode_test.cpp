// The engine anti-aliasing mode DLSS needs underneath, for every mode the game can be set to (game/aa_mode.h).
//   cl /std:c++20 /EHsc /I..\..\src ..\..\tests\aa_mode_test.cpp ..\..\src\game\aa_mode.cpp
#include <cstdio>
#include <cstring>

#include "core/log.h"
#include "game/aa_mode.h"
#include "game/cvars.h"
#include "game/symbols.h"

static int g_mode, g_asked = -1;
namespace kc {
void logf(const char*, ...) {}
namespace sym { uintptr_t addr(Id) { return reinterpret_cast<uintptr_t>(&g_mode); } }
namespace cvars { bool set_int(const char* n, int v) { if (!strcmp(n, "r_AntialiasingMode")) g_asked = v; return true; } }
}

int main() {
    using namespace kc;
    int fail = 0;
    auto check = [&](bool ok, const char* what, int m) {
        if (!ok) { ++fail; printf("FAIL %s (%s)\n", what, aa::name(m)); }
    };
    // Selected, not initialised yet: must still switch. Known unavailable or not selected: must not.
    check(aa::needs_2tx(true, false, false), "first start", 0);
    check(aa::needs_2tx(true, true, true), "running", 0);
    check(!aa::needs_2tx(true, true, false), "unavailable", 0);
    check(!aa::needs_2tx(false, false, false) && !aa::needs_2tx(false, true, true), "not selected", 0);
    for (int m = 0; m < aa::kNativeCount; ++m) {
        g_mode = m;
        g_asked = -1;
        aa::update(true, -1);  // the game (its profile or options menu) is on mode m
        check(m == aa::Smaa2tx ? g_asked == -1 : g_asked == aa::Smaa2tx, "DLSS asks for SMAA 2TX", m);
        g_mode = aa::Smaa2tx;  // the engine took it
        check(aa::update(true, -1) == -1, "own change not mistaken for the player's", m);
        g_asked = -1;
        aa::update(false, m);  // back to Game AA
        check(m == aa::Smaa2tx ? g_asked == -1 : g_asked == m, "Game AA restores the choice", m);
        g_mode = m;
        aa::update(false, m);
        check(aa::temporal(m) == (m == aa::Smaa2tx), "temporal", m);
    }
    printf("%s\n", fail ? "FAILED" : "aa_mode ok");
    return fail;
}
