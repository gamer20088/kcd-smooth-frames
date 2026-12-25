#include "renderer/hdr.h"

#include <windows.h>

#include <d3dcompiler.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <mutex>

#include "core/log.h"
#include "hooks/d3d11_hooks.h"
#include "renderer/state_backup.h"

namespace kc::hdr {

static Settings g_settings;
static Status g_status;
static std::atomic<bool> g_active;
Settings& settings() { return g_settings; }
const Status& status() { return g_status; }
void set_active(bool on) { g_active = on; }
bool active() { return g_active; }

template <class T> static void rel(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

// ---- Shaders --------------------------------------------------------------------------------------------------------
// Inputs, registers and constants are those of the shipped HDRFinalScenePS (its bytecode, not the public source: the
// exposure has two forms, chosen by permutation).
static const char kExcessPS[] = R"(
cbuffer Engine : register(b0) {
    float4 ColorBalance; float4 SunCol; float4 EyeAdaptation; float4 FilmCurve; float4 BloomColor;
};
cbuffer Params : register(b13) { float Peak; float EvExposure; float2 Pad; };  // Peak: display peak / paper white
Texture2D<float4> Scene : register(t0);   SamplerState SceneS : register(s0);
Texture2D<float4> LumMap : register(t1);  SamplerState LumS : register(s1);
Texture2D<float4> Bloom : register(t2);   SamplerState BloomS : register(s2);
Texture2D<float4> Vignette : register(t7); SamplerState VignetteS : register(s7);
Texture2D<float4> SunShafts : register(t9); SamplerState SunS : register(s9);
Texture2D<float4> ToneMapped : register(t16);  // what the engine just drew
struct In { float4 pos : SV_Position; float4 tc : TEXCOORD0; float3 pad : TEXCOORD1; float4 tcs : TEXCOORD2; };
static const float kKnee = 0.45;  // linear output level where the extension starts
static const float3 kLum = float3(0.2126, 0.7152, 0.0722);

float exposure(float lum) {
    if (EvExposure > 0.5) {
        float ev = log2(lum * 3030.302979);
        ev -= (clamp(log2(lum * 10000.0 + 1.0) * 0.30103, 0.1, 5.2) - 3.0) * EyeAdaptation.z * 0.5;
        return 1.0 / (exp2(clamp(ev, EyeAdaptation.x, EyeAdaptation.y)) * 0.00012);
    }
    return min(max((1.03 - 2.0 / (2.0 + log2(lum + 1.0))) / lum, EyeAdaptation.y), EyeAdaptation.z);
}
float3 film(float3 x) {
    float4 k = FilmCurve.xyyz * float4(0.22, 0.3, 0.03, 0.002);
    float4 v = float4(x, FilmCurve.w);
    float4 r = (v * (k.x * v + k.z) + k.w) / (v * (k.x * v + k.y) + 0.06) - FilmCurve.z * 0.033333;
    return r.xyz / r.w;
}
float3 to_srgb(float3 c) { return c < 0.0031308 ? 12.92 * c : 1.055 * pow(abs(c), 1.0 / 2.4) - 0.055; }
float3 to_linear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }

float4 main(In i) : SV_Target {
    float3 T = to_linear(saturate(ToneMapped.Load(int3(i.pos.xy, 0)).rgb));
    float lum_t = dot(T, kLum);
    float3 x = lerp(Scene.Sample(SceneS, i.tcs.xy).rgb, Bloom.Sample(BloomS, i.tc.xy).rgb, saturate(BloomColor.rgb));
    x *= exposure(LumMap.Sample(LumS, i.tc.xy).x) * Vignette.Sample(VignetteS, i.tc.xy).x;
    x = max(lerp(dot(x, kLum).xxx, x, ColorBalance.w) * ColorBalance.xyz, 0.0);
    x = min(x, 60000.0);
    float3 shafts = SunShafts.Sample(SunS, i.tcs.xy).rgb;  // here: no gradients inside the branch below

    // Input level of the knee: film(xk) = kKnee is a quadratic in xk.
    float A = 0.22 * FilmCurve.x, B = 0.3 * FilmCurve.y, C = 0.03 * FilmCurve.y, D = 0.002 * FilmCurve.z;
    float w = FilmCurve.w;
    float white = (w * (A * w + C) + D) / (w * (A * w + B) + 0.06) - FilmCurve.z * 0.033333;
    float v = kKnee * white + FilmCurve.z * 0.033333;
    float qa = A * (1.0 - v), qb = C - v * B, qc = D - 0.06 * v;
    float xk = (-qb + sqrt(max(qb * qb - 4.0 * qa * qc, 0.0))) / (2.0 * qa);
    if (!(white > 0.0 && v < 1.0 && qa > 0.0 && xk > 0.0 && xk < 1000.0))
        return float4(0, 0, 0, lum_t);  // not a curve we can extend: leave the engine's image
    float3 e = 0.0;
    [branch] if (any(x > xk)) {  // most of the image is below the knee and has no excess
        float3 f = film(x);
        // Above the knee: continue with the curve's own contrast there (its log-log slope) instead of flattening out,
        // then roll off towards the display's peak.
        float slope = clamp(log(film((xk * 1.01).xxx).x / kKnee) / log(1.01), 0.2, 1.0);
        float3 y = kKnee * pow(max(x / xk, 1.0), slope);
        float s = max(0.4 * Peak, kKnee);
        float room = max(Peak - s, 1e-3);
        y = y <= s ? y : s + room * (1.0 - exp(-(y - s) / room));
        float3 gain = x > xk ? max(y / max(saturate(f), 1e-3), 1.0) : 1.0;

        // Sun shafts are screened over the tone-mapped colour: only the tone-mapped share is extended.
        float3 c = to_srgb(saturate(f));
        float3 total = c + shafts * SunCol.rgb * (1.0 - c);
        float3 share = pow(saturate(c / max(total, 1e-3)), 2.2);
        e = T * share * (gain - 1.0);
        e = e > 0.0 ? min(e, max(Peak - T, 0.0)) : 0.0;  // NaN compares false
    }
    return float4(e, lum_t);
}
)";

