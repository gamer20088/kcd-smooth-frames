#include "game/far_shadows.h"

#include <windows.h>

#include <atomic>
#include <cstring>

#include "core/log.h"

namespace kc::far_shadows {

namespace {

constexpr int kAny = -1;
constexpr int kCascades = 5;
// ShadowMapFrustum
constexpr int kType = 0x0;     // int, 0 = a normal cascade; otherwise the engine's shadow cache fills it: never skip
constexpr int kLod = 0x1074;   // int
// SRenderingPassInfo
constexpr int kFrameId = 0x10;  // uint32
constexpr int kCamera = 0x18;   // CCamera*, whose first member is the 3x4 view matrix (columns: right, forward, up, position)

// CLightEntity::FillFrustumCastersList_SUN: (frame + table[lod].offset) % table[lod].period
constexpr short kSigTable[] = {0x41, 0x8b, 0x47, 0x10, 0x4c, 0x8d, 0x05, kAny, kAny, kAny, kAny, 0x41,
                               0x03, 0x44, 0xe8, 0x04, 0x33, 0xd2, 0x41, 0xf7, 0x34, 0xe8};
// cmp [cvars + e_ShadowsSparseGSMUpdate], 0
constexpr short kSigCvar[] = {0x41, 0x39, 0xbe, kAny, kAny, 0,    0,    0x0f, 0x84, kAny, kAny, kAny, kAny, 0x48, 0x8b,
                              0x0d, kAny, kAny, kAny, kAny, 0x48, 0x8b, 0x01, 0xff, 0x90, kAny, kAny, 0,    0,    0x41,
                              0x3b, 0xc5};
// call ShadowMapFrustum::ResetCasterLists(frustum, 1)
constexpr short kSigReset[] = {0x41, 0x8a, 0xd5, 0xe8, kAny, kAny, kAny, kAny, 0x48, 0x8b,
                               0x0e, 0x40, 0x38, 0xb9, 0xa3, 0,    0,    0};
// "caster list empty: this cascade may not be skipped"
constexpr short kSigEmpty[] = {0x48, 0x8b, 0x88, kAny, kAny, 0,    0,    0x48, 0x85, 0xc9, 0x0f, 0x84, kAny, kAny, kAny, kAny,
                               0x39, 0x79, 0x08, 0x0f, 0x84, kAny, kAny, kAny, kAny, 0x41, 0x8a, 0xcd, 0xe9};
// CLightEntity::ProcessFrustum: call InitShadowFrustum_SUN_Conserv
constexpr short kSigInit[] = {0xf3, 0x0f, 0x11, 0x5c, 0x24, 0x20, 0x0f, 0x28, 0xde, 0xe8,
                              kAny, kAny, kAny, kAny, 0x48, 0x8b, 0x07, 0x83, 0xc9, 0xff};

constexpr int kStock[2 * kCascades] = {1, 0, 1, 0, 2, 1, 2, 0, 2, 0};  // {period, offset} per cascade
constexpr unsigned kPeriod[kCascades] = {1, 1, 2, 8, 16};
constexpr unsigned kPhase[kCascades] = {0, 0, 1, 0, 2};
constexpr float kMove = 0.05f;     // redraw early: moved more than this part of the cascade's size ...
constexpr float kMinDot = 0.985f;  // ... or turned more than about 10 degrees
constexpr uint8_t kNop6[6] = {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00};

using InitFn = void (*)(void* self, void** frustum, int types, float box, float dist, int lod, void* pass);
using ResetFn = void (*)(void* frustum, uint8_t flag);

InitFn g_init;
ResetFn g_reset;
int* g_table;
uint8_t** g_cvars;
int g_cvar_offset, g_casters_offset;
uint8_t* g_empty_jump;
uint8_t g_empty_stock[6];
std::atomic<bool> g_want, g_available;
bool g_on;  // game thread
struct Last {
    void* frustum;
    unsigned frame;
    float pos[3], dir[3];
} g_last[kCascades];
unsigned g_far_frame = ~0u;  // the frame cascade 3 or 4 was last redrawn in
std::atomic<uint64_t> g_redraws[kCascades], g_skips[kCascades];

template <class T>
T read(const void* p, int offset) {
    T v;
    memcpy(&v, static_cast<const uint8_t*>(p) + offset, sizeof(T));
    return v;
}
uint8_t* rel32(uint8_t* at) { return at + 4 + read<int32_t>(at, 0); }

template <size_t N>
uint8_t* find(uint8_t* text, size_t size, const short (&sig)[N], const char* name) {
    uint8_t* hit = nullptr;
    int hits = 0;
    for (size_t i = 0; i + N <= size; ++i) {
        size_t j = 0;
        while (j < N && (sig[j] == kAny || text[i + j] == static_cast<uint8_t>(sig[j])))
            ++j;
        if (j == N && !hits++)
            hit = text + i;
    }
    if (hits == 1)
        return hit;
    logf("far shadows: %s found %d times, needs 1", name, hits);
    return nullptr;
}

bool write_code(uint8_t* at, const void* bytes, size_t n) {
    DWORD old, tmp;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old))
        return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &tmp);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

