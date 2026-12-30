#include "renderer/camera_motion.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "core/log.h"
#include "game/symbols.h"

namespace kc::camera_motion {

namespace {

// The view and unjittered projection of the frame (builds.h), as CPostAA::Render reads them for mReprojection.
constexpr int kHitsNeeded = 5, kMissesAllowed = 60;

Status g_status;
uint64_t g_frame, g_last_draw;
bool g_have_prev;
float g_prev_view[16], g_prev_proj[16];
float g_near;
Step g_step;
double g_dt[3];
std::chrono::steady_clock::time_point g_drawn_at;
ID3D11Buffer* g_buffer;
ID3D11Buffer* g_staging;
bool g_failed;

struct Pending {
    bool active = false, row_major = false;
    float ours[16], near_z = 0;
    UINT w = 0, h = 0;
} g_pending;
int g_hits, g_misses;

using M4 = double[16];

void mul(M4 r, const M4 a, const M4 b) {
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            double s = 0;
            for (int k = 0; k < 4; ++k)
                s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
}

// Gauss-Jordan with partial pivoting.
bool inverse(M4 out, const M4 in) {
    double a[4][8];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            a[i][j] = in[i * 4 + j];
            a[i][j + 4] = i == j;
        }
    for (int c = 0; c < 4; ++c) {
        int p = c;
        for (int i = c + 1; i < 4; ++i)
            if (std::fabs(a[i][c]) > std::fabs(a[p][c]))
                p = i;
        if (!(std::fabs(a[p][c]) > 1e-15))
            return false;
        for (int j = 0; j < 8; ++j)
            std::swap(a[c][j], a[p][j]);
        const double d = a[c][c];
        for (int j = 0; j < 8; ++j)
            a[c][j] /= d;
        for (int i = 0; i < 4; ++i) {
            const double f = i == c ? 0.0 : a[i][c];
            for (int j = 0; f != 0.0 && j < 8; ++j)
                a[i][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out[i * 4 + j] = a[i][j + 4];
    return true;
}

bool perspective(const float* p) {
    for (int i = 0; i < 16; ++i)
        if (!std::isfinite(p[i]))
            return false;
    return p[0] != 0 && p[5] != 0 && p[14] != 0 && p[15] == 0 && std::fabs(std::fabs(p[11]) - 1.0f) < 1e-3f;
}

// Motion in pixels at (u, v) for the given depth.
bool motion(const float* m, bool row_major, float u, float v, float z, float w, float h, float* x, float* y) {
    const double q[4] = {u, v, z, 1};
    double o[4] = {};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            o[row_major ? j : i] += q[row_major ? i : j] * m[i * 4 + j];
    if (std::fabs(o[3]) < 1e-9)
        return false;
    *x = static_cast<float>((o[0] / o[3] - u) * w);
    *y = static_cast<float>((o[1] / o[3] - v) * h);
    return std::isfinite(*x) && std::isfinite(*y);
}

// 1 = agrees, 0 = the camera (almost) rests or jumped: says nothing, -1 = differs.
int compare(const float* engine, const Pending& p) {
    const float fw = static_cast<float>(p.w), fh = static_cast<float>(p.h);
    float most = 0;
    bool same = true;
    for (float dist : {1000.0f, 10.0f})
        for (float u : {0.1f, 0.5f, 0.9f})
            for (float v : {0.1f, 0.5f, 0.9f}) {
                float ex, ey, ox, oy;
                const float z = p.near_z / dist;
                if (!motion(engine, p.row_major, u, v, z, fw, fh, &ex, &ey) || !motion(p.ours, true, u, v, z, fw, fh, &ox, &oy))
                    return 0;
                const float len = std::hypot(ex, ey), diff = std::hypot(ex - ox, ey - oy);
                most = std::max(most, len);
                // Far away the engine's error is tiny; at 10 m it is part of what this replaces.
                same = same && (dist > 100 ? diff <= 0.5f + 0.04f * len : diff <= 2.5f + 0.1f * len);
            }
    if (most < 3.0f || most > 0.2f * fw)
        return 0;
    return same ? 1 : -1;
}

void check_engine(ID3D11DeviceContext* ctx, ID3D11Buffer* engine, UINT offset, bool row_major, const float* ours, UINT w, UINT h) {
    if (g_pending.active) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(g_staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m)))
            return;
        float e[16];
        memcpy(e, m.pData, sizeof(e));
        ctx->Unmap(g_staging, 0);
        g_pending.active = false;
        const int r = compare(e, g_pending);
        g_hits += r > 0;
        g_misses += r < 0;
        if (g_hits >= kHitsNeeded && g_hits > g_misses) {
            g_status.verified = true;
            logf("camera motion: precise matrix agrees with the game's (%d of %d moving frames), in use", g_hits, g_hits + g_misses);
            return;
        }
        if (g_misses >= kMissesAllowed) {
            g_status.rejected = true;
            logf("camera motion: precise matrix does not agree with the game's (%d of %d), the game's stays", g_misses, g_hits + g_misses);
            return;
        }
    }
    D3D11_BUFFER_DESC d;
    engine->GetDesc(&d);
    if (offset + 64 > d.ByteWidth)
        return;
    const D3D11_BOX box = {offset, 0, 0, offset + 64, 1, 1};
    ctx->CopySubresourceRegion(g_staging, 0, 0, 0, 0, engine, 0, &box);
    g_pending.active = true;
    g_pending.row_major = row_major;
    g_pending.near_z = g_near;
    g_pending.w = w;
    g_pending.h = h;
    memcpy(g_pending.ours, ours, sizeof(g_pending.ours));
}

bool make_buffers(ID3D11DeviceContext* ctx) {
    if (g_buffer && g_staging)
        return true;
    if (g_failed)
        return false;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = 64;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D3D11_BUFFER_DESC s{};
    s.ByteWidth = 64;
    s.Usage = D3D11_USAGE_STAGING;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    g_failed = FAILED(dev->CreateBuffer(&d, nullptr, &g_buffer)) || FAILED(dev->CreateBuffer(&s, nullptr, &g_staging));
    dev->Release();
    return !g_failed;
}

}  // namespace