static const char kVS[] = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
)";

// COMPOSE: X, the final image in extended sRGB encoding. ENCODE: X -> HDR10. DIRECT: both in one pass.
static const char kOutputPS[] = R"(
Texture2D<float4> Fin : register(t0);      // F, or X for ENCODE
Texture2D<float4> Hud : register(t1);      // H
Texture2D<float>  UiAlpha : register(t2);
Texture2D<float4> Src : register(t3);      // mode 1: DLSS output; mode 2: excess
cbuffer Params : register(b0) {
    uint Mode; uint Layers; float Paper; float Peak;  // Peak: relative to Paper
    float UiGain; float SceneGain; float2 Pad;        // brightness of the interface and of the rest, on encoded values
};
static const float3 kLum = float3(0.2126, 0.7152, 0.0722);
float3 to_srgb(float3 c) { return c < 0.0031308 ? 12.92 * c : 1.055 * pow(abs(c), 1.0 / 2.4) - 0.055; }
float3 to_linear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }

float3 highlights(int2 p, float3 scene) {  // linear light above the 8-bit scene
    const float eps = 1.0 / 255.0;
    if (Mode == 1) {
        float3 s = Src.Load(int3(p, 0)).rgb;
        s = s > 0.0 ? min(s, Peak) : 0.0;  // NaN -> 0
        float3 w = saturate(s);
        return (s - w) * saturate((dot(scene, kLum) + eps) / (dot(w, kLum) + eps));
    }
    if (Mode == 2) {  // not temporally resolved: smooth the jittered edges
        float4 e = 0.0;
        uint sw, sh;
        Src.GetDimensions(sw, sh);
        [unroll] for (int j = -1; j <= 1; ++j)
            [unroll] for (int i = -1; i <= 1; ++i)
                e += Src.Load(int3(clamp(p + int2(i, j), 0, int2(sw, sh) - 1), 0)) * ((2 - abs(i)) * (2 - abs(j)) / 16.0);
        return e.rgb * saturate((dot(scene, kLum) + eps) / (e.a + eps));
    }
    return 0.0;
}
float3 compose(int2 p) {
    float3 f = Fin.Load(int3(p, 0)).rgb;
    float3 x = f;
    [branch] if (UiGain != 1.0 || SceneGain != 1.0) {
        float k = Layers ? UiAlpha.Load(int3(p, 0)) : 0.0;
        float3 ui = k > 0.0 ? max(f - (1.0 - k) * Hud.Load(int3(p, 0)).rgb, 0.0) : 0.0;  // the interface's share of F
        x = f * SceneGain + ui * (UiGain - SceneGain);
    }
    if (Mode == 0)
        return x;
    if (Mode == 1) {  // most pixels have nothing above the 8-bit image: F as it is
        [branch] if (!any(Src.Load(int3(p, 0)).rgb > 1.0))
            return x;
    }
    float3 h = Layers ? Hud.Load(int3(p, 0)).rgb : f;
    float a = Layers ? UiAlpha.Load(int3(p, 0)) : 0.0;
    float3 scene = to_linear(h);
    return x + (1.0 - a) * SceneGain * (to_srgb(scene + highlights(p, scene)) - h);
}
float3 encode(int2 p, float3 x) {
    x = max(x, 0.0);
    // Up to paper white decode as a 2.2 display does, so the SDR range looks as it does in SDR mode; the highlights
    // above it are stored with the sRGB curve.
    float3 nits = min(x <= 1.0 ? pow(x, 2.2) : pow((x + 0.055) / 1.055, 2.4), Peak) * Paper;
    nits = float3(dot(nits, float3(0.627404, 0.329283, 0.043313)), dot(nits, float3(0.069097, 0.919540, 0.011362)),
                  dot(nits, float3(0.016391, 0.088013, 0.895595)));
    float3 m = pow(saturate(nits / 10000.0), 0.1593017578125);
    float3 pq = pow((0.8359375 + 18.8515625 * m) / (1.0 + 18.6875 * m), 78.84375);
    float n = frac(52.9829189 * frac(dot(float2(p), float2(0.06711056, 0.00583715))));  // fixed pattern, < 1 step
    return pq + (n - 0.5) / 1023.0;
}
float4 main(float4 pos : SV_Position) : SV_Target {
    int2 p = int2(pos.xy);
#if defined(COMPOSE)
    return float4(compose(p), 1.0);
#elif defined(ENCODE)
    return float4(encode(p, Fin.Load(int3(p, 0)).rgb), 1.0);
#else
    return float4(encode(p, compose(p)), 1.0);
#endif
}
)";