// A page within reach of a 32-bit call from `near_to`.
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

// The game thread, before a cascade is set up: this thread also runs the patched test, a moment later.
void apply_switch() {
    const bool want = g_want.load(std::memory_order_relaxed);
    if (want == g_on)
        return;
    if (!write_code(g_empty_jump, want ? kNop6 : g_empty_stock, 6)) {
        g_want = g_on;
        return;
    }
    memcpy(g_table, kStock, sizeof(kStock));
    memset(g_last, 0, sizeof(g_last));
    g_on = want;
    logf("far shadows: %s", want ? "redrawn every 8th and 16th frame" : "the game's own rhythm");
}

void hk_init(void* self, void** frustum, int types, float box, float dist, int lod, void* pass) {
    apply_switch();
    if (!g_on || lod < 2 || lod >= kCascades || !frustum || !*frustum || !pass)
        return g_init(self, frustum, types, box, dist, lod, pass);
    auto* fr = static_cast<uint8_t*>(*frustum);
    int* entry = g_table + lod * 2;
    Last& last = g_last[lod];
    const auto* cam = read<const float*>(pass, kCamera);
    if (read<int>(fr, kType) != 0 || !cam) {  // on a skipped frame the renderer would not merge the cached map
        entry[0] = 1, entry[1] = 0;
        last.frustum = nullptr;
        return g_init(self, frustum, types, box, dist, lod, pass);
    }
    const unsigned frame = read<unsigned>(pass, kFrameId), age = frame - last.frame, period = kPeriod[lod];
    const float pos[3] = {cam[3], cam[7], cam[11]}, dir[3] = {cam[1], cam[5], cam[9]};
    // Something to reuse: the same frustum was drawn before and the game's own sparse update is on.
    const bool reusable = *g_cvars && read<int>(*g_cvars, g_cvar_offset) && last.frustum == fr &&
                          read<void*>(fr, g_casters_offset) && read<int>(fr, kLod) == lod;
    bool redraw = !reusable || age >= period || (frame + kPhase[lod]) % period == 0;
    if (!redraw && age >= 2) {
        float moved2 = 0, dot = 0;
        for (int i = 0; i < 3; ++i) {
            moved2 += (pos[i] - last.pos[i]) * (pos[i] - last.pos[i]);
            dot += dir[i] * last.dir[i];
        }
        redraw = moved2 > kMove * kMove * box * box || dot < kMinDot;
    }
    // Never both far cascades in one frame, unless this one has waited far too long.
    if (reusable && redraw && lod >= 3 && g_far_frame == frame && age < 2 * period + 4)
        redraw = false;
    if (!redraw) {
        // The old map and projection stay. This makes the game's own test skip the gathering of casters, and the reset
        // (normally asked for by the call left out here) keeps the old caster list from being drawn again.
        entry[1] = frame & 1 ? 0 : 1;
        entry[0] = 2;
        g_skips[lod].fetch_add(1, std::memory_order_relaxed);
        return g_reset(fr, 1);
    }
    entry[0] = 1, entry[1] = 0;
    last.frustum = fr;
    last.frame = frame;
    memcpy(last.pos, pos, sizeof(pos));
    memcpy(last.dir, dir, sizeof(dir));
    if (lod >= 3)
        g_far_frame = frame;
    g_redraws[lod].fetch_add(1, std::memory_order_relaxed);
    g_init(self, frustum, types, box, dist, lod, pass);
}

}  // namespace

