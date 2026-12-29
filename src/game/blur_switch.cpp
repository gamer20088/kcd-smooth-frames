#include "game/blur_switch.h"

#include <windows.h>

#include <cstring>

#include "core/log.h"

namespace kc::blur_switch {

namespace {
constexpr uint32_t kVariable = 0x3786EC8;  // r_MotionBlur
// cmp dword ptr [rip+x], reg: address of the instruction, opcode bytes before the displacement.
struct Site {
    uint32_t at;
    uint8_t length;
    uint8_t opcode[3];
};
constexpr Site kSites[] = {{0x29CAEA, 3, {0x44, 0x39, 0x3D}}, {0x34A4EF, 2, {0x39, 0x1D}}, {0x34A93A, 2, {0x39, 0x1D}}};
volatile LONG* g_value;

uint8_t* alloc_near(uint8_t* near_to) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t step = si.dwAllocationGranularity, base = reinterpret_cast<uintptr_t>(near_to) & ~(step - 1);
    for (uintptr_t d = step; d < 0x70000000; d += step)
        for (const uintptr_t p : {base > d ? base - d : 0, base + d})
            if (p)
                if (void* r = VirtualAlloc(reinterpret_cast<void*>(p), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
                    return static_cast<uint8_t*>(r);
    return nullptr;
}
}  // namespace

bool available() { return g_value != nullptr; }

void set(int value) {
    if (g_value && *g_value != value)
        InterlockedExchange(g_value, value);
}

bool install(uint8_t* whgame) {
    if (!whgame || g_value)
        return g_value != nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(whgame);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(whgame + dos->e_lfanew);
    bool same = nt->OptionalHeader.SizeOfImage > kVariable + 4;
    for (const Site& s : kSites) {
        int32_t rel = 0;
        if (same)
            memcpy(&rel, whgame + s.at + s.length, 4);
        same = same && memcmp(whgame + s.at, s.opcode, s.length) == 0 && s.at + s.length + 4 + rel == kVariable;
    }
    if (!same) {
        logf("motion blur switch: game code differs, using the game's variable");
        return false;
    }
    uint8_t* page = alloc_near(whgame + kSites[0].at);
    if (!page)
        return false;
    int32_t rel[3];
    for (int i = 0; i < 3; ++i) {
        const int64_t d = page - (whgame + kSites[i].at + kSites[i].length + 4);
        rel[i] = static_cast<int32_t>(d);
        if (rel[i] != d) {
            VirtualFree(page, 0, MEM_RELEASE);
            return false;
        }
    }
    memcpy(page, whgame + kVariable, 4);
    DWORD old[3];
    int open = 0;
    while (open < 3 && VirtualProtect(whgame + kSites[open].at, 8, PAGE_EXECUTE_READWRITE, &old[open]))
        ++open;
    if (open == 3)
        for (int i = 0; i < 3; ++i)
            memcpy(whgame + kSites[i].at + kSites[i].length, &rel[i], 4);
    for (int i = open - 1; i >= 0; --i) {
        DWORD ignored;
        VirtualProtect(whgame + kSites[i].at, 8, old[i], &ignored);
    }
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    if (open != 3) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    g_value = reinterpret_cast<volatile LONG*>(page);
    logf("motion blur switch: installed, the game's own option stays untouched");
    return true;
}

}  // namespace kc::blur_switch