enum { kBlobExcess, kBlobVS, kBlobCompose, kBlobEncode, kBlobDirect, kBlobs };
static ID3DBlob* g_blob[kBlobs];

bool prepare() {
    static std::mutex m;
    std::lock_guard lock(m);
    struct Src { const char* text; size_t size; const char* target; const char* define; };
    const Src src[kBlobs] = {{kExcessPS, sizeof(kExcessPS) - 1, "ps_5_0", nullptr},
                             {kVS, sizeof(kVS) - 1, "vs_5_0", nullptr},
                             {kOutputPS, sizeof(kOutputPS) - 1, "ps_5_0", "COMPOSE"},
                             {kOutputPS, sizeof(kOutputPS) - 1, "ps_5_0", "ENCODE"},
                             {kOutputPS, sizeof(kOutputPS) - 1, "ps_5_0", "DIRECT"}};
    for (int i = 0; i < kBlobs; ++i) {
        if (g_blob[i])
            continue;
        const D3D_SHADER_MACRO macros[] = {{src[i].define, "1"}, {nullptr, nullptr}};
        ID3DBlob* err = nullptr;
        const HRESULT hr = D3DCompile(src[i].text, src[i].size, "kcd_hdr", src[i].define ? macros : nullptr, nullptr,
                                      "main", src[i].target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &g_blob[i], &err);
        if (FAILED(hr))
            logf("hdr: shader %d failed 0x%08lx: %s", i, hr,
                 err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        rel(err);
        if (FAILED(hr))
            return false;
    }
    return true;
}

// ---- Resources (render thread) --------------------------------------------------------------------------------------
static ID3D11Device* g_device;  // identity of the device the objects below belong to
static ID3D11PixelShader *g_excess_ps, *g_compose_ps, *g_encode_ps, *g_direct_ps;
static ID3D11VertexShader* g_vs;
static ID3D11Buffer *g_excess_cb, *g_output_cb;

struct Target {
    ID3D11Texture2D* tex = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    UINT w = 0, h = 0;
    void release() {
        rel(srv);
        rel(rtv);
        rel(tex);
        w = h = 0;
    }
    bool ensure(ID3D11Device* dev, UINT want_w, UINT want_h) {
        if (tex && w == want_w && h == want_h)
            return true;
        release();
        D3D11_TEXTURE2D_DESC d{};
        d.Width = want_w;
        d.Height = want_h;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex)) || FAILED(dev->CreateRenderTargetView(tex, nullptr, &rtv)) ||
            FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv))) {
            release();
            return false;
        }
        w = want_w;
        h = want_h;
        return true;
    }
};
static Target g_excess, g_image;  // E; X (only while our menu is drawn)