bool install(uint8_t* base) {
    if (!base || g_available)
        return g_available;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
    uint8_t* text = nullptr;
    size_t size = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        if (!memcmp(s[i].Name, ".text\0\0", 8))
            text = base + s[i].VirtualAddress, size = s[i].Misc.VirtualSize;
    if (!text)
        return false;
    uint8_t* table = find(text, size, kSigTable, "period table");
    uint8_t* cvar = find(text, size, kSigCvar, "sparse update setting");
    uint8_t* reset = find(text, size, kSigReset, "caster list reset");
    uint8_t* empty = find(text, size, kSigEmpty, "empty list test");
    uint8_t* init = find(text, size, kSigInit, "cascade setup");
    if (!table || !cvar || !reset || !empty || !init)
        return false;
    uint8_t* cvars = cvar - 3;  // mov r14, [rip + CVars*]
    while (cvars > cvar - 96 && !(cvars[0] == 0x4c && cvars[1] == 0x8b && cvars[2] == 0x35))
        --cvars;
    if (cvars <= cvar - 96) {
        logf("far shadows: the engine's settings pointer was not found");
        return false;
    }
    g_table = reinterpret_cast<int*>(rel32(table + 7));
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(g_table, &mbi, sizeof(mbi)) || !(mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) ||
        memcmp(g_table, kStock, sizeof(kStock))) {
        logf("far shadows: unexpected period table");
        return false;
    }
    g_cvars = reinterpret_cast<uint8_t**>(rel32(cvars + 3));
    g_cvar_offset = read<int>(cvar, 3);
    g_casters_offset = read<int>(empty, 3);
    g_empty_jump = empty + 19;
    memcpy(g_empty_stock, g_empty_jump, 6);
    g_reset = reinterpret_cast<ResetFn>(rel32(reset + 4));
    uint8_t* call = init + 9;
    g_init = reinterpret_cast<InitFn>(rel32(call + 1));

    uint8_t* stub = alloc_near(call);
    if (!stub)
        return false;
    const uint8_t jmp[6] = {0xff, 0x25, 0, 0, 0, 0};  // jmp [rip + 0]
    void* target = reinterpret_cast<void*>(&hk_init);
    memcpy(stub, jmp, 6);
    memcpy(stub + 6, &target, 8);
    DWORD old;
    const int64_t distance = stub - (call + 5);
    const auto rel = static_cast<int32_t>(distance);
    if (rel != distance || !VirtualProtect(stub, 0x1000, PAGE_EXECUTE_READ, &old) || !write_code(call + 1, &rel, 4)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    g_available = true;
    logf("far shadows: ready (WHGame.dll+0x%llx)", static_cast<unsigned long long>(call - base));
    return true;
}

bool available() { return g_available; }
void set_on(bool on) { g_want.store(on, std::memory_order_relaxed); }

Stats stats() {
    Stats s{};
    for (int i = 0; i < kCascades; ++i)
        s.redraws[i] = g_redraws[i], s.skips[i] = g_skips[i];
    return s;
}

}  // namespace kc::far_shadows
