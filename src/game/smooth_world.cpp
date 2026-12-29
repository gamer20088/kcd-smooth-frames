#include "game/smooth_world.h"

#include <windows.h>

#include <cstring>

#include "../third_party/kcd1-dlss/grass_sig.h"
#include "core/log.h"

extern "C" {
#include "../third_party/kcd1-dlss/water/water.h"

void water_log(const char* line) { kc::logf("smooth water: %s", line); }

// Render thread, about 20 calls a frame. VirtualQuery walks the whole region it is asked about, which takes a while on
// the game's big heaps, so a page seen readable stays so for a short time.
int water_readable(const void* p, SIZE_T n) {
    static thread_local struct { uintptr_t page; DWORD at; } seen[64];
    const auto* at = static_cast<const BYTE*>(p);
    const BYTE* end = at + n;
    if (!at || end < at)
        return 0;
    const uintptr_t page = reinterpret_cast<uintptr_t>(at) >> 12;
    const bool one_page = n && (reinterpret_cast<uintptr_t>(end) - 1) >> 12 == page;
    const DWORD now = GetTickCount();
    auto& s = seen[page & 63];
    if (one_page && s.page == page && now - s.at < 500)
        return 1;
    while (at < end) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(at, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            return 0;
        at = static_cast<const BYTE*>(mbi.BaseAddress) + mbi.RegionSize;
    }
    if (one_page)
        s = {page, now};
    return 1;
}
}

namespace kc::smooth_world {

namespace {

Status g_status;

uint8_t* alloc_near(const uint8_t* near_to) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t step = si.dwAllocationGranularity, base = reinterpret_cast<uintptr_t>(near_to) & ~(step - 1);
    for (uintptr_t d = step; d < 0x70000000u; d += step)
        for (const uintptr_t p : {base - d, base + d})
            if (void* r = VirtualAlloc(reinterpret_cast<void*>(p), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))
                return static_cast<uint8_t*>(r);
    return nullptr;
}

bool patch_grass(uint8_t* base) {
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    uint8_t* hit = nullptr;
    int hits = 0;
    constexpr size_t kTotal = SIG_PRE_LEN + HOOK_LEN + SIG_POST_LEN;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (memcmp(s[i].Name, ".text\0\0", 8) || s[i].Misc.VirtualSize < kTotal)
            continue;
        uint8_t* text = base + s[i].VirtualAddress;
        for (uint8_t *p = text, *end = text + s[i].Misc.VirtualSize - kTotal; p <= end; ++p) {
            size_t k = 0;
            while (k < SIG_PRE_LEN && (!SIG_PRE_MASK[k] || p[k] == SIG_PRE[k]))
                ++k;
            if (k == SIG_PRE_LEN && !hits++)
                hit = p;
        }
    }
    if (hits != 1) {
        logf("smooth grass: code found %d times, needs 1: grass unchanged", hits);
        return false;
    }
    uint8_t* hook = hit + SIG_PRE_LEN;
    if (memcmp(hook + HOOK_LEN, SIG_POST, SIG_POST_LEN) || memcmp(hook, HOOK_ORIG, HOOK_LEN)) {
        logf("smooth grass: %s: grass unchanged", hook[0] == 0xE9 ? "already changed by another mod" : "code differs");
        return false;
    }
    uint8_t* code = alloc_near(hook);
    if (!code) {
        logf("smooth grass: no memory near WHGame.dll");
        return false;
    }
    memcpy(code, CAVE, CAVE_LEN);
    memcpy(code, hit, 7);  // mov rax, [rbp + root index]: the instruction at the start of the pattern, with its stack slot
    const auto back = static_cast<int32_t>((hook + HOOK_LEN) - (code + CAVE_TAIL_OFF + 5));
    memcpy(code + CAVE_TAIL_OFF + 1, &back, 4);
    uint8_t jmp[HOOK_LEN] = {0xE9, 0, 0, 0, 0, 0x0F, 0x1F, 0x44, 0x00, 0x00};
    const auto there = static_cast<int32_t>(code - (hook + 5));
    memcpy(jmp + 1, &there, 4);
    DWORD old, tmp;
    if (!VirtualProtect(code, 0x1000, PAGE_EXECUTE_READ, &old) ||
        !VirtualProtect(hook, HOOK_LEN, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(code, 0, MEM_RELEASE);
        logf("smooth grass: cannot write the code");
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), code, CAVE_LEN);
    memcpy(hook, jmp, HOOK_LEN);
    VirtualProtect(hook, HOOK_LEN, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), hook, HOOK_LEN);
    logf("smooth grass: on (WHGame.dll+0x%llx)", static_cast<unsigned long long>(hook - base));
    return true;
}

}  // namespace

void install(uint8_t* whgame, bool grass, bool water) {
    if (!whgame)
        return;
    if (grass)
        g_status.grass = patch_grass(whgame);
    if (water)
        g_status.water = water_claim() && water_start(whgame);
}

const Status& status() { return g_status; }

}  // namespace kc::smooth_world