// Per frame, cleared by present().
static bool g_have_excess, g_excess_full;            // tone mapped this frame; over the whole target (no sub-rect)
static bool g_scene_blocked;
static bool g_tonemapped, g_scene = true;            // the engine's tone mapper ran; set_scene
static ID3D11ShaderResourceView* g_dlss;             // AddRef'd
static ID3D11ShaderResourceView *g_hud, *g_ui_alpha;  // AddRef'd

static bool failed(const char* what) {
    if (++g_status.failures <= 8)
        logf("hdr: %s failed", what);
    return false;
}

static bool ensure_device(ID3D11Device* dev) {
    if (g_device == dev && g_direct_ps)
        return true;
    for (ID3D11PixelShader** p : {&g_excess_ps, &g_compose_ps, &g_encode_ps, &g_direct_ps})
        rel(*p);
    rel(g_vs);
    rel(g_excess_cb);
    rel(g_output_cb);
    g_excess.release();
    g_image.release();
    g_device = dev;
    if (!prepare())
        return false;
    auto ps = [dev](int i, ID3D11PixelShader** out) {
        return SUCCEEDED(dev->CreatePixelShader(g_blob[i]->GetBufferPointer(), g_blob[i]->GetBufferSize(), nullptr, out));
    };
    D3D11_BUFFER_DESC bd{16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_BUFFER_DESC out_bd = bd;
    out_bd.ByteWidth = 32;
    const bool ok = ps(kBlobExcess, &g_excess_ps) && ps(kBlobCompose, &g_compose_ps) && ps(kBlobEncode, &g_encode_ps) &&
                    SUCCEEDED(dev->CreateVertexShader(g_blob[kBlobVS]->GetBufferPointer(),
                                                      g_blob[kBlobVS]->GetBufferSize(), nullptr, &g_vs)) &&
                    SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_excess_cb)) &&
                    SUCCEEDED(dev->CreateBuffer(&out_bd, nullptr, &g_output_cb)) && ps(kBlobDirect, &g_direct_ps);
    logf("hdr: shaders %s", ok ? "ready" : "FAILED");
    return ok;
}

// Without a 3D scene (title, loading, map) the whole image is interface. Eased, so a single odd frame never flashes.
static float g_whole = 1.0f;  // 0 = scene, 1 = all interface
float ui_gain() { return std::pow(std::max(g_settings.ui_white, 1.0f) / std::max(g_settings.paper_white, 1.0f), 1.0f / 2.2f); }
void set_scene(bool on) { g_scene = on; }
static void end_scene_state() {
    g_whole = std::clamp(g_whole + (g_tonemapped && g_scene ? -0.125f : 0.125f), 0.0f, 1.0f);
    g_tonemapped = false;
    g_scene = true;
}

static float peak_ratio() { return std::max(g_settings.peak / std::max(g_settings.paper_white, 1.0f), 1.0f); }

// ---- Tone mapper ----------------------------------------------------------------------------------------------------
static bool contains(const void* data, SIZE_T size, const void* what, size_t n) {
    const auto* p = static_cast<const char*>(data);
    const auto* end = p + size;
    while (SIZE_T(end - p) >= n) {
        p = static_cast<const char*>(memchr(p, *static_cast<const unsigned char*>(what), SIZE_T(end - p) - n + 1));
        if (!p)
            return false;
        if (memcmp(p, what, n) == 0)
            return true;
        ++p;
    }
    return false;
}

