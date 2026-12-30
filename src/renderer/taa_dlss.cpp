#include "renderer/taa_dlss.h"
#include "game/blur_switch.h"

#include <algorithm>
#include <windows.h>

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <DirectXPackedVector.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/log.h"
#include "core/state.h"
#include "encore/encore_uir.h"
#include "game/aa_mode.h"
#include "game/bounced_light.h"
#include "game/symbols.h"
#include "game/renderer.h"
#include "renderer/camera_motion.h"
#include "renderer/hdr.h"
#include "renderer/hudless.h"
#include "renderer/mip_bias.h"
#include "renderer/motion_blur.h"
#include "renderer/screen_size_fix.h"
#include "renderer/shadow_noise.h"
#include "renderer/sr_fallback.h"
#include "renderer/ui_depth.h"
#include "renderer/state_backup.h"
#include "renderer/velocity_format.h"
#include "renderer/velocity_mask.h"
#include "ui/capture_key.h"
#include "upscaler/dlss.h"

namespace kc::taa_dlss {

static Settings g_settings;
static Status g_status;
static bool g_reset = true;
static uint64_t g_frames_since_reset;  // DLSS evaluations since the last history reset (F10 log)
static SrFallback g_sr_fallback;

Settings& settings() { return g_settings; }
const Status& status() { return g_status; }
void request_reset() { g_reset = true; g_sr_fallback.reset(); }

// ---------------------------------------------------------------------------------------------------------
// Shaders

// Mirrors PostAA_PS (PostAA.cfx, 2TX path) and DecodeMotionVector (Common.cfi:306).
static const char kPrepareCS[] = R"(
Texture2D<float4> InColour : register(t0);
Texture2D<float>  InDepth  : register(t1);
Texture2D<float2> InVel    : register(t2);
Texture2D<float>  VelDepth : register(t3);  // depth right after the moving objects (velocity_mask)
Texture2D<float4> Excess   : register(t4);  // native HDR: light the tone mapper cut, its luminance in alpha (unbound: 0)
cbuffer Engine : register(b0) { float4 E[256]; };  // the engine's constant buffer with mReprojection
cbuffer Params : register(b1) {
    uint  ReprojReg;   // float4 register of mReprojection in Engine
    uint  RowMajor;
    float2 InvTarget;  // 1 / target texture size: the engine's baseTC is normalized to the whole texture
    uint2 RenderSize;
    float2 MvSign;
    float2 Scale;      // render size / target size: the sub-rect the scene occupies
    uint  VelMask;     // VelDepth is valid: object velocity only where the depth is still the moving object's
    float CutMv;       // camera-cut guard: count pixels moving more than this (UV units per frame); 0 = off
    float SkyDepth;    // reversed Z: depth used for the reprojection below it (sky / far plane); 0 = 1e-6
    float SkyBias;     // reversed Z: DLSS bias-current-colour mask value on the sky (depth exactly 0); 0 = off
    float NearZ;       // reversed Z: metres = NearZ / depth; 0 = unknown, no strand fix
    float VelStep;     // rounding of the engine's velocity target, relative to sqrt(velocity)
};
RWTexture2D<float4> OutColour : register(u0);
RWTexture2D<float>  OutDepth  : register(u1);
RWTexture2D<float2> OutMv     : register(u2);
RWByteAddressBuffer CutCount  : register(u3);  // [0] pixels over CutMv, [1] over CutMv / 2 (this frame)
RWTexture2D<float>  OutBias   : register(u4);  // DLSS bias-current-colour mask (bound only while SkyBias > 0)

float2 DecodeMotionVector(float2 e) {
    e = (e - 127.0 / 255.0) * 2.0;
    return (e * e) * float2(e.x > 0.0 ? 1.0 : -1.0, e.y > 0.0 ? 1.0 : -1.0);
}

// Hair, beards and other alpha-blended materials write their velocity multiplied by the texture's alpha
// (CommonMotionBlurPass.cfi), so strands report 0-100% of the head's motion and wobble under DLSS. Take the longest
// vector among the moving pixels around: from the same depth, or, when this pixel's vector is a fraction of the
// neighbour's (a strand drawn over something further away), from in front. Rules by mrtaxerman (kcd1-dlss).
float2 vel_error(float2 v) { return sqrt(abs(v)) * VelStep + 0.0001; }
bool fraction_of(float2 a, float2 b) {
    float t = dot(a, b) / max(dot(b, b), 1e-12);
    return t > 0.0 && t < 1.0 && all(abs(a - t * b) <= vel_error(a) + t * vel_error(b));
}
float2 whole_velocity(int2 id, float2 own, float depth, float2 camera) {
    float2 best = own;
    float most = dot(own, own), z = NearZ / max(depth, 1e-7), tol = 0.15 + 0.01 * z;
    bool still = all(abs(own - camera) <= vel_error(camera));  // moves with the world: only its own depth counts
    int r = RenderSize.y > 900 ? 4 : 3;
    for (int y = -r; y <= r; ++y)
        for (int x = -r; x <= r; ++x) {
            int2 at = id + int2(x, y);
            if (any(at < 0) || any(at >= int2(RenderSize)))
                continue;
            float2 e = InVel.Load(int3(at, 0));
            if (e.x == 0.0)
                continue;
            float2 v = DecodeMotionVector(e);
            float len = dot(v, v);
            if (len <= most)
                continue;
            float d = InDepth.Load(int3(at, 0));
            if (VelMask && VelDepth.Load(int3(at, 0)) != d)
                continue;
            float nz = NearZ / max(d, 1e-7);
            if (nz > z + tol || (nz < z - tol && (still || !fraction_of(own, v))))
                continue;
            most = len;
            best = v;
        }
    return best;
}

groupshared uint g_cut;
groupshared uint g_fast;

float2 prepare(uint2 id);

[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID, uint gi : SV_GroupIndex) {
    if (gi == 0) {
        g_cut = 0;
        g_fast = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    if (all(id < RenderSize)) {
        float2 mv = prepare(id);
        float m2 = dot(mv, mv);
        if (CutMv > 0.0 && m2 > 0.25 * CutMv * CutMv) {
            InterlockedAdd(g_fast, 1);
            if (m2 > CutMv * CutMv)
                InterlockedAdd(g_cut, 1);
        }
    }
    GroupMemoryBarrierWithGroupSync();
    if (gi == 0 && g_cut > 0)
        CutCount.InterlockedAdd(0, g_cut);
    if (gi == 0 && g_fast > 0)
        CutCount.InterlockedAdd(4, g_fast);
}

// Writes the outputs for one pixel and returns its motion vector (before MvSign).
float2 prepare(uint2 id) {
    int3 p = int3(id, 0);
    float depth = InDepth.Load(p);
    float2 tc = (float2(id) + 0.5) * InvTarget;
    // mReprojection is built for full-view UVs (CPostAA::Render has no HPosScale term), so camera motion is
    // reprojected at tc / Scale and brought back to sub-rect units. Object velocities are already in sub-rect
    // units (HPosToScreenTC scales them).
    float2 uv = tc / Scale;
    // Sky / far plane: the reprojection's w goes to 0 there. The engine's TAA shrugs off the resulting Inf/NaN
    // (treated as offscreen); DLSS spreads it through its history, so keep the depth off the exact limits and
    // drop any non-finite or absurd vector. At 1e-6 the reprojection is still too close to that singularity: a
    // gameplay capture (kcd_dlss_mv, 2026-11-28) had exactly zero vectors on the whole sky left of the screen
    // centre (the guard below rejected them) and valid ones right of it. Below SkyDepth the sky is reprojected as
    // if at SkyDepth (1e-4: ~1-2.5 km, parallax under 0.2 px a frame even at a gallop); the depth DLSS gets is
    // unchanged.
    float zr = (SkyDepth > 0.0 && depth < SkyDepth) ? SkyDepth : clamp(depth, 1e-6, 1.0 - 1e-6);
    float4 v = float4(uv, zr, 1.0);
    float4 h;
    if (RowMajor)
        h = v.x * E[ReprojReg] + v.y * E[ReprojReg + 1] + v.z * E[ReprojReg + 2] + v.w * E[ReprojReg + 3];
    else
        h = float4(dot(v, E[ReprojReg]), dot(v, E[ReprojReg + 1]), dot(v, E[ReprojReg + 2]), dot(v, E[ReprojReg + 3]));
    float2 obj = InVel.Load(p);
    if (VelMask && VelDepth.Load(p) != InDepth.Load(p))
        obj = 0.0;  // covered by something drawn later (static geometry never writes velocity)
    float2 mv = (h.xy / h.w - uv) * Scale;
    if (obj.x != 0.0) {
        float2 own = DecodeMotionVector(obj);
        mv = NearZ > 0.0 ? whole_velocity(int2(id), own, depth, mv) : own;
    }
    if (any(isnan(mv)) || any(isinf(mv)) || abs(h.w) < 1e-8 || any(abs(mv) > 2.0))
        mv = 0.0;
    OutMv[id] = mv * MvSign;
    OutDepth[id] = clamp(depth, 1e-6, 1.0 - 1e-6);  // reversed Z: the sky is exactly 0
    float4 colour = InColour.Load(p);
    // The engine's edge smoothing ran since the excess was taken: where it darkened a pixel, scale the excess along.
    float4 excess = Excess.Load(p);
    const float eps = 1.0 / 255.0;
    colour.rgb += excess.rgb * saturate((dot(colour.rgb, float3(0.2126, 0.7152, 0.0722)) + eps) / (excess.a + eps));
    OutColour[id] = colour;
    // Sky bias experiment ([dlss] sky_bias): the sky is the far plane, so its clouds and haze drift with no motion
    // vector; telling DLSS to lean on the current frame there trades a ghost trail for slightly less smoothing on a
    // surface with little detail. Unbound (writes dropped) while off.
    if (SkyBias > 0.0)
        OutBias[id] = depth <= 0.0 ? SkyBias : 0.0;
    return mv;
}
)";

// Camera-cut guard, second pass: when most of the screen "moved" more than CutMv in one frame, the engine's
// reprojection points at the previous shot (dialogue cut, teleport, map or menu transition). Those vectors are
// garbage and make frame generation warp the whole image, text included; zero vectors make it blend instead.
// A cut comes out of nowhere: the frame before it was calm. A fast turn (shaking the head, riding) builds up over
// frames, so when the previous frame already moved fast, the vectors are real and are kept.
static const char kCutCS[] = R"(
ByteAddressBuffer CutCount : register(t0);  // [0] pixels over CutMv, [2] pixels over CutMv / 2 in the previous frame
RWTexture2D<float2> Mv : register(u0);
cbuffer Params : register(b0) { uint2 Size; uint Threshold; uint PrevMax; };
[numthreads(8, 8, 1)]
void main(uint2 id : SV_DispatchThreadID) {
    if (any(id >= Size))
        return;
    if (CutCount.Load(0) > Threshold && CutCount.Load(8) <= PrevMax)
        Mv[id] = float2(0.0, 0.0);
}
)";