bool build(const float* view, const float* proj, const float* prev_view, const float* prev_proj, float* out) {
    if (!memcmp(view, prev_view, 64) && !memcmp(proj, prev_proj, 64)) {
        for (int i = 0; i < 16; ++i)
            out[i] = i % 5 == 0 ? 1.0f : 0.0f;
        return true;
    }
    static const M4 kUvToNdc = {2, 0, 0, 0, 0, -2, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1};
    static const M4 kNdcToUv = {0.5, 0, 0, 0, 0, -0.5, 0, 0, 0, 0, 1, 0, 0.5, 0.5, 0, 1};
    M4 v, p, vp, inv, pvp, a, b, m;
    std::copy(view, view + 16, v);
    std::copy(proj, proj + 16, p);
    mul(vp, v, p);
    std::copy(prev_view, prev_view + 16, v);
    std::copy(prev_proj, prev_proj + 16, p);
    mul(pvp, v, p);
    if (!inverse(inv, vp))
        return false;
    mul(a, kUvToNdc, inv);
    mul(b, a, pvp);
    mul(m, b, kNdcToUv);
    for (int i = 0; i < 16; ++i) {
        out[i] = static_cast<float>(m[i]);
        if (!std::isfinite(out[i]))
            return false;
    }
    return true;
}

void on_present() { ++g_frame; }
float near_z() { return g_near; }
const Status& status() { return g_status; }
Step step() { return g_step; }

Step classify(double moved, double seconds, double turned, double zoom) {
    constexpr double kInPlace = 0.3, kSpeed = 40.0, kLeast = 0.5;  // m, m/s (a gallop is about 15), m
    if (!std::isfinite(moved))
        return Step::Unknown;
    if (moved < kInPlace)
        return Step::InPlace;
    if (moved > kLeast && (turned > 30.0 || zoom > 1.15 || zoom < 0.87))
        return Step::Jumped;
    return moved > std::max(kLeast, kSpeed * std::min(seconds, 0.1)) ? Step::Jumped : Step::Moves;
}

void position(const float* v, double out[3]) {
    for (int i = 0; i < 3; ++i)
        out[i] = -(double(v[12]) * v[i * 4] + double(v[13]) * v[i * 4 + 1] + double(v[14]) * v[i * 4 + 2]);
}

ID3D11Buffer* matrix(ID3D11DeviceContext* ctx, ID3D11Buffer* engine, UINT offset, bool row_major, UINT w, UINT h) {
    const sym::Status& s = sym::status();
    g_near = 0;
    g_step = Step::Unknown;
    const auto now = std::chrono::steady_clock::now();
    g_dt[g_frame % 3] = std::chrono::duration<double>(now - g_drawn_at).count();
    g_drawn_at = now;
    if (!s.known_build || !s.module_base)
        return nullptr;
    float view[16], proj[16];
    memcpy(view, reinterpret_cast<const void*>(s.module_base + s.build->view), 64);
    memcpy(proj, reinterpret_cast<const void*>(s.module_base + s.build->projection), 64);
    bool ok = perspective(proj);
    for (float f : view)
        ok = ok && std::isfinite(f);
    if (!ok) {
        g_have_prev = false;
        return nullptr;
    }
    const float n = std::fabs(proj[14]);
    g_near = n > 0.001f && n < 10.0f ? n : 0.0f;
    // A frame without a 3D scene in between: the engine's idea of "previous" may differ from ours.
    const bool consecutive = g_have_prev && g_frame - g_last_draw == 1;
    const bool rests = consecutive && !memcmp(view, g_prev_view, 64) && !memcmp(proj, g_prev_proj, 64);
    if (consecutive && g_status.verified) {
        double a[3], b[3];
        position(view, a);
        position(g_prev_view, b);
        const double ahead = double(view[2]) * g_prev_view[2] + double(view[6]) * g_prev_view[6] + double(view[10]) * g_prev_view[10];
        g_step = classify(std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]), std::max({g_dt[0], g_dt[1], g_dt[2]}),
                          std::acos(std::clamp(ahead, -1.0, 1.0)) * 57.2958, proj[5] / g_prev_proj[5]);
    }
    float m[16];
    ok = consecutive && !g_status.rejected && build(view, proj, g_prev_view, g_prev_proj, m);
    memcpy(g_prev_view, view, 64);
    memcpy(g_prev_proj, proj, 64);
    g_have_prev = true;
    g_last_draw = g_frame;
    if (!ok || !make_buffers(ctx))
        return nullptr;
    if (!g_status.verified) {
        if (g_near > 0)
            check_engine(ctx, engine, offset, row_major, m, w, h);
        return nullptr;
    }
    D3D11_MAPPED_SUBRESOURCE map;
    if (FAILED(ctx->Map(g_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return nullptr;
    memcpy(map.pData, m, 64);
    ctx->Unmap(g_buffer, 0);
    ++g_status.used;
    g_status.at_rest += rests;
    return g_buffer;
}

}  // namespace kc::camera_motion