ToneMap classify_ps(const void* code, SIZE_T size) {
    if (!code || !contains(code, size, "HDRFilmCurve", 13) || !contains(code, size, "sunshaftsMap", 13) ||
        !contains(code, size, "vignettingMap", 14))
        return ToneMap::None;
    ID3D11ShaderReflection* r = nullptr;
    if (FAILED(D3DReflect(code, size, __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(&r))))
        return ToneMap::None;
    // Every input must sit where kExcessPS reads it.
    auto texture = [r](const char* name, UINT slot) {
        D3D11_SHADER_INPUT_BIND_DESC b;
        for (UINT i = 0; SUCCEEDED(r->GetResourceBindingDesc(i, &b)); ++i)
            if (b.Type == D3D_SIT_TEXTURE && !strcmp(b.Name, name))
                return b.BindPoint == slot && b.Dimension == D3D_SRV_DIMENSION_TEXTURE2D;
        return false;
    };
    auto constant = [r](const char* name, UINT offset) {
        D3D11_SHADER_VARIABLE_DESC v;
        D3D11_SHADER_INPUT_BIND_DESC b;
        return SUCCEEDED(r->GetVariableByName(name)->GetDesc(&v)) && v.StartOffset == offset && v.Size == 16 &&
               SUCCEEDED(r->GetResourceBindingDescByName("PER_BATCH", &b)) && b.BindPoint == 0;
    };
    const bool ok = texture("baseMap", 0) && texture("lumMap", 1) && texture("bloomMap0", 2) &&
                    texture("vignettingMap", 7) && texture("sunshaftsMap", 9) && constant("HDRColorBalance", 0) &&
                    constant("SunShafts_SunCol", 16) && constant("HDREyeAdaptation", 32) &&
                    constant("HDRFilmCurve", 48) && constant("HDRBloomColor", 64);
    r->Release();
    if (!ok)
        return ToneMap::None;
    const float ev_only = 3030.302979f;  // literal of the EV exposure permutations
    return contains(code, size, &ev_only, 4) ? ToneMap::EvExposure : ToneMap::LegacyExposure;
}