// Full-screen triangle; output re-encoded to sRGB like the end of PostAA_PS. Alpha 0 like PostAA_PS (pixout zeroed).
static const char kWritebackVS[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)";
static const char kWritebackPS[] = R"(
Texture2D<float4> Src : register(t0);  // DLSS output
float4 main(float4 pos : SV_Position) : SV_Target {
    float4 o = Src.Load(int3(pos.xy, 0));
    if (any(isnan(o)) || any(isinf(o))) return float4(1, 0, 1, 0);  // NaN/Inf magenta
    float3 c = saturate(o.rgb);
    c = (c < 0.0031308) ? 12.92 * c : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return float4(c, 0.0);
}
)";

static ID3D11ComputeShader* g_prepare_cs;
static ID3D11VertexShader* g_writeback_vs;
static const char kFallbackPS[] = R"(
Texture2D<float4> Src : register(t0);
cbuffer Params : register(b0) {
    uint ReprojReg; uint RowMajor; float2 InvTarget;
    uint2 RenderSize; float2 MvSign;
    float2 Scale; uint VelMask; float CutMv;
};
float4 main(float4 pos : SV_Position) : SV_Target {
    float2 at = clamp(pos.xy * Scale - 0.5, 0.0, float2(RenderSize) - 1.0);
    int2 lo = int2(at);
    int2 hi = min(lo + 1, int2(RenderSize) - 1);
    float2 t = frac(at);
    float3 a = lerp(Src.Load(int3(lo, 0)).rgb, Src.Load(int3(hi.x, lo.y, 0)).rgb, t.x);
    float3 b = lerp(Src.Load(int3(lo.x, hi.y, 0)).rgb, Src.Load(int3(hi, 0)).rgb, t.x);
    float3 c = saturate(lerp(a, b, t.y));
    return float4(c < 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1.0 / 2.4) - 0.055, 0.0);
}
)";
static ID3D11PixelShader* g_writeback_ps;
static ID3D11PixelShader* g_fallback_ps;
static ID3D11Buffer* g_params;
static bool g_shaders_failed;

// Camera-cut guard resources.
constexpr float kCutMotion = 0.25f;   // UV per frame: a quarter of the screen in one frame
constexpr float kCutFraction = 0.5f;   // share of the screen that must exceed it (real cuts: 68-100% in game)
constexpr float kCutPrevMax = 0.3f;    // and at most this share moved over half of kCutMotion the frame before
                                       // (fast turns and riding reached 50-74% while already moving fast)
constexpr int kCutRing = 3;           // staging copies, read back a couple of frames late (log only)
static ID3D11ComputeShader* g_cut_cs;
static ID3D11Buffer* g_cut_params;
static ID3D11Buffer* g_cut_buf;
static ID3D11Buffer* g_cut_prev;  // [0] = g_cut_buf[1] of the previous frame
static ID3D11ShaderResourceView* g_cut_srv;
static ID3D11UnorderedAccessView* g_cut_uav;
static ID3D11Buffer* g_cut_staging[kCutRing];
static bool g_cut_staged[kCutRing];
static int g_cut_next;
static uint64_t g_cut_frames, g_cut_logged_at, g_cut_kept, g_cut_kept_logged_at;

