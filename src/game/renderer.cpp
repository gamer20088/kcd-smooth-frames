#include "game/renderer.h"

#include <windows.h>

#include <MinHook.h>

#include <cmath>
#include <cstring>

#include "core/log.h"
#include "game/sun_samples.h"
#include "game/symbols.h"

namespace kc::game {

// CD3D9Renderer field offsets (WHGame 1.9.x).
constexpr uintptr_t kJitterClip = 0xF20;
constexpr uintptr_t kViewportScale = 0x6764;
constexpr uintptr_t kRenderWidth = 0xEA90;
constexpr uintptr_t kRenderHeight = 0xEA94;
constexpr uintptr_t kDownscaleReq = 0xEF2C;
constexpr uintptr_t kDownscaleCur = 0xEF34;
constexpr uintptr_t kDownscalePrev = 0xEF3C;
constexpr uintptr_t kViewportWidth = 0xEF4C;
constexpr uintptr_t kViewportHeight = 0xEF50;

// IRenderer::SetViewportDownscale(float, float) returns Vec2 through a hidden pointer (CryEngine's Vec2 is not POD).
using SetViewportDownscaleFn = Vec2*(__fastcall*)(void* self, Vec2* ret, float x, float y);

// SD3DPostEffectsUtils::DrawFullScreenTri / DrawFullScreenTriWPOS(int texWidth, int texHeight, float z,
// const RECT* srcRegion). Without a region the UVs are 0..2 (full texture); with one they are 2*region/size.
using DrawFullScreenTriFn = int64_t(__fastcall*)(int w, int h, float z, const RECT* src);
static DrawFullScreenTriFn o_draw_fullscreen_tri, o_draw_fullscreen_tri_wpos;
static uint64_t g_uv_fixes;

template <typename T>
static T field(uintptr_t base, uintptr_t offset) {
    T v;
    memcpy(&v, reinterpret_cast<const void*>(base + offset), sizeof(T));
    return v;
}

static Probe g_probe;
static float g_wanted_downscale = 1.0f, g_sent_downscale = 1.0f;
static bool g_scale_ready;

void set_downscale(float scale) { g_wanted_downscale = scale; }

Vec2 current_viewport_scale() {
    uintptr_t r = sym::addr(sym::Id::gRenDev);
    return r ? field<Vec2>(r, kViewportScale) : Vec2{1, 1};
}
static Snapshot g_snap;
static Vec2 g_history[kHistory];
static int g_history_count, g_history_next;
static uint32_t g_last_frame_index = ~0u;

Probe& probe() { return g_probe; }
const Snapshot& snapshot() { return g_snap; }

const Vec2* jitter_history(int* count) {
    static Vec2 ordered[kHistory];
    for (int i = 0; i < g_history_count; ++i)
        ordered[i] = g_history[(g_history_next - g_history_count + i + kHistory) % kHistory];
    *count = g_history_count;
    return ordered;
}


// The region that makes the UVs cover the downscaled sub-rect, or nullptr when no fix is needed.
static const RECT* scaled_region(int w, int h, const RECT* src, RECT* out) {
    uintptr_t r = sym::addr(sym::Id::gRenDev);
    if (src || !g_probe.fix_fullscreen_uv || !r || w <= 0 || h <= 0)
        return src;
    Vec2 s = field<Vec2>(r, kViewportScale);
    if (!(s.x < 0.999f || s.y < 0.999f) || s.x <= 0 || s.y <= 0)
        return src;
    *out = RECT{0, 0, lroundf(w * s.x), lroundf(h * s.y)};
    ++g_uv_fixes;
    return out;
}

static thread_local bool t_scaled_tri, t_redo, t_engine_region;

Vec2 current_downscale() {
    uintptr_t r = sym::addr(sym::Id::gRenDev);
    return r ? field<Vec2>(r, kDownscaleCur) : Vec2{1, 1};
}

Vec2 native_size() {
    uintptr_t r = sym::addr(sym::Id::gRenDev);
    return r ? Vec2{float(field<int>(r, kRenderWidth)), float(field<int>(r, kRenderHeight))} : Vec2{0, 0};
}

bool inside_scaled_fullscreen_tri() { return t_scaled_tri; }
bool inside_engine_region_tri() { return t_engine_region; }
void redo_fullscreen_tri_unscaled() { t_redo = true; }

template <typename Fn>
static int64_t draw_tri(Fn original, int w, int h, float z, const RECT* src) {
    RECT rc;
    const RECT* region = scaled_region(w, h, src, &rc);
    if (region != &rc) {
        Vec2 d = current_downscale();
        t_engine_region = src && (d.x < 0.999f || d.y < 0.999f);
        int64_t r = original(w, h, z, src);
        t_engine_region = false;
        return r;
    }
    t_scaled_tri = true;
    t_redo = false;
    int64_t r = original(w, h, z, region);
    t_scaled_tri = false;
    if (t_redo) {
        t_redo = false;
        r = original(w, h, z, src);
    }
    return r;
}

static int64_t __fastcall hk_draw_fullscreen_tri(int w, int h, float z, const RECT* src) {
    return draw_tri(o_draw_fullscreen_tri, w, h, z, src);
}

static int64_t __fastcall hk_draw_fullscreen_tri_wpos(int w, int h, float z, const RECT* src) {
    return draw_tri(o_draw_fullscreen_tri_wpos, w, h, z, src);
}

// CSunShafts::IsVisible(this): with r_sunshafts > 1 it keeps the shafts only while the sun occlusion query's visible
// samples (this+28, from an earlier frame) exceed 1% of the full-size scene target. The query is a full-screen
// triangle, which our region fix draws into the sub-rect: s^2 fewer samples, so below scale 1 the shafts (the warm
// sunlight through foliage) vanished. Scale the count back to full-target terms before the test.
constexpr uintptr_t kSunShaftsVisSamples = 28;
using SunShaftsIsVisibleFn = bool(__fastcall*)(void* self);
static SunShaftsIsVisibleFn o_sun_shafts_is_visible;

static bool __fastcall hk_sun_shafts_is_visible(void* self) {
    uintptr_t r = sym::addr(sym::Id::gRenDev);
    if (r && g_probe.fix_fullscreen_uv) {
        Vec2 s = field<Vec2>(r, kViewportScale);
        float area = s.x * s.y;
        if (area > 0.01f && area < 0.999f)
            return with_full_target_samples(
                reinterpret_cast<int*>(reinterpret_cast<uintptr_t>(self) + kSunShaftsVisSamples), area,
                [self] { return o_sun_shafts_is_visible(self); });
    }
    return o_sun_shafts_is_visible(self);
}

static bool hook(sym::Id id, const char* name, void* detour, void** original) {
    void* target = reinterpret_cast<void*>(sym::addr(id));
    if (!target) {
        logf("game: %s not resolved, not hooked", name);
        return false;
    }
    MH_STATUS c = MH_CreateHook(target, detour, original);
    MH_STATUS e = c == MH_OK ? MH_EnableHook(target) : c;
    logf("game: %s hook %s, enable %s", name, MH_StatusToString(c), MH_StatusToString(e));
    return c == MH_OK && e == MH_OK;
}

void install_hooks() {
    if (!sym::status().known_build || !sym::addr(sym::Id::CD3D9Renderer__SetViewportDownscale))
        return;
    const bool tri = hook(sym::Id::SD3DPostEffectsUtils__DrawFullScreenTri, "DrawFullScreenTri",
         reinterpret_cast<void*>(&hk_draw_fullscreen_tri), reinterpret_cast<void**>(&o_draw_fullscreen_tri));
    const bool wpos = hook(sym::Id::SD3DPostEffectsUtils__DrawFullScreenTriWPOS, "DrawFullScreenTriWPOS",
         reinterpret_cast<void*>(&hk_draw_fullscreen_tri_wpos), reinterpret_cast<void**>(&o_draw_fullscreen_tri_wpos));
    hook(sym::Id::CSunShafts__IsVisible, "CSunShafts::IsVisible", reinterpret_cast<void*>(&hk_sun_shafts_is_visible),
         reinterpret_cast<void**>(&o_sun_shafts_is_visible));
    g_scale_ready = tri && wpos;
}

uint64_t fullscreen_uv_fixes() { return g_uv_fixes; }

bool ready() { return g_scale_ready && sym::addr(sym::Id::gRenDev); }

void on_present() {
    uintptr_t r = sym::addr(sym::Id::gRenDev);
    if (!r)
        return;

    // The request is sticky in the engine: always send the wanted factor when it differs from the last request.
    float want = g_probe.force_downscale ? g_probe.downscale : g_wanted_downscale;
    Vec2 req = field<Vec2>(r, kDownscaleReq);
    if (fabsf(want - g_sent_downscale) > 1e-4f || (want < 1.0f && req.x >= 0.999f)) {
        if (auto fn = reinterpret_cast<SetViewportDownscaleFn>(sym::addr(sym::Id::CD3D9Renderer__SetViewportDownscale))) {
            Vec2 got;
            fn(reinterpret_cast<void*>(r), &got, want, want);
            if (fabsf(want - g_sent_downscale) > 1e-4f)
                logf("game: SetViewportDownscale(%.3f) -> (%.3f, %.3f)", want, got.x, got.y);
        }
        g_sent_downscale = want;
    }
    if (g_probe.force_pattern >= 0)
        if (int* p = sym::ptr<int>(sym::Id::CV_r_AntialiasingTAAPattern))
            *p = g_probe.force_pattern;

    Snapshot s;
    s.valid = true;
    s.render_width = field<int>(r, kRenderWidth);
    s.render_height = field<int>(r, kRenderHeight);
    s.viewport_width = field<int>(r, kViewportWidth);
    s.viewport_height = field<int>(r, kViewportHeight);
    s.downscale_req = field<Vec2>(r, kDownscaleReq);
    s.downscale_cur = field<Vec2>(r, kDownscaleCur);
    s.downscale_prev = field<Vec2>(r, kDownscalePrev);
    s.viewport_scale = field<Vec2>(r, kViewportScale);
    s.jitter_clip = field<Vec2>(r, kJitterClip);
    // Inverse of RT_RenderScene: clip = 2 * px / width / scale.
    s.jitter_px.x = s.jitter_clip.x * s.render_width * s.downscale_cur.x * 0.5f;
    s.jitter_px.y = s.jitter_clip.y * s.render_height * s.downscale_cur.y * 0.5f;
    if (int* p = sym::ptr<int>(sym::Id::CV_r_AntialiasingMode))
        s.aa_mode = *p;
    if (int* p = sym::ptr<int>(sym::Id::g_AntialiasingModeActive))
        s.aa_mode_active = *p;
    if (int* p = sym::ptr<int>(sym::Id::CV_r_AntialiasingTAAPattern))
        s.taa_pattern = *p;
    if (uint32_t* p = sym::ptr<uint32_t>(sym::Id::g_TAAFrameIndex))
        s.frame_index = *p;
    g_snap = s;

    if (s.frame_index != g_last_frame_index) {
        g_last_frame_index = s.frame_index;
        g_history[g_history_next] = s.jitter_px;
        g_history_next = (g_history_next + 1) % kHistory;
        if (g_history_count < kHistory)
            ++g_history_count;
    }
}

}  // namespace kc::game
