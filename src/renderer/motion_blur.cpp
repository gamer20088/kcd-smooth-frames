#include "renderer/motion_blur.h"

#include <windows.h>

#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#include "core/log.h"
#include "game/symbols.h"

namespace kc::motion_blur {

namespace {

constexpr UINT kTilesX = 20, kTilesY = 20;  // the engine's; the longest blur is one tile

// One source, four entry points.
const char kBlurCS[] = R"(
cbuffer Params : register(b0) {
    uint2 Render; uint2 Output;
    float2 ToScreen;      // motion vector -> screen UV, shutter included
    float MaxObject; float MaxCamera;
    float NearZ; float3 Pad;
};
Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float>  T2 : register(t2);
Texture2D<float2> T3 : register(t3);
RWTexture2D<float4> Out : register(u0);
SamplerState Linear : register(s0);
static const uint2 Tiles = uint2(20, 20);

// Screen velocity, its length, distance in metres. T1 motion, T2 depth, T3 object velocity.
[numthreads(8, 8, 1)]
void pack(uint2 id : SV_DispatchThreadID) {
    if (any(id >= Render))
        return;
    int3 p = int3(id, 0);
    float2 v = T1.Load(p).xy * ToScreen;
    float len = length(v), most = T3.Load(p).x != 0.0 ? MaxObject : MaxCamera;
    if (len > most) {
        v *= most / len;
        len = most;
    }
    Out[id] = float4(v, len, min(NearZ / max(T2.Load(p), 1e-7), 255.0));
}

float3 longest(float3 a, float3 b) { return b.z > a.z ? b : a; }

[numthreads(4, 8, 1)]
void tiles_x(uint2 id : SV_DispatchThreadID) {
    if (id.x >= Tiles.x || id.y >= Render.y)
        return;
    uint a = id.x * Render.x / Tiles.x, b = (id.x + 1) * Render.x / Tiles.x;
    float3 m = 0;
    [loop] for (uint x = a; x < b; ++x)
        m = longest(m, T0.Load(int3(x, id.y, 0)).xyz);
    Out[id] = float4(m, 0);
}

[numthreads(4, 4, 1)]
void tiles_y(uint2 id : SV_DispatchThreadID) {
    if (any(id >= Tiles))
        return;
    uint a = id.y * Render.y / Tiles.y, b = (id.y + 1) * Render.y / Tiles.y;
    float3 m = 0;
    [loop] for (uint y = a; y < b; ++y)
        m = longest(m, T0.Load(int3(id.x, y, 0)).xyz);
    Out[id] = float4(m, 0);
}

[numthreads(4, 4, 1)]
void spread(uint2 id : SV_DispatchThreadID) {
    if (any(id >= Tiles))
        return;
    float3 m = T0.Load(int3(id, 0)).xyz;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x) {
            int2 at = int2(id) + int2(x, y);
            if (any(at < 0) || any(at >= int2(Tiles)))
                continue;
            float3 n = T0.Load(int3(at, 0)).xyz;
            // A diagonal tile counts only when its motion points along that diagonal (the blur goes both ways).
            if (n.z > m.z && (x == 0 || y == 0 || n.x * x * n.y * y > 0.0))
                m = n;
        }
    Out[id] = float4(m, 0);
}

float2 at(float2 uv) {  // length, distance
    return T1.Load(int3(clamp(int2(uv * Render), 0, int2(Render) - 1), 0)).zw;
}

float weight(float centre_z, float z, float centre_len, float len, float i, float per_len) {
    float2 depth = saturate(0.5 + float2(1, -1) * (z - centre_z));
    float2 reach = saturate(1.0 + per_len * float2(centre_len, len) - i);
    return dot(depth, reach);
}

// T0 picture, T1 packed.
Texture2D<float4> TileTex : register(t4);

// Blends the four nearest tiles by angle-safe interpolation, so tile borders do not show. Opposite directions are the
// same blur (it goes both ways): turn them around before blending.
float2 tile_velocity(float2 uv) {
    float2 t = uv * float2(Tiles) - 0.5, f = smoothstep(0.0, 1.0, frac(t));
    int2 lo = int2(floor(t));
    float2 v[4];
    [unroll] for (int i = 0; i < 4; ++i)
        v[i] = TileTex.Load(int3(clamp(lo + int2(i & 1, i >> 1), 0, int2(Tiles) - 1), 0)).xy;
    float2 lead = v[0];
    [unroll] for (int j = 1; j < 4; ++j)
        if (dot(v[j], v[j]) > dot(lead, lead))
            lead = v[j];
    [unroll] for (int k = 0; k < 4; ++k)
        if (dot(v[k], lead) < 0.0)
            v[k] = -v[k];
    return lerp(lerp(v[0], v[1], f.x), lerp(v[2], v[3], f.x), f.y);
}

[numthreads(8, 8, 1)]
void gather(uint2 id : SV_DispatchThreadID) {
    if (any(id >= Output))
        return;
    float2 size = float2(Output), uv = (float2(id) + 0.5) / size;
    float4 centre = T0.Load(int3(id, 0));
    float2 v = tile_velocity(uv);
    float px = length(v * size);
    if (px < 1.0) {
        Out[id] = centre;
        return;
    }
    // The engine takes up to 24 samples, offset in a 2x2 pattern its anti-aliasing smooths out later. Nothing runs after
    // us, so the samples are evenly spaced, about 2 pixels apart (bilinear), and the pattern is left out.
    int half_n = clamp(int(ceil(px / 4.0)), 3, 24);
    float2 step = v / (2.0 * half_n);
    float per_len = 1.0 / length(step);
    float2 c = at(uv);
    float4 acc = 0;
    [loop] for (int i = 0; i < half_n; ++i) {
        float2 off = step * (i + 0.5), a = uv + off, b = uv - off;
        float2 la = at(a), lb = at(b);
        float wa = weight(c.y, la.y, c.x, la.x, i, per_len), wb = weight(c.y, lb.y, c.x, lb.x, i, per_len);
        bool nearer = la.y > lb.y, faster = lb.x > la.x;
        wa = nearer && faster ? wb : wa;
        wb = nearer || faster ? wb : wa;
        acc += float4(T0.SampleLevel(Linear, a, 0).rgb, 1) * wa + float4(T0.SampleLevel(Linear, b, 0).rgb, 1) * wb;
    }
    acc /= 2.0 * half_n;
    Out[id] = float4(acc.rgb + centre.rgb * saturate(1.0 - acc.a), centre.a);
}
)";