static bool make_cut_resources(ID3D11Device* device) {
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (FAILED(device->CreateBuffer(&bd, nullptr, &g_cut_buf)))
        return false;
    D3D11_BUFFER_DESC pd{};
    pd.ByteWidth = 16;
    pd.Usage = D3D11_USAGE_DEFAULT;
    pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device->CreateBuffer(&pd, nullptr, &g_cut_prev)))
        return false;
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 4;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx.NumElements = 4;
    sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    if (FAILED(device->CreateUnorderedAccessView(g_cut_buf, &ud, &g_cut_uav)) ||
        FAILED(device->CreateShaderResourceView(g_cut_buf, &sd, &g_cut_srv)))
        return false;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = 16;
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device->CreateBuffer(&cb, nullptr, &g_cut_params)))
        return false;
    D3D11_BUFFER_DESC st{};
    st.ByteWidth = 16;
    st.Usage = D3D11_USAGE_STAGING;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (ID3D11Buffer*& s : g_cut_staging)
        if (FAILED(device->CreateBuffer(&st, nullptr, &s)))
            return false;
    return true;
}

static ID3DBlob* compile(const char* src, size_t len, const char* target, const char* name) {
    ID3DBlob* code = nullptr;
    ID3DBlob* errors = nullptr;
    HRESULT hr = D3DCompile(src, len, name, nullptr, nullptr, "main", target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                            &code, &errors);
    if (FAILED(hr))
        logf("taa_dlss: compile %s failed 0x%08lx: %s", name, hr,
             errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
    if (errors)
        errors->Release();
    return SUCCEEDED(hr) ? code : nullptr;
}

static bool ensure_shaders(ID3D11Device* device) {
    if (g_status.shaders_ready || g_shaders_failed)
        return g_status.shaders_ready;
    d3d11::ScopedInside inside;
    ID3DBlob* cs = compile(kPrepareCS, sizeof(kPrepareCS) - 1, "cs_5_0", "kcd_prepare_cs");
    ID3DBlob* vs = compile(kWritebackVS, sizeof(kWritebackVS) - 1, "vs_5_0", "kcd_writeback_vs");
    ID3DBlob* ps = compile(kWritebackPS, sizeof(kWritebackPS) - 1, "ps_5_0", "kcd_writeback_ps");
    ID3DBlob* cut = compile(kCutCS, sizeof(kCutCS) - 1, "cs_5_0", "kcd_cut_cs");
    ID3DBlob* fallback = compile(kFallbackPS, sizeof(kFallbackPS) - 1, "ps_5_0", "kcd_fallback_ps");
    bool ok = cs && vs && ps && cut && fallback &&
              SUCCEEDED(device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, &g_prepare_cs)) &&
              SUCCEEDED(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_writeback_vs)) &&
              SUCCEEDED(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_writeback_ps)) &&
              SUCCEEDED(device->CreatePixelShader(fallback->GetBufferPointer(), fallback->GetBufferSize(), nullptr, &g_fallback_ps)) &&
              SUCCEEDED(device->CreateComputeShader(cut->GetBufferPointer(), cut->GetBufferSize(), nullptr, &g_cut_cs));
    for (ID3DBlob* b : {cs, vs, ps, cut, fallback})
        if (b)
            b->Release();
    ok = ok && make_cut_resources(device);

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 64;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ok = ok && SUCCEEDED(device->CreateBuffer(&bd, nullptr, &g_params));
    g_status.shaders_ready = ok;
    g_shaders_failed = !ok;
    logf("taa_dlss: shaders and state %s", ok ? "ready" : "FAILED");
    return ok;
}

// ---------------------------------------------------------------------------------------------------------
// Working textures (target size)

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
static Tex g_colour, g_depth, g_mv, g_out, g_bias;

// ---- Diagnostics: Ctrl+Shift+F10 also saves the DLSS inputs (render resolution) and output ---------------------------------
// kcd_dlss_input.bmp (scene colour DLSS receives), kcd_dlss_mv.bmp (motion: R/G = 128 + 4 x render pixels, blue = exactly
// zero), kcd_dlss_output.bmp, plus a log line with motion statistics for the top corners, where vectors that point
// off-screen leave DLSS without history. One synchronous readback, only on the key press.
static void save_bmp(const std::wstring& path, const std::vector<uint8_t>& bgr, UINT w, UINT h) {
    const UINT row = (w * 3 + 3) & ~3u;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + row * h;
    ih.biSize = sizeof(ih);
    ih.biWidth = static_cast<LONG>(w);
    ih.biHeight = -static_cast<LONG>(h);
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
        return;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    std::vector<uint8_t> line(row, 0);
    for (UINT y = 0; y < h; ++y) {
        memcpy(line.data(), bgr.data() + size_t(y) * w * 3, size_t(w) * 3);
        fwrite(line.data(), row, 1, f);
    }
    fclose(f);
}

static bool read_back(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, std::vector<uint8_t>* data, UINT* pitch) {
    D3D11_TEXTURE2D_DESC d;
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    ID3D11Texture2D* st = nullptr;
    HRESULT hr = dev->CreateTexture2D(&d, nullptr, &st);
    dev->Release();
    if (FAILED(hr))
        return false;
    ctx->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    if (ok) {
        data->assign(static_cast<const uint8_t*>(m.pData), static_cast<const uint8_t*>(m.pData) + size_t(m.RowPitch) * d.Height);
        *pitch = m.RowPitch;
        ctx->Unmap(st, 0);
    }
    st->Release();
    return ok;
}

static float half(const uint8_t* p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return DirectX::PackedVector::XMConvertHalfToFloat(v);
}

// RGBA16F -> 8-bit BGR, x / (1 + x) so HDR values stay visible.
static void save_rgba16f(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT w, UINT h, const wchar_t* name) {
    std::vector<uint8_t> raw, bgr(size_t(w) * h * 3);
    UINT pitch = 0;
    if (!read_back(ctx, tex, &raw, &pitch))
        return;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const uint8_t* px = raw.data() + size_t(y) * pitch + size_t(x) * 8;
            for (int c = 0; c < 3; ++c) {
                float v = half(px + c * 2);
                v = v > 0 ? v / (1 + v) : 0;
                v = powf(v, 1 / 2.2f);
                bgr[(size_t(y) * w + x) * 3 + (2 - c)] = static_cast<uint8_t>(fminf(v, 1.0f) * 255.0f + 0.5f);
            }
        }
    save_bmp(state().mod_dir + name, bgr, w, h);
}