static DXGI_FORMAT unorm_view(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

void after_tonemap(ID3D11DeviceContext* ctx, ToneMap kind, UINT count, UINT start, DrawFn draw) {
    if (!g_active || kind == ToneMap::None)
        return;
    g_tonemapped = true;
    if (!g_settings.highlights)
        return;
    ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    ID3D11ShaderResourceView* target_srv = nullptr;
    D3D11_TEXTURE2D_DESC td{};
    if (rtvs[0]) {
        ID3D11Resource* res = nullptr;
        rtvs[0]->GetResource(&res);
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
            tex->GetDesc(&td);
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = unorm_view(td.Format);
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (sd.Format != DXGI_FORMAT_UNKNOWN && td.SampleDesc.Count == 1 && td.ArraySize == 1 &&
                (td.BindFlags & D3D11_BIND_SHADER_RESOURCE))
                dev->CreateShaderResourceView(tex, &sd, &target_srv);
            tex->Release();
        }
        res->Release();
    }
    if (!target_srv || !ensure_device(dev) || !g_excess.ensure(dev, td.Width, td.Height)) {
        failed("tone mapping pass");
    } else {
        ID3D11BlendState* bs = nullptr;
        float factor[4];
        UINT mask, ref;
        ID3D11DepthStencilState* dss = nullptr;
        ID3D11PixelShader* ps = nullptr;
        ID3D11ClassInstance* inst[256] = {};
        UINT ninst = 256;
        ID3D11ShaderResourceView* t16 = nullptr;
        ID3D11Buffer* b13 = nullptr;
        ctx->OMGetBlendState(&bs, factor, &mask);
        ctx->OMGetDepthStencilState(&dss, &ref);
        ctx->PSGetShader(&ps, inst, &ninst);
        ctx->PSGetShaderResources(16, 1, &t16);
        ctx->PSGetConstantBuffers(13, 1, &b13);
        D3D11_VIEWPORT vp{};
        UINT nvp = 1;
        ctx->RSGetViewports(&nvp, &vp);

        const float cb[4] = {peak_ratio(), kind == ToneMap::EvExposure ? 1.0f : 0.0f, 0, 0};
        ctx->UpdateSubresource(g_excess_cb, 0, nullptr, cb, 0, 0);
        ctx->OMSetRenderTargets(1, &g_excess.rtv, nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
        ctx->OMSetDepthStencilState(nullptr, 0);
        ctx->PSSetShader(g_excess_ps, nullptr, 0);
        ctx->PSSetShaderResources(16, 1, &target_srv);
        ctx->PSSetConstantBuffers(13, 1, &g_excess_cb);
        draw(ctx, count, start);

        ctx->PSSetShaderResources(16, 1, &t16);  // before the target is bound for writing again
        ctx->PSSetConstantBuffers(13, 1, &b13);
        ctx->PSSetShader(ps, inst, ninst);
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
        ctx->OMSetBlendState(bs, factor, mask);
        ctx->OMSetDepthStencilState(dss, ref);
        for (UINT i = 0; i < ninst; ++i)
            rel(inst[i]);
        rel(bs);
        rel(dss);
        rel(ps);
        rel(t16);
        rel(b13);
        g_have_excess = true;
        g_excess_full = nvp && vp.TopLeftX == 0 && vp.TopLeftY == 0 && vp.Width >= float(td.Width) - 0.5f &&
                        vp.Height >= float(td.Height) - 0.5f;
        if (++g_status.tonemaps == 1)
            logf("hdr: tone mapper found (%s exposure), target %ux%u format %d, viewport %.0fx%.0f",
                 kind == ToneMap::EvExposure ? "EV" : "legacy", td.Width, td.Height, int(td.Format), vp.Width, vp.Height);
    }
    rel(target_srv);
    dev->Release();
    for (auto*& r : rtvs)
        rel(r);
    rel(dsv);
}

ID3D11ShaderResourceView* excess(UINT w, UINT h) {
    return g_active && g_have_excess && g_excess.w == w && g_excess.h == h ? g_excess.srv : nullptr;
}

void on_scene_image(ID3D11ShaderResourceView* dlss_output) {
    if (!g_active)
        return;
    rel(g_dlss);
    g_dlss = dlss_output;
    if (g_dlss)
        g_dlss->AddRef();
    g_scene_blocked = false;
}
void on_scene_unavailable() { g_scene_blocked = true; }

void set_layers(ID3D11ShaderResourceView* hudless, ID3D11ShaderResourceView* ui_alpha) {
    rel(g_hud);
    rel(g_ui_alpha);
    if (!g_active || !hudless || !ui_alpha)
        return;
    g_hud = hudless;
    g_ui_alpha = ui_alpha;
    g_hud->AddRef();
    g_ui_alpha->AddRef();
}

// ---- Output ---------------------------------------------------------------------------------------------------------
static bool same_size(ID3D11ShaderResourceView* srv, UINT w, UINT h) {
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    ID3D11Texture2D* tex = nullptr;
    D3D11_TEXTURE2D_DESC d{};
    if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
        tex->GetDesc(&d);
        tex->Release();
    }
    res->Release();
    return d.Width == w && d.Height == h;
}

static void pass(ID3D11DeviceContext* ctx, ID3D11PixelShader* ps, ID3D11RenderTargetView* rtv, UINT w, UINT h,
                 ID3D11ShaderResourceView* const (&srvs)[4]) {
    const D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    ID3D11ShaderResourceView* none[4] = {};
    ctx->PSSetShaderResources(0, 4, none);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->RSSetViewports(1, &vp);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetShaderResources(0, 4, srvs);
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 4, none);
    ID3D11RenderTargetView* no_rtv = nullptr;
    ctx->OMSetRenderTargets(1, &no_rtv, nullptr);
}

