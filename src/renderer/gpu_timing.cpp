#include "renderer/gpu_timing.h"

#include <windows.h>

#include "core/log.h"

namespace kc::gpu_timing {

namespace {

constexpr int kRing = 5;      // frames in flight before a result is read
constexpr int kFillQ = 512;  // timestamps per frame for fills (256 fills; ~50-80 seen at DLSS Quality)

struct Frame {
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* start = nullptr;  // previous RT_EndFrame
    ID3D11Query* taa_begin = nullptr;
    ID3D11Query* taa_end = nullptr;
    ID3D11Query* end = nullptr;  // this RT_EndFrame
    ID3D11Query* fills[kFillQ] = {};  // begin/end pairs
    int nfill = 0;                    // timestamps issued this frame (even when no fill is open)
    bool fill_open = false, fill_overflow = false;
    bool open = false, has_taa = false, pending = false;
};

bool g_enabled;
ID3D11DeviceContext* g_ctx;  // immediate context (reference held)
Frame g_frames[kRing];
int g_cur = -1;
Stats g_stats;
LARGE_INTEGER g_qpc_freq, g_qpc_last;

bool create_fills(ID3D11Device* dev, Frame& f, const D3D11_QUERY_DESC& td) {
    for (ID3D11Query*& q : f.fills)
        if (FAILED(dev->CreateQuery(&td, &q)))
            return false;
    return true;
}

bool create(ID3D11Device* dev, Frame& f) {
    D3D11_QUERY_DESC dd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, td{D3D11_QUERY_TIMESTAMP, 0};
    return SUCCEEDED(dev->CreateQuery(&dd, &f.disjoint)) && SUCCEEDED(dev->CreateQuery(&td, &f.start)) &&
           SUCCEEDED(dev->CreateQuery(&td, &f.taa_begin)) && SUCCEEDED(dev->CreateQuery(&td, &f.taa_end)) &&
           SUCCEEDED(dev->CreateQuery(&td, &f.end)) && create_fills(dev, f, td);
}

void ema(float* v, float x) { *v = *v == 0 ? x : *v * 0.97f + x * 0.03f; }

// Reads a finished frame without waiting; false while the GPU has not got there yet.
bool collect(Frame& f) {
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (g_ctx->GetData(f.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return false;
    UINT64 s = 0, b = 0, e = 0, t = 0;
    const UINT fl = D3D11_ASYNC_GETDATA_DONOTFLUSH;
    if (g_ctx->GetData(f.start, &s, sizeof(s), fl) != S_OK || g_ctx->GetData(f.end, &t, sizeof(t), fl) != S_OK)
        return false;
    const bool taa = f.has_taa && g_ctx->GetData(f.taa_begin, &b, sizeof(b), fl) == S_OK &&
                     g_ctx->GetData(f.taa_end, &e, sizeof(e), fl) == S_OK;
    UINT64 fill_ticks = 0;
    for (int i = 0; i + 1 < f.nfill; i += 2) {
        UINT64 a = 0, z = 0;
        if (g_ctx->GetData(f.fills[i], &a, sizeof(a), fl) != S_OK ||
            g_ctx->GetData(f.fills[i + 1], &z, sizeof(z), fl) != S_OK)
            return false;
        if (z > a)
            fill_ticks += z - a;
    }
    f.pending = false;
    if (dj.Disjoint || !dj.Frequency || t < s)
        return true;
    const double ms = 1000.0 / double(dj.Frequency);
    ema(&g_stats.frame_ms, float((t - s) * ms));
    // Every frame counts, zero fills included (native resolution), so the EMA follows mode switches.
    g_stats.fill_ms = g_stats.fill_ms * 0.97f + float(fill_ticks * ms) * 0.03f;
    g_stats.fill_count = g_stats.fill_count * 0.97f + float(f.nfill / 2) * 0.03f;
    if (f.fill_overflow)
        ++g_stats.fill_overflow;
    if (taa && b >= s && e >= b && t >= e) {
        ema(&g_stats.scene_ms, float((b - s) * ms));
        ema(&g_stats.dlss_ms, float((e - b) * ms));
        ema(&g_stats.post_ms, float((t - e) * ms));
    }
    g_stats.valid = true;
    return true;
}

void reset() {
    const auto drop = [](ID3D11Query* q) { if (q) q->Release(); };
    for (Frame& f : g_frames) {
        if (f.open)
            g_ctx->End(f.disjoint);
        drop(f.disjoint);
        drop(f.start);
        drop(f.taa_begin);
        drop(f.taa_end);
        drop(f.end);
        for (auto* q : f.fills)
            drop(q);
        f = {};
    }
    if (g_ctx)
        g_ctx->Release();
    g_ctx = nullptr;
    g_cur = -1;
    g_stats = {};
    g_qpc_last = {};
}

}  // namespace

void set_enabled(bool on) {
    if (!on && g_ctx)
        reset();
    g_enabled = on;
}
bool enabled() { return g_enabled; }
const Stats& stats() { return g_stats; }

void mark(ID3D11DeviceContext* ctx, Point p) {
    if (!g_enabled || !ctx)
        return;
    if (ctx != g_ctx) {
        // Only an immediate-context frame start can replace the timer's device.
        if (p != Point::TaaBegin || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
            return;
        if (g_ctx)
            reset();
        g_ctx = ctx;
        g_ctx->AddRef();
        ID3D11Device* dev = nullptr;
        ctx->GetDevice(&dev);
        bool ok = true;
        for (Frame& f : g_frames)
            ok = ok && create(dev, f);
        dev->Release();
        QueryPerformanceFrequency(&g_qpc_freq);
        logf("gpu_timing: %s", ok ? "timestamp queries ready" : "query creation failed, off");
        if (!ok)
            set_enabled(false);  // release any queries created before the failure
        return;
    }
    if (g_cur < 0 || !g_frames[g_cur].open)
        return;
    Frame& f = g_frames[g_cur];
    if (p == Point::TaaBegin) {
        g_ctx->End(f.taa_begin);
    } else if (p == Point::TaaEnd) {
        g_ctx->End(f.taa_end);
        f.has_taa = true;
    }
}

void fill_begin(ID3D11DeviceContext* ctx) {
    if (!g_enabled || !g_ctx || ctx != g_ctx || g_cur < 0)
        return;
    Frame& f = g_frames[g_cur];
    if (!f.open || f.fill_open)
        return;
    if (f.nfill + 2 > kFillQ) {
        f.fill_overflow = true;
        return;
    }
    g_ctx->End(f.fills[f.nfill++]);
    f.fill_open = true;
}

void fill_end(ID3D11DeviceContext* ctx) {
    if (!g_enabled || !g_ctx || ctx != g_ctx || g_cur < 0)
        return;
    Frame& f = g_frames[g_cur];
    if (!f.open || !f.fill_open)
        return;
    g_ctx->End(f.fills[f.nfill++]);
    f.fill_open = false;
}

void on_end_frame() {
    if (!g_enabled || !g_ctx)
        return;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_qpc_last.QuadPart)
        ema(&g_stats.cpu_ms, float(double(now.QuadPart - g_qpc_last.QuadPart) * 1000.0 / double(g_qpc_freq.QuadPart)));
    g_qpc_last = now;
    if (g_cur >= 0 && g_frames[g_cur].open) {
        Frame& f = g_frames[g_cur];
        if (f.fill_open) {  // cannot happen (fills are synchronous), but keep pairs whole
            g_ctx->End(f.fills[f.nfill++]);
            f.fill_open = false;
        }
        g_ctx->End(f.end);
        g_ctx->End(f.disjoint);
        f.open = false;
        f.pending = true;
        ++g_stats.frames;
    }
    for (Frame& f : g_frames)
        if (f.pending)
            collect(f);
    const int next = (g_cur + 1) % kRing;
    Frame& n = g_frames[next];
    if (n.pending)  // still not finished after kRing frames: skip measuring this frame
        return;
    g_cur = next;
    n.has_taa = false;
    n.nfill = 0;
    n.fill_open = n.fill_overflow = false;
    g_ctx->Begin(n.disjoint);
    g_ctx->End(n.start);
    n.open = true;
    if (g_stats.valid && g_stats.frames % 1200 == 0)
        logf("gpu_timing: frame %.2f ms GPU (scene %.2f, TAA/DLSS %.2f, post+UI %.2f), CPU frame %.2f ms; "
             "sub-rect fills %.2f ms GPU over %.1f fills (inside scene)%s",
             g_stats.frame_ms, g_stats.scene_ms, g_stats.dlss_ms, g_stats.post_ms, g_stats.cpu_ms, g_stats.fill_ms,
             g_stats.fill_count, g_stats.fill_overflow ? ", some frames exceeded the query pool" : "");
}

}  // namespace kc::gpu_timing