static void dump_dlss_inputs(ID3D11DeviceContext* ctx, UINT rw, UINT rh, UINT w, UINT h,
                             ID3D11ShaderResourceView* engine_velocity) {
    // Four rotating sets (kcd_dlss_*_1..4.bmp), so a capture in motion is not overwritten by the next one.
    static int dumps;
    const int set = dumps++ % 4 + 1;
    const std::wstring sfx = L"_" + std::to_wstring(set) + L".bmp";
    save_rgba16f(ctx, g_colour.tex, rw, rh, (L"kcd_dlss_input" + sfx).c_str());
    save_rgba16f(ctx, g_out.tex, w, h, (L"kcd_dlss_output" + sfx).c_str());
    std::vector<uint8_t> raw, bgr(size_t(rw) * rh * 3);
    UINT pitch = 0;
    if (!read_back(ctx, g_mv.tex, &raw, &pitch))
        return;
    // Corner boxes: top 25% of the height, outer 15% of the width on each side.
    struct Box { double sum = 0, max = 0; UINT n = 0, zero = 0, off = 0; } box[3];  // top-left, top-right, centre
    const float sx = float(rw) / float(w), sy = float(rh) / float(h);  // MVs are in full-texture UV units
    for (UINT y = 0; y < rh; ++y)
        for (UINT x = 0; x < rw; ++x) {
            const uint8_t* px = raw.data() + size_t(y) * pitch + size_t(x) * 4;
            const float mx = half(px), my = half(px + 2);
            const float pxx = mx * float(w), pxy = my * float(h);  // render pixels
            uint8_t* o = &bgr[(size_t(y) * rw + x) * 3];
            o[2] = static_cast<uint8_t>(fminf(fmaxf(128.0f + 4.0f * pxx, 0.0f), 255.0f));
            o[1] = static_cast<uint8_t>(fminf(fmaxf(128.0f + 4.0f * pxy, 0.0f), 255.0f));
            o[0] = (mx == 0.0f && my == 0.0f) ? 255 : 0;
            const bool top = y < rh / 4, left = x < rw * 15 / 100, right = x >= rw * 85 / 100;
            const bool centre = y >= rh * 2 / 5 && y < rh * 3 / 5 && x >= rw * 2 / 5 && x < rw * 3 / 5;
            Box* b = top && left ? &box[0] : top && right ? &box[1] : centre ? &box[2] : nullptr;
            if (!b)
                continue;
            const double len = sqrt(double(pxx) * pxx + double(pxy) * pxy);
            b->sum += len;
            b->max = fmax(b->max, len);
            ++b->n;
            if (mx == 0.0f && my == 0.0f)
                ++b->zero;
            // Previous position (DLSS reads history at current - mv) outside the scene.
            const float u = (float(x) + 0.5f) / float(rw) - mx / sx, v = (float(y) + 0.5f) / float(rh) - my / sy;
            if (u < 0 || u > 1 || v < 0 || v > 1)
                ++b->off;
        }
    save_bmp(state().mod_dir + L"kcd_dlss_mv" + sfx, bgr, rw, rh);
    // Sky / far plane (the depth DLSS gets is clamped to 1e-6 there, reversed Z): how much of it has exactly zero
    // vectors, per screen half. In motion this must be ~0% on both sides (a 2026-11-28 capture had 100% left of the
    // centre, 0% right: kPrepareCS SkyDepth).
    // The engine's object velocity there: kPrepareCS takes the object path where its first channel is not 0, and a
    // neutral encoded value decodes to exactly 0, which would also give zero vectors (a different cause).
    std::vector<uint8_t> vel;
    UINT vpitch = 0, vbytes = 0;
    if (engine_velocity) {
        ID3D11Resource* r = nullptr;
        engine_velocity->GetResource(&r);
        D3D11_RESOURCE_DIMENSION dim;
        r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC vd;
            static_cast<ID3D11Texture2D*>(r)->GetDesc(&vd);
            switch (vd.Format) {
            case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_SNORM: vbytes = 1; break;
            case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_UNORM: case DXGI_FORMAT_R16G16_SNORM:
            case DXGI_FORMAT_R16G16_FLOAT: vbytes = 2; break;
            default: break;
            }
            if (vbytes && (vd.ArraySize != 1 || vd.SampleDesc.Count != 1 || vd.Width < rw || vd.Height < rh ||
                           !read_back(ctx, static_cast<ID3D11Texture2D*>(r), &vel, &vpitch)))
                vbytes = 0;
        }
        r->Release();
    }
    std::vector<uint8_t> draw_depth;
    UINT dpitch = 0;
    if (read_back(ctx, g_depth.tex, &draw_depth, &dpitch)) {
        uint64_t sky[2] = {}, sky_zero[2] = {}, sky_obj[2] = {};
        double sky_len[2] = {};
        for (UINT y = 0; y < rh; ++y)
            for (UINT x = 0; x < rw; ++x) {
                float d;
                memcpy(&d, draw_depth.data() + size_t(y) * dpitch + size_t(x) * 4, 4);
                const bool far_plane = dlss::settings().depth_inverted ? d <= 2e-6f : d >= 1.0f - 2e-6f;
                if (!far_plane)
                    continue;
                const uint8_t* px = raw.data() + size_t(y) * pitch + size_t(x) * 4;
                const float mx = half(px) * float(w), my = half(px + 2) * float(h);
                const int side = x >= rw / 2;
                ++sky[side];
                sky_len[side] += sqrt(double(mx) * mx + double(my) * my);
                sky_zero[side] += mx == 0.0f && my == 0.0f;
                if (vbytes) {
                    const uint8_t* v = vel.data() + size_t(y) * vpitch + size_t(x) * 2 * vbytes;
                    sky_obj[side] += vbytes == 1 ? v[0] != 0 : (v[0] | v[1]) != 0;
                }
            }
        auto pct = [](uint64_t a, uint64_t n) { return n ? 100.0 * double(a) / double(n) : 0.0; };
        logf("taa_dlss: F10 sky: %.1f%% of the screen; left half: exactly zero %.1f%%, mean %.2f px, engine object "
             "velocity %s%.1f%%; right half: exactly zero %.1f%%, mean %.2f px, engine object velocity %s%.1f%% "
             "(sky_depth %g)",
             100.0 * double(sky[0] + sky[1]) / (double(rw) * rh), pct(sky_zero[0], sky[0]),
             sky[0] ? sky_len[0] / sky[0] : 0.0, vbytes ? "" : "unread ", pct(sky_obj[0], sky[0]),
             pct(sky_zero[1], sky[1]), sky[1] ? sky_len[1] / sky[1] : 0.0, vbytes ? "" : "unread ",
             pct(sky_obj[1], sky[1]), g_settings.sky_depth);
    }
    const char* names[3] = {"top-left", "top-right", "centre"};
    for (int i = 0; i < 3; ++i)
        if (box[i].n)
            logf("taa_dlss: F10 motion %s: mean %.2f px, max %.2f px, exactly zero %.1f%%, history off-screen %.1f%%",
                 names[i], box[i].sum / box[i].n, box[i].max, 100.0 * box[i].zero / box[i].n,
                 100.0 * box[i].off / box[i].n);
    logf("taa_dlss: F10 dumped set %d: kcd_dlss_{input,mv}_%d.bmp (%ux%u), kcd_dlss_output_%d.bmp (%ux%u), jitter "
         "%.3f %.3f, aa %s, motion blur %d", set, set, rw, rh, set, w, h, g_status.jitter_x, g_status.jitter_y,
         aa::name(aa::active()), sym::ptr<int>(sym::Id::CV_r_MotionBlur) ? *sym::ptr<int>(sym::Id::CV_r_MotionBlur) : -1);
    const camera_motion::Status& cm = camera_motion::status();
    logf("taa_dlss: F10 camera motion: %s, %llu frames, %llu of them at rest; near %.3f m; blur after DLSS %d",
         cm.verified ? "precise" : cm.rejected ? "the game's (rejected)" : "the game's (not verified yet)", cm.used, cm.at_rest,
         camera_motion::near_z(), motion_blur_on());
    // Jitter must keep cycling (Halton) even while a menu holds the camera still; a frozen or repeating short
    // sequence there would leave DLSS without new sub-pixel samples and shimmer.
    int count = 0;
    const game::Vec2* hist = game::jitter_history(&count);
    std::string seq;
    for (int i = count > 12 ? count - 12 : 0; i < count; ++i) {
        char b[32];
        snprintf(b, sizeof(b), " (%.2f,%.2f)", hist[i].x, hist[i].y);
        seq += b;
    }
    logf("taa_dlss: F10 jitter px, oldest first:%s; TAA frame index %u, pattern %d, DLSS frames since reset %llu",
         seq.c_str(), game::snapshot().frame_index, game::snapshot().taa_pattern, g_frames_since_reset);
}
static UINT g_tex_w, g_tex_h;