enum Pass { kPack, kColumns, kTiles, kSpread, kGather, kPasses };
const char* const kEntry[kPasses] = {"pack", "tiles_x", "tiles_y", "spread", "gather"};

struct Tex {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
    void release() {
        if (uav) uav->Release();
        if (srv) srv->Release();
        if (tex) tex->Release();
        *this = Tex{};
    }
};

ID3D11ComputeShader* g_cs[kPasses];
ID3D11Buffer* g_params;
ID3D11SamplerState* g_linear;
Tex g_packed, g_column, g_tiles, g_spread, g_out;
UINT g_w, g_h;
bool g_failed;
double g_frame_time;  // seconds, smoothed
LARGE_INTEGER g_last;

// r_MotionBlurShutterSpeed (default 250) and r_MotionBlurCameraMotionScale (0.2), the engine's own variables
// (addresses in builds.h).
float engine_float(uint32_t builds::Build::*address, float lo, float hi, float fallback) {
    const sym::Status& s = sym::status();
    if (!s.known_build || !s.module_base)
        return fallback;
    float v;
    memcpy(&v, reinterpret_cast<const void*>(s.module_base + s.build->*address), 4);
    return v >= lo && v <= hi ? v : fallback;
}

bool make(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT f, Tex* t) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    return SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &t->tex)) &&
           SUCCEEDED(dev->CreateShaderResourceView(t->tex, nullptr, &t->srv)) &&
           SUCCEEDED(dev->CreateUnorderedAccessView(t->tex, nullptr, &t->uav));
}

bool ensure(ID3D11Device* dev, UINT w, UINT h) {
    if (g_failed)
        return false;
    bool ok = true;
    if (!g_params) {
        for (int i = 0; i < kPasses && ok; ++i) {
            ID3DBlob *code = nullptr, *err = nullptr;
            ok = SUCCEEDED(D3DCompile(kBlurCS, sizeof(kBlurCS) - 1, "kcd_motion_blur", nullptr, nullptr, kEntry[i], "cs_5_0",
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)) &&
                 SUCCEEDED(dev->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_cs[i]));
            if (!ok)
                logf("motion blur: %s: %s", kEntry[i], err ? static_cast<const char*>(err->GetBufferPointer()) : "failed");
            if (code) code->Release();
            if (err) err->Release();
        }
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 48;
        b.Usage = D3D11_USAGE_DYNAMIC;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        b.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        D3D11_SAMPLER_DESC s{};
        s.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        s.ComparisonFunc = D3D11_COMPARISON_NEVER;
        ok = ok && SUCCEEDED(dev->CreateSamplerState(&s, &g_linear)) && SUCCEEDED(dev->CreateBuffer(&b, nullptr, &g_params));
    }
    if (ok && (w != g_w || h != g_h)) {
        for (Tex* t : {&g_packed, &g_column, &g_tiles, &g_spread, &g_out})
            t->release();
        const DXGI_FORMAT f = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ok = make(dev, w, h, f, &g_packed) && make(dev, kTilesX, h, f, &g_column) &&
             make(dev, kTilesX, kTilesY, f, &g_tiles) && make(dev, kTilesX, kTilesY, f, &g_spread) && make(dev, w, h, f, &g_out);
        g_w = w;
        g_h = h;
        if (ok)
            logf("motion blur: ready at %ux%u", w, h);
    }
    if (!ok) {
        g_failed = true;
        logf("motion blur: setup failed, off");
    }
    return ok;
}

}  // namespace