// Common state and constants. Mode: where the highlights come from this frame.
static UINT begin_output(ID3D11DeviceContext* ctx, UINT w, UINT h, bool layers, ID3D11ShaderResourceView** src) {
    UINT mode = 0;
    *src = nullptr;
    if (g_have_excess && !g_scene_blocked && g_settings.highlights) {
        if (g_dlss && same_size(g_dlss, w, h)) {
            mode = 1;
            *src = g_dlss;
        } else if (!g_dlss && g_excess_full && g_excess.w == w && g_excess.h == h) {
            mode = 2;
            *src = g_excess.srv;
        }
    }
    const float gain = ui_gain();
    struct { UINT mode, layers; float paper, peak, ui, scene, pad[2]; } cb = {
        mode, layers ? 1u : 0u, g_settings.paper_white, peak_ratio(), gain, 1.0f + (gain - 1.0f) * g_whole, {}};
    ctx->UpdateSubresource(g_output_cb, 0, nullptr, &cb, 0, 0);
    ctx->GSSetShader(nullptr, nullptr, 0);
    ctx->HSSetShader(nullptr, nullptr, 0);
    ctx->DSSetShader(nullptr, nullptr, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->RSSetState(nullptr);
    ctx->VSSetShader(g_vs, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &g_output_cb);
    return mode;
}

static ID3D11RenderTargetView* view_of(ID3D11Device* dev, ID3D11Texture2D* tex, D3D11_TEXTURE2D_DESC* d) {
    tex->GetDesc(d);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = unorm_view(d->Format);
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11RenderTargetView* rtv = nullptr;
    if (rd.Format == DXGI_FORMAT_UNKNOWN || FAILED(dev->CreateRenderTargetView(tex, &rd, &rtv)))
        return nullptr;
    return rtv;
}

bool write_hudless(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, OverlayFn shade) {
    if (!g_active || !g_hud)
        return false;
    d3d11::ScopedInside inside;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC d{};
    ID3D11RenderTargetView* rtv = ensure_device(dev) ? view_of(dev, dst, &d) : nullptr;
    const bool via_image = shade && rtv && g_image.ensure(dev, d.Width, d.Height);
    dev->Release();
    if (!rtv)
        return failed("HUD-less target");
    {
        StateBackup backup(ctx);
        ID3D11ShaderResourceView* src = nullptr;
        begin_output(ctx, d.Width, d.Height, false, &src);  // H in place of the final image, no interface
        ID3D11ShaderResourceView* const srvs[4] = {g_hud, nullptr, nullptr, src};
        if (via_image) {  // same steps as present() with the menu
            pass(ctx, g_compose_ps, g_image.rtv, d.Width, d.Height, srvs);
            shade(ctx, g_image.tex);
            begin_output(ctx, d.Width, d.Height, false, &src);
            ID3D11ShaderResourceView* const image[4] = {g_image.srv, nullptr, nullptr, nullptr};
            pass(ctx, g_encode_ps, rtv, d.Width, d.Height, image);
        } else {
            pass(ctx, g_direct_ps, rtv, d.Width, d.Height, srvs);
        }
    }
    rtv->Release();
    ++g_status.hudless_frames;
    return true;
}

bool present(ID3D11DeviceContext* ctx, ID3D11ShaderResourceView* final_srv, ID3D11Texture2D* back_buffer,
             OverlayFn overlay) {
    d3d11::ScopedInside inside;
    ID3D11Device* dev = nullptr;
    ctx->GetDevice(&dev);
    D3D11_TEXTURE2D_DESC d{};
    ID3D11RenderTargetView* rtv = ensure_device(dev) ? view_of(dev, back_buffer, &d) : nullptr;
    const bool via_image = overlay && rtv && g_image.ensure(dev, d.Width, d.Height);
    dev->Release();
    bool ok = rtv != nullptr;
    if (ok) {
        StateBackup backup(ctx);
        const bool layers = g_hud && same_size(g_hud, d.Width, d.Height) && same_size(g_ui_alpha, d.Width, d.Height);
        ID3D11ShaderResourceView* src = nullptr;
        const UINT mode = begin_output(ctx, d.Width, d.Height, layers, &src);
        ID3D11ShaderResourceView* const srvs[4] = {final_srv, layers ? g_hud : nullptr, layers ? g_ui_alpha : nullptr,
                                                   src};
        if (via_image) {
            pass(ctx, g_compose_ps, g_image.rtv, d.Width, d.Height, srvs);
            overlay(ctx, g_image.tex);
            begin_output(ctx, d.Width, d.Height, layers, &src);  // the menu's backend changed the state
            ID3D11ShaderResourceView* const image[4] = {g_image.srv, nullptr, nullptr, nullptr};
            pass(ctx, g_encode_ps, rtv, d.Width, d.Height, image);
        } else {
            pass(ctx, g_direct_ps, rtv, d.Width, d.Height, srvs);
        }
        ++(mode == 1 ? g_status.dlss_frames : mode == 2 ? g_status.engine_frames : g_status.flat_frames);
    } else {
        failed("output pass");
    }
    rel(rtv);
    rel(g_dlss);
    rel(g_hud);
    rel(g_ui_alpha);
    g_have_excess = g_excess_full = g_scene_blocked = false;
    end_scene_state();
    return ok;
}

}  // namespace kc::hdr