static bool make(ID3D11Device* device, UINT w, UINT h, DXGI_FORMAT format, Tex* t) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    return SUCCEEDED(device->CreateTexture2D(&d, nullptr, &t->tex)) &&
           SUCCEEDED(device->CreateShaderResourceView(t->tex, nullptr, &t->srv)) &&
           SUCCEEDED(device->CreateUnorderedAccessView(t->tex, nullptr, &t->uav));
}

static bool ensure_textures(ID3D11Device* device, UINT w, UINT h) {
    if (g_status.resources_ready && w == g_tex_w && h == g_tex_h)
        return true;
    for (Tex* t : {&g_colour, &g_depth, &g_mv, &g_out, &g_bias})
        t->release();
    bool ok = make(device, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, &g_colour) &&
              make(device, w, h, DXGI_FORMAT_R32_FLOAT, &g_depth) &&
              make(device, w, h, DXGI_FORMAT_R16G16_FLOAT, &g_mv) &&
              make(device, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, &g_out) &&
              make(device, w, h, DXGI_FORMAT_R8_UNORM, &g_bias);
    g_tex_w = w;
    g_tex_h = h;
    g_status.resources_ready = ok;
    g_reset = true;
    logf("taa_dlss: working textures %ux%u %s", w, h, ok ? "ready" : "FAILED");
    return ok;
}

// ---------------------------------------------------------------------------------------------------------

static uint64_t g_taa_draws_seen;  // TAA draws since start (render thread)

// Map fix (map_fix): on frames where the game draws no 3D scene (map, inventory, menus), there is no TAA draw and so
// no DLSS call, and Encore falls back to its own motion estimation for them. At the engine's RT_EndFrame (render
// thread, after the frame is drawn, before it is presented) such frames get a DLSS call with zero motion vectors, so
// Encore keeps using game vectors and treats the screen as still. Frames with a 3D scene are not touched.
static DWORD g_render_thread;               // thread of the TAA draws
static ID3D11DeviceContext* g_ctx;          // the immediate context of the TAA draws (AddRef'd once, kept)
ID3D11DeviceContext* context() { return g_ctx; }
static dlss::EvalInputs g_last_in;          // inputs of the last 3D frame
static bool g_have_inputs;
static bool g_taa_this_frame;
static uint64_t g_map_evals;
static bool g_history_stale;  // DLSS inference was skipped: reset its history at the next shown frame
static bool g_menu_engine_taa;  // stable menus, DLAA: the engine's TAA is on screen this frame
static bool g_menu_hold_jitter;  // stable menus, DLSS SR: jitter held at 0

static bool g_scene_last_frame;
bool scene_last_frame() { return g_scene_last_frame; }

void on_end_frame() {
    if (GetCurrentThreadId() != g_render_thread)
        return;
    g_scene_last_frame = g_taa_this_frame;
    if (g_taa_this_frame) {
        g_taa_this_frame = false;
        return;
    }
    // Native preserves the verified map-guide path. SR menus suspend FG without evaluating old scene inputs.
    // Off / SMAA 1X / FXAA have no temporal resolve and so no TAA draw on any frame: zero vectors there would freeze
    // every gameplay frame for Encore. Leave those to Encore's own motion estimation.
    if (!g_settings.map_fix || g_settings.mode != Mode::On || !g_have_inputs || !g_ctx ||
        g_last_in.render_width != g_tex_w || g_last_in.render_height != g_tex_h || requested_render_scale() < 0.999f ||
        !aa::temporal(aa::active()))
        return;
    bool ok;
    {
        d3d11::ScopedInside inside;
        StateBackup backup(g_ctx);
        const float zero[4] = {};
        g_ctx->ClearUnorderedAccessViewFloat(g_mv.uav, zero);
        dlss::EvalInputs in = g_last_in;
        in.jitter_x = in.jitter_y = 0.0f;
        in.reset = false;
        // No 3D scene: the output is never shown, only Encore's capture matters.
        const bool skip = g_settings.skip_hidden_dlaa && encore_uir::ensure_sr_passthrough();
        encore_uir::set_skip_sr_inference(skip);
        ok = dlss::evaluate(g_ctx, in);
        encore_uir::set_skip_sr_inference(false);
        if (skip) {
            ++g_status.skipped_calls;
            g_history_stale = true;  // DLSS did not see these frames
        }
    }
    if (++g_map_evals == 1 || !ok)
        logf("taa_dlss: map fix: no 3D scene, zero motion vectors handed to Encore (%s)",
             ok ? "ok" : "DLSS evaluate failed");
}

float requested_render_scale() {
    const auto& d = dlss::status();
    if (g_settings.mode != Mode::On || g_settings.output != Output::Dlss || !d.available ||
        !g_status.shaders_ready || !game::ready() || g_sr_fallback.blocks(g_settings.render_scale))
        return 1.0f;
    return g_settings.render_scale;
}

static bool g_blur_overridden;
static int g_game_blur;

bool motion_blur_on() {
    return g_game_blur > 0;
}