void on_present() {
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    const double dt = g_last.QuadPart ? double(now.QuadPart - g_last.QuadPart) / double(f.QuadPart) : 0.0;
    g_last = now;
    if (dt > 0.0 && dt < 0.2)
        g_frame_time = g_frame_time > 0.0 ? g_frame_time + (dt - g_frame_time) * 0.1 : dt;
}

ID3D11ShaderResourceView* draw(ID3D11DeviceContext* ctx, const Inputs& in) {
    if (!in.colour || !in.motion || !in.depth || !in.velocity || in.near_z <= 0 || g_frame_time <= 0.0)
        return nullptr;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    const bool ok = ensure(dev, in.width, in.height);
    dev->Release();
    D3D11_MAPPED_SUBRESOURCE m;
    if (!ok || FAILED(ctx->Map(g_params, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return nullptr;
    // Exposure time / frame time, as the engine's ComputeMotionScale.
    const float shutter = engine_float(&builds::Build::shutter, 10.0f, 10000.0f, 250.0f);
    const float camera = engine_float(&builds::Build::camera_scale, 0.0f, 1.0f, 0.2f);
    const float scale = static_cast<float>(std::min(1.0 / (shutter * std::max(g_frame_time, 1e-3)), 1.0));
    struct {
        UINT render[2], output[2];
        float to_screen[2], max_object, max_camera, near_z, pad[3];
    } p = {{in.render_width, in.render_height}, {in.width, in.height},
           {scale * float(in.width) / float(in.render_width), scale * float(in.height) / float(in.render_height)},
           1.0f / kTilesX, camera / kTilesX, in.near_z, {}};
    static_assert(sizeof(p) == 48);
    memcpy(m.pData, &p, sizeof(p));
    ctx->Unmap(g_params, 0);

    ctx->CSSetConstantBuffers(0, 1, &g_params);
    ctx->CSSetSamplers(0, 1, &g_linear);
    auto pass = [&](Pass which, ID3D11ShaderResourceView* t0, ID3D11ShaderResourceView* t1, ID3D11ShaderResourceView* t2,
                    ID3D11ShaderResourceView* t3, ID3D11ShaderResourceView* t4, const Tex& out, UINT x, UINT y) {
        ID3D11ShaderResourceView* srv[5] = {t0, t1, t2, t3, t4};
        ID3D11ShaderResourceView* none[5] = {};
        ID3D11UnorderedAccessView* no_uav = nullptr;
        ctx->CSSetShader(g_cs[which], nullptr, 0);
        ctx->CSSetShaderResources(0, 5, srv);
        ctx->CSSetUnorderedAccessViews(0, 1, &out.uav, nullptr);
        ctx->Dispatch(x, y, 1);
        ctx->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
        ctx->CSSetShaderResources(0, 5, none);
    };
    const UINT rw = in.render_width, rh = in.render_height;
    pass(kPack, nullptr, in.motion, in.depth, in.velocity, nullptr, g_packed, (rw + 7) / 8, (rh + 7) / 8);
    pass(kColumns, g_packed.srv, nullptr, nullptr, nullptr, nullptr, g_column, kTilesX / 4, (rh + 7) / 8);
    pass(kTiles, g_column.srv, nullptr, nullptr, nullptr, nullptr, g_tiles, kTilesX / 4, kTilesY / 4);
    pass(kSpread, g_tiles.srv, nullptr, nullptr, nullptr, nullptr, g_spread, kTilesX / 4, kTilesY / 4);
    pass(kGather, in.colour, g_packed.srv, nullptr, nullptr, g_spread.srv, g_out, (in.width + 7) / 8, (in.height + 7) / 8);
    ID3D11Buffer* no_cb = nullptr;
    ctx->CSSetConstantBuffers(0, 1, &no_cb);
    return g_out.srv;
}

}  // namespace kc::motion_blur