void on_present() {
    const float scale = requested_render_scale();
    camera_motion::on_present();
    motion_blur::on_present();
    bounced_light::on_present(scale);
    game::set_downscale(scale);
    const bool visible = g_settings.mode == Mode::On && g_settings.output == Output::Dlss && dlss::status().available;
    mip_bias::set_bias(visible && g_settings.mip_bias ? log2f(scale) + g_settings.mip_bias_offset : 0.0f);
    shadow_noise::set_active(visible && g_settings.temporal_shadow_noise);
    shadow_noise::set_coarseness(visible && g_settings.coarse_shadow_noise && scale < 0.5f
                                    ? static_cast<int>(ceilf(0.5f / scale - 0.01f)) : 1);
    // Restore the game's value once the sub-rect path is no longer requested.
    if (int* blur = sym::ptr<int>(sym::Id::CV_r_MotionBlur)) {
        // Below native the game's blur breaks in the sub-rect: ours replaces it, on or off as the game's own option.
        const bool off = scale < 0.999f;
        if (blur_switch::available()) {
            g_game_blur = *blur;
            blur_switch::set(off ? 0 : g_game_blur);
        } else if (off) {  // unknown game code: the variable itself, which the game may then save with its options
            if (!g_blur_overridden || *blur != 0)  // not 0 while overridden: just set in the game's options
                g_game_blur = *blur;
            g_blur_overridden = true;
            *blur = 0;
        } else {
            if (g_blur_overridden)
                *blur = g_game_blur;
            g_blur_overridden = false;
            g_game_blur = *blur;
        }
    }
    // Log when the game stops drawing its 3D scene (map, menus, loading) and when it resumes. On those frames there
    // is no DLSS call, so Encore has no game vectors and falls back to its own motion estimation.
    static uint64_t last_draws, presents_without;
    static bool paused;
    if (g_taa_draws_seen != last_draws) {
        if (paused)
            logf("taa_dlss: 3D scene resumed after %llu presents without it", presents_without);
        last_draws = g_taa_draws_seen;
        presents_without = 0;
        paused = false;
    } else if (++presents_without == 6 && g_settings.mode == Mode::On) {
        paused = true;  // 6 presents: about 3 real frames at 2x frame generation
        logf("taa_dlss: 3D scene stopped (map, menu or loading?); no game vectors for Encore until it resumes");
    }

    // Halton only matters when the DLAA image is what you see; with the game's SMAA 2TX on screen keep its pattern.
    static int saved_pattern = -1;
    int* p = sym::ptr<int>(sym::Id::CV_r_AntialiasingTAAPattern);
    if (!p)
        return;
    // Stable menus: the game's TAA on screen gets its own pattern back; DLSS SR holds still (0: no subsamples).
    bool force = g_settings.mode == Mode::On && g_settings.output == Output::Dlss && g_settings.force_halton &&
                 !g_menu_engine_taa;
    if (g_menu_hold_jitter && g_settings.mode == Mode::On && g_settings.output == Output::Dlss) {
        if (saved_pattern < 0) {
            saved_pattern = *p;
            logf("taa_dlss: menu background: jitter held (r_AntialiasingTAAPattern %d -> 0)", saved_pattern);
        }
        *p = 0;
    } else if (force) {
        if (saved_pattern < 0 && *p != 8) {
            saved_pattern = *p;
            logf("taa_dlss: r_AntialiasingTAAPattern %d -> 8", saved_pattern);
        }
        *p = 8;
    } else if (saved_pattern >= 0) {
        *p = saved_pattern;
        logf("taa_dlss: r_AntialiasingTAAPattern restored to %d", saved_pattern);
        saved_pattern = -1;
    }
}

// Engine bindings at the TAA draw, AddRef'd by the Get calls.
struct Bound {
    ID3D11ShaderResourceView* colour = nullptr;
    ID3D11ShaderResourceView* depth = nullptr;
    ID3D11ShaderResourceView* velocity = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    D3D11_VIEWPORT viewport{};
    ~Bound() {
        for (IUnknown* u : {static_cast<IUnknown*>(colour), static_cast<IUnknown*>(depth),
                            static_cast<IUnknown*>(velocity), static_cast<IUnknown*>(cb), static_cast<IUnknown*>(rtv)})
            if (u)
                u->Release();
    }
};

static bool fail(const char* why) {
    if (strcmp(g_status.last_error, why) != 0)
        logf("taa_dlss: falling back to engine TAA: %s", why);
    g_status.last_error = why;
    g_status.last_ok = false;
    g_have_inputs = false;
    g_reset = true;
    if (g_settings.output == Output::Dlss && g_settings.render_scale < 0.999f)
        g_sr_fallback.fail(g_settings.render_scale);
    return false;
}

static float read_float(uintptr_t base, uintptr_t offset) {
    float v;
    memcpy(&v, reinterpret_cast<const void*>(base + offset), sizeof(v));
    return v;
}

bool on_taa_draw(ID3D11DeviceContext* ctx, const d3d11::TaaShader& taa) {
    ++g_taa_draws_seen;
    if (g_settings.mode != Mode::On)
        return false;

    Bound b;
    ctx->PSGetShaderResources(taa.slot_colour, 1, &b.colour);
    ctx->PSGetShaderResources(taa.slot_depth, 1, &b.depth);
    ctx->PSGetShaderResources(taa.slot_velocity, 1, &b.velocity);
    ctx->PSGetConstantBuffers(taa.cb_slot, 1, &b.cb);
    ctx->OMGetRenderTargets(1, &b.rtv, nullptr);
    UINT nvp = 1;
    ctx->RSGetViewports(&nvp, &b.viewport);
    if (!b.colour || !b.depth || !b.velocity || !b.cb || !b.rtv || nvp == 0)
        return fail("TAA draw without the expected bindings");

    ID3D11Resource* target = nullptr;
    b.rtv->GetResource(&target);
    D3D11_TEXTURE2D_DESC td;
    static_cast<ID3D11Texture2D*>(target)->GetDesc(&td);
    target->Release();
    const UINT w = td.Width, h = td.Height;
    if (b.viewport.TopLeftX != 0 || b.viewport.TopLeftY != 0 || !(b.viewport.Width >= 1 && b.viewport.Width <= w) ||
        !(b.viewport.Height >= 1 && b.viewport.Height <= h))
        return fail("unexpected TAA viewport");
    const UINT rw = static_cast<UINT>(b.viewport.Width), rh = static_cast<UINT>(b.viewport.Height);
    const bool subnative = rw != w || rh != h;
    if (w != g_tex_w || h != g_tex_h)
        g_have_inputs = false;

    ID3D11Device* device = nullptr;
    ctx->GetDevice(&device);
    bool ready = ensure_shaders(device) && ensure_textures(device, w, h);
    device->Release();
    if (!ready)
        return fail("shader or texture setup failed");

    // Jitter: RT_RenderScene stores 2*j/(render size) in clip space at gRenDev+0xF20 (kcd-re notes/40-jitter.md).
    float jx = 0, jy = 0;
    if (uintptr_t r = sym::addr(sym::Id::gRenDev)) {
        jx = read_float(r, 0xF20) * rw * 0.5f;
        jy = read_float(r, 0xF24) * rh * 0.5f;
    }
    if (g_settings.jitter_flip_x)
        jx = -jx;
    if (g_settings.jitter_flip_y)
        jy = -jy;
    g_status.jitter_x = jx;
    g_status.jitter_y = jy;

    int* reverse = sym::ptr<int>(sym::Id::CV_r_ReverseDepth);
    g_status.reverse_depth = reverse ? *reverse : -1;
    dlss::Settings& ds = dlss::settings();
    ds.is_hdr = true;  // colour is linear (sRGB view of the SMAA output), in [0, 1]
    ds.depth_inverted = g_settings.depth_mode == 2 || (g_settings.depth_mode == 0 && g_status.reverse_depth > 0);

    // Owns the depth view for the whole pass, even if a generated frame presents meanwhile (crash fix 415fd14).
    const auto vel_depth = velocity_mask::depth_copy();
    // Reversed Z only: there the sky is exactly 0, a test the shader can trust.
    const float sky_bias = ds.depth_inverted ? g_settings.sky_bias : 0.0f;
    // The camera's motion in double precision once it has proved itself, else the engine's matrix.
    ID3D11Buffer* precise = camera_motion::matrix(ctx, b.cb, taa.reproj_offset, taa.reproj_row_major, rw, rh);
    if (!g_settings.precise_camera)
        precise = nullptr;
    // Turning on the spot is never a cut, however fast: its vectors are right (the guard zeroing them left the old
    // picture in the sky). A camera that jumped elsewhere is one: DLSS starts afresh, zero vectors alone kept up to 18%
    // of the old picture in a dark scene and took several frames to fade (tests/sky_ghost.cpp).
    const camera_motion::Step camera = camera_motion::step();
    const bool jumped = camera == camera_motion::Step::Jumped;
    const bool in_place = camera == camera_motion::Step::InPlace;  // the guard still counts, for the next frame
    static uint64_t jumps;
    if (jumped && (++jumps <= 5 || jumps % 100 == 0))
        logf("taa_dlss: the camera jumped (cut or teleport), DLSS history reset (%llu so far)", jumps);
    const float near_z = ds.depth_inverted ? camera_motion::near_z() : 0.0f;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(g_params, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
        return fail("Map failed");
    struct {
        UINT reproj_reg, row_major;
        float inv_target[2];
        UINT render[2];
        float mv_sign[2];
        float scale[2];
        UINT vel_mask;
        float cut_mv;
        float sky_depth, sky_bias, near_z, vel_step;
    } params = {precise ? 0u : taa.reproj_offset / 16, precise || taa.reproj_row_major ? 1u : 0u,
                {1.0f / w, 1.0f / h}, {rw, rh},
                {g_settings.mv_flip_x ? -1.0f : 1.0f, g_settings.mv_flip_y ? -1.0f : 1.0f},
                {static_cast<float>(rw) / w, static_cast<float>(rh) / h},
                vel_depth ? 1u : 0u, g_settings.cut_guard ? kCutMotion : 0.0f,
                ds.depth_inverted ? g_settings.sky_depth : 0.0f, sky_bias,
                g_settings.whole_strands ? near_z : 0.0f, velocity_format::promoted() ? 0.002f : 0.016f};
    static_assert(sizeof(params) == 64, "Params cbuffer");
    memcpy(m.pData, &params, sizeof(params));
    ctx->Unmap(g_params, 0);

    // Everything from here, NGX included, must leave the engine's bindings (and its cached view of them) as they
    // were: the engine's own TAA draw may run right after us.
    bool ok = false;
    {
        StateBackup backup(ctx);
        ctx->GSSetShader(nullptr, nullptr, 0);
        ctx->HSSetShader(nullptr, nullptr, 0);
        ctx->DSSetShader(nullptr, nullptr, 0);
        ctx->IASetInputLayout(nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->RSSetState(nullptr);

        bool recreated = false;
        const bool can_evaluate = dlss::ensure(ctx, rw, rh, w, h, &recreated);
        if (!can_evaluate && !subnative)
            return fail("DLSS not available (see log)");

        // 1. Colour/depth copies and full-screen motion vectors.
        ID3D11ShaderResourceView* srvs[5] = {b.colour, b.depth, b.velocity, vel_depth.Get(), hdr::excess(w, h)};
        ID3D11UnorderedAccessView* uavs[5] = {g_colour.uav, g_depth.uav, g_mv.uav, g_cut_uav,
                                              sky_bias > 0.0f ? g_bias.uav : nullptr};
        ID3D11Buffer* cbs[2] = {precise ? precise : b.cb, g_params};
        const UINT zero[4] = {};
        ctx->ClearUnorderedAccessViewUint(g_cut_uav, zero);
        const D3D11_BOX prev_box = {0, 0, 0, 4, 1, 1}, fast_box = {4, 0, 0, 8, 1, 1};
        ctx->CopySubresourceRegion(g_cut_buf, 0, 8, 0, 0, g_cut_prev, 0, &prev_box);
        ctx->CSSetShader(g_prepare_cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 5, srvs);
        ctx->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
        ctx->CSSetConstantBuffers(0, 2, cbs);
        ctx->Dispatch((rw + 7) / 8, (rh + 7) / 8, 1);
        ID3D11ShaderResourceView* null_srvs[5] = {};
        ID3D11UnorderedAccessView* null_uavs[5] = {};
        ID3D11Buffer* null_cbs[2] = {};
        ctx->CSSetShaderResources(0, 5, null_srvs);
        ctx->CSSetUnorderedAccessViews(0, 5, null_uavs, nullptr);
        ctx->CSSetConstantBuffers(0, 2, null_cbs);

        // 1b. Camera-cut guard: zero the vectors when most of the screen jumped (decided on the GPU, same frame).
        if (g_settings.cut_guard && SUCCEEDED(ctx->Map(g_cut_params, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            const UINT cp[4] = {rw, rh, in_place ? ~0u : static_cast<UINT>(kCutFraction * rw * rh),
                                static_cast<UINT>(kCutPrevMax * rw * rh)};
            memcpy(m.pData, cp, sizeof(cp));
            ctx->Unmap(g_cut_params, 0);
            ctx->CSSetShader(g_cut_cs, nullptr, 0);
            ctx->CSSetShaderResources(0, 1, &g_cut_srv);
            ctx->CSSetUnorderedAccessViews(0, 1, &g_mv.uav, nullptr);
            ctx->CSSetConstantBuffers(0, 1, &g_cut_params);
            ctx->Dispatch((rw + 7) / 8, (rh + 7) / 8, 1);
            ctx->CSSetShaderResources(0, 1, null_srvs);
            ctx->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
            ctx->CSSetConstantBuffers(0, 1, null_cbs);
            ctx->CopySubresourceRegion(g_cut_prev, 0, 0, 0, 0, g_cut_buf, 0, &fast_box);
            // Log only: read the count back a couple of frames late, never waiting on the GPU.
            ctx->CopyResource(g_cut_staging[g_cut_next], g_cut_buf);
            g_cut_staged[g_cut_next] = true;
            g_cut_next = (g_cut_next + 1) % kCutRing;
            if (g_cut_staged[g_cut_next]) {
                D3D11_MAPPED_SUBRESOURCE rb;
                if (SUCCEEDED(ctx->Map(g_cut_staging[g_cut_next], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &rb))) {
                    const UINT* c = static_cast<const UINT*>(rb.pData);
                    const UINT count = c[0], prev_fast = c[2];
                    ctx->Unmap(g_cut_staging[g_cut_next], 0);
                    g_cut_staged[g_cut_next] = false;
                    const double px = static_cast<double>(rw) * rh;
                    if (count > cp[2] && prev_fast > cp[3]) {
                        ++g_cut_kept;
                        if (g_status.frames - g_cut_kept_logged_at > 300 || g_cut_kept_logged_at == 0) {
                            logf("taa_dlss: fast camera motion, not a cut, vectors kept (%.0f%% jumped, %.0f%% already "
                                 "fast the frame before; %llu so far)",
                                 100.0 * count / px, 100.0 * prev_fast / px, g_cut_kept);
                            g_cut_kept_logged_at = g_status.frames;
                        }
                    } else if (count > cp[2]) {
                        ++g_cut_frames;
                        if (g_status.frames - g_cut_logged_at > 30 || g_cut_logged_at == 0) {
                            logf("taa_dlss: camera cut, motion vectors zeroed (%.0f%% of the screen jumped, %.0f%% "
                                 "fast the frame before; %llu so far)",
                                 100.0 * count / px, 100.0 * prev_fast / px, g_cut_frames);
                            g_cut_logged_at = g_status.frames;
                        }
                    }
                }
            }
        }

        // 2. DLAA. This NGX call is what RTX Encore reads the motion vectors and depth from.
        dlss::EvalInputs in;
        in.colour = g_colour.tex;
        in.depth = g_depth.tex;
        in.motion = g_mv.tex;
        in.bias = sky_bias > 0.0f ? g_bias.tex : nullptr;
        in.output = g_out.tex;
        in.render_width = rw;
        in.render_height = rh;
        in.jitter_x = jx;
        in.jitter_y = jy;
        in.mv_scale_x = static_cast<float>(w);  // MVs are in texture UV units
        in.mv_scale_y = static_cast<float>(h);
        // Stable menus: this frame went through the pause-menu blur (gather DOF composite, drawn before this
        // resolve) and a menu covers the scene.
        static uint64_t dof_seen;
        const uint64_t dof_now = screen_size_fix::dof_composites();
        const bool blurred = dof_now != dof_seen;
        dof_seen = dof_now;
        // The Escape menu stays below the frame-generation menu thresholds (it drew under 180 interface draws in
        // the 086dbbf session, so menu_over_scene never fired): the blur plus a sizeable interface is enough.
        // Dialogues have the same blur: their black bars and answers cover 25-38%, the Escape menu 62% (2026-12-29).
        // The fades into and out of a dialogue cover the whole screen for 0.1-0.2 s: only a menu that stays counts.
        constexpr int kMenuFrames = 30;
        static int menu_frames;
        const bool menu_like = g_settings.stable_menus && g_settings.output == Output::Dlss && blurred &&
                               (hudless::menu_over_scene() || hudless::interface_coverage() >= 0.5f);
        menu_frames = menu_like ? std::min(menu_frames + 1, kMenuFrames) : 0;
        const bool menu_bg = menu_frames >= kMenuFrames;
        if (menu_bg != g_status.menu_stabilized)
            logf("taa_dlss: pause-menu background %s", !menu_bg ? "gone, DLSS back on screen"
                                                        : subnative ? "(blurred): jitter held for DLSS"
                                                                    : "(blurred): the game's TAA on screen");
        g_status.menu_stabilized = menu_bg;
        g_menu_engine_taa = menu_bg && !subnative;
        g_menu_hold_jitter = menu_bg && subnative;
        const bool shown = g_settings.output == Output::Dlss && !g_menu_engine_taa;
        // Not shown: Encore still captures the vectors and depth from this call, the inference is skipped.
        const bool skip = !shown && g_settings.skip_hidden_dlaa && encore_uir::ensure_sr_passthrough();
        in.reset = g_reset || recreated || jumped || (g_history_stale && !skip);
        encore_uir::set_skip_sr_inference(skip);
        ok = can_evaluate && dlss::evaluate(ctx, in);
        encore_uir::set_skip_sr_inference(false);
        g_status.inference_skipped = ok && skip;
        if (ok && skip) {
            g_history_stale = true;
            ++g_status.skipped_calls;
        } else if (ok) {
            g_history_stale = false;
            g_frames_since_reset = in.reset ? 0 : g_frames_since_reset + 1;
        }
        static bool f10_was;
        const bool f10 = capture_keys_down();
        if (ok && f10 && !f10_was) {
            if (skip)
                logf("taa_dlss: F10: the DLSS image is not shown right now (inference skipped), nothing to capture");
            else
                dump_dlss_inputs(ctx, rw, rh, w, h, b.velocity);
        }
        f10_was = f10;
        if (ok) {
            if (!g_ctx) {
                g_ctx = ctx;
                g_ctx->AddRef();
            }
            g_render_thread = GetCurrentThreadId();
            g_last_in = in;
            g_have_inputs = true;
            g_taa_this_frame = true;
        }
        g_reset = !ok;

        // Keep a full-size scene on the frame that falls back or changes to native AA.
        const bool write_dlss = ok && shown;
        // The game's motion blur, on the finished picture (its own is off below 100%, see on_present).
        ID3D11ShaderResourceView* image = g_out.srv;
        if (write_dlss && subnative && !menu_bg && !in.reset && motion_blur_on()) {
            const motion_blur::Inputs mb = {g_out.srv, g_mv.srv, b.depth, b.velocity, rw, rh, w, h, near_z};
            if (ID3D11ShaderResourceView* drawn = motion_blur::draw(ctx, mb))
                image = drawn;
        }
        if (write_dlss)
            hdr::on_scene_image(image);
        else if (subnative)
            hdr::on_scene_unavailable();
        if (write_dlss || subnative) {
            D3D11_VIEWPORT full = {0, 0, static_cast<float>(w), static_cast<float>(h), 0, 1};
            ctx->OMSetRenderTargets(1, &b.rtv, nullptr);
            ctx->RSSetViewports(1, &full);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(g_writeback_vs, nullptr, 0);
            ctx->PSSetShader(write_dlss ? g_writeback_ps : g_fallback_ps, nullptr, 0);
            ID3D11ShaderResourceView* scene = write_dlss ? image : g_colour.srv;
            ctx->PSSetShaderResources(0, 1, &scene);
            if (!write_dlss)
                ctx->PSSetConstantBuffers(0, 1, &g_params);
            ctx->Draw(3, 0);
            ID3D11ShaderResourceView* null_srv = nullptr;
            ID3D11RenderTargetView* null_rtv = nullptr;
            ctx->PSSetShaderResources(0, 1, &null_srv);
            ctx->OMSetRenderTargets(1, &null_rtv, nullptr);
        }
    }  // engine state restored

    const bool dimensions_changed = g_status.render_width != rw || g_status.render_height != rh ||
                                    g_status.target_width != w || g_status.target_height != h;
    g_status.render_width = rw;
    g_status.render_height = rh;
    g_status.target_width = w;
    g_status.target_height = h;
    ui_depth::after_taa(rw, rh, w, h);
    ++g_status.frames;
    if (!ok) {
        fail("DLSS evaluate failed");
        return subnative;
    }
    if (g_sr_fallback.good_frame(subnative))
        logf("taa_dlss: trying DLSS below full resolution again");
    if (!g_status.last_ok || dimensions_changed)
        logf("taa_dlss: scene %ux%u -> %ux%u, output %s", rw, rh, w, h,
             g_settings.output == Output::Game ? "game AA" : (subnative ? "DLSS SR" : "DLAA"));
    g_status.last_ok = true;
    g_status.last_error = "";
    // Game output (or the engine's TAA behind a pause menu): let the engine's own resolve draw run as normal.
    return subnative || (g_settings.output == Output::Dlss && !g_menu_engine_taa);
}

}  // namespace kc::taa_dlss
