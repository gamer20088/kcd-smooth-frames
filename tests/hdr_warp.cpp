// Offline test (software D3D11) of renderer/hdr.cpp against the game's own compiled shaders. The bytecode is the
// player's (extracted from the shader cache, not in this repository): pass its folder as argv[1].
//
//   cl /nologo /W4 /std:c++20 /EHsc /MT /DNOMINMAX /DWIN32_LEAN_AND_MEAN /Isrc tests\hdr_warp.cpp
//      src\renderer\state_backup.cpp /link d3d11.lib d3dcompiler.lib
#include "../src/renderer/hdr.cpp"

#include <DirectXPackedVector.h>

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <vector>

namespace kc {
void logf(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    printf("  log: ");
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
}
namespace d3d11 {
ScopedInside::ScopedInside() {}
ScopedInside::~ScopedInside() {}
}  // namespace d3d11
}  // namespace kc
using namespace kc;

static int g_fail, g_checks;
#define CHECK(c, ...)                               \
    do {                                            \
        ++g_checks;                                 \
        if (!(c)) {                                 \
            if (++g_fail <= 40) {                   \
                printf("FAIL line %d: ", __LINE__); \
                printf(__VA_ARGS__);                \
                printf("\n");                       \
            }                                       \
        }                                           \
    } while (0)

struct F4 { float v[4]; float& operator[](int i) { return v[i]; } float operator[](int i) const { return v[i]; } };
constexpr UINT W = 512, H = 16;
static ID3D11Device* dev;
static ID3D11DeviceContext* ctx;

struct Tex {
    ID3D11Texture2D* t = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
};
static Tex make(UINT w, UINT h, DXGI_FORMAT f, DXGI_FORMAT view, const std::function<F4(UINT, UINT)>& px = {}) {
    Tex r;
    D3D11_TEXTURE2D_DESC d{w, h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    dev->CreateTexture2D(&d, nullptr, &r.t);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = view;
    sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(r.t, &sd, &r.srv);
    D3D11_RENDER_TARGET_VIEW_DESC rd{};
    rd.Format = view;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(r.t, &rd, &r.rtv);
    if (px) {
        std::vector<uint8_t> raw(size_t(w) * h * 16);
        UINT bpp = 0;
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const F4 c = px(x, y);
                if (view == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                    bpp = 8;
                    auto* o = reinterpret_cast<uint16_t*>(&raw[(size_t(y) * w + x) * 8]);
                    for (int i = 0; i < 4; ++i) o[i] = DirectX::PackedVector::XMConvertFloatToHalf(c[i]);
                } else if (view == DXGI_FORMAT_R8_UNORM) {
                    bpp = 1;
                    raw[size_t(y) * w + x] = uint8_t(c[0] * 255 + 0.5f);
                } else {
                    bpp = 4;
                    for (int i = 0; i < 4; ++i)
                        raw[(size_t(y) * w + x) * 4 + i] = uint8_t(std::clamp(c[i], 0.0f, 1.0f) * 255 + 0.5f);
                }
            }
        ctx->UpdateSubresource(r.t, 0, nullptr, raw.data(), w * bpp, 0);
    }
    return r;
}
static std::vector<F4> read(ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    D3D11_TEXTURE2D_DESC s = d;
    s.Usage = D3D11_USAGE_STAGING;
    s.BindFlags = 0;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st;
    dev->CreateTexture2D(&s, nullptr, &st);
    ctx->CopyResource(st, t);
    D3D11_MAPPED_SUBRESOURCE m;
    ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
    std::vector<F4> out(size_t(d.Width) * d.Height);
    for (UINT y = 0; y < d.Height; ++y)
        for (UINT x = 0; x < d.Width; ++x) {
            const uint8_t* p = static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
            F4& o = out[size_t(y) * d.Width + x];
            if (d.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                for (int i = 0; i < 4; ++i)
                    o[i] = DirectX::PackedVector::XMConvertHalfToFloat(reinterpret_cast<const uint16_t*>(p)[x * 4 + i]);
            } else if (d.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                const uint32_t v = reinterpret_cast<const uint32_t*>(p)[x];
                for (int i = 0; i < 3; ++i) o[i] = float((v >> (10 * i)) & 1023) / 1023.0f;
            } else {
                for (int i = 0; i < 4; ++i) o[i] = p[x * 4 + i] / 255.0f;
            }
        }
    ctx->Unmap(st, 0);
    st->Release();
    return out;
}
static std::vector<char> file(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static float dec(float c) { return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f); }
static float enc(float c) { return c < 0.0031308f ? 12.92f * c : 1.055f * powf(c, 1 / 2.4f) - 0.055f; }
// PQ code values -> nits, BT.709 primaries.
static F4 nits709(const F4& pq) {
    float l[3];
    for (int i = 0; i < 3; ++i) {
        const float p = powf(pq[i], 1 / 78.84375f);
        l[i] = 10000.0f * powf(std::max(p - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * p), 1 / 0.1593017578125f);
    }
    return {{1.660491f * l[0] - 0.587641f * l[1] - 0.072850f * l[2],
             -0.124550f * l[0] + 1.132900f * l[1] - 0.008349f * l[2],
             -0.018151f * l[0] - 0.100579f * l[1] + 1.118730f * l[2], 0}};
}
static void STDMETHODCALLTYPE draw(ID3D11DeviceContext* c, UINT n, UINT s) { c->Draw(n, s); }

static const char kEngineVS[] = R"(
struct O { float4 pos : SV_Position; float4 tc : TEXCOORD0; float3 v : TEXCOORD1; float4 tcs : TEXCOORD2; };
O main(uint id : SV_VertexID) {
    float2 uv = float2((id << 1) & 2, id & 2);
    O o; o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); o.tc = uv.xyxy; o.v = 0; o.tcs = uv.xyxy; return o;
})";

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? std::string(argv[1]) + "/" : "";
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    CHECK(hdr::prepare(), "shaders");
    if (g_fail) return 1;

    // 1. Detection.
    struct Perm { const char* file; hdr::ToneMap kind; };
    const Perm perms[] = {{"hdrfinalsceneps_2e44e5df.dxbc", hdr::ToneMap::LegacyExposure},
                          {"hdrfinalsceneps_c094afe5.dxbc", hdr::ToneMap::EvExposure},
                          {"hdrfinalsceneps_8c3183bc.dxbc", hdr::ToneMap::EvExposure},
                          {"hdrfinalsceneps_e6e72f46.dxbc", hdr::ToneMap::EvExposure}};
    if (file(dir + perms[0].file).empty()) {
        printf("SKIP: no game bytecode in '%s'\n", dir.c_str());
        return 0;
    }
    for (const char* other : {"hdrfinalsceneps_86a55ee1.dxbc", "postaacomposites_ps_4561b6e3.dxbc"}) {
        const auto bytes = file(dir + other);
        CHECK(!bytes.empty() && hdr::classify_ps(bytes.data(), bytes.size()) == hdr::ToneMap::None, "%s taken for the tone mapper", other);
    }

    ID3DBlob* b = nullptr;
    D3DCompile(kEngineVS, sizeof(kEngineVS) - 1, 0, 0, 0, "main", "vs_5_0", 0, 0, &b, nullptr);
    ID3D11VertexShader* vs;
    dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &vs);
    D3D11_SAMPLER_DESC smp{};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = 100;
    ID3D11SamplerState* linear;
    dev->CreateSamplerState(&smp, &linear);
    ID3D11SamplerState* samplers[10];
    for (auto*& s : samplers) s = linear;
    D3D11_BUFFER_DESC cbd{256, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    ID3D11Buffer* cb;
    dev->CreateBuffer(&cbd, nullptr, &cb);
    const D3D11_VIEWPORT vp{0, 0, W, H, 0, 1};

    // Scene: exposed brightness from 0.002 to 200 along x; rows: grey, orange, blue, green, ...; last row: garbage.
    const float lum = 0.05f;
    const float tints[7][3] = {{1, 1, 1}, {1, .55f, .2f}, {.4f, .7f, 1}, {.3f, 1, .3f}, {1, .9f, .7f}, {1, .1f, .05f}, {.8f, .8f, 1}};
    auto level = [](UINT x) { return 0.002f * powf(1e5f, float(x) / (W - 1)); };
    Tex lum_t = make(1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, [&](UINT, UINT) { return F4{{lum, lum, lum, 1}}; });
    Tex white = make(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, [](UINT, UINT) { return F4{{1, 1, 1, 1}}; });
    Tex lut = make(256, 16, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM,
                   [](UINT x, UINT y) { return F4{{(x % 16) / 15.f, y / 15.f, (x / 16) / 15.f, 1}}; });

    for (const Perm& perm : perms)
        for (const F4 curve : {F4{{1, 1, 1, 4}}, F4{{0.9f, 1.2f, 0.8f, 6}}, F4{{1.6f, 0.7f, 1.2f, 2}}})
            for (const float shafts : {0.0f, 0.6f})
                for (const float peak : {1140.0f, 400.0f}) {
                    const auto code = file(dir + perm.file);
                    const hdr::ToneMap kind = hdr::classify_ps(code.data(), code.size());
                    CHECK(kind == perm.kind, "%s classified %d", perm.file, int(kind));
                    ID3D11PixelShader* ps = nullptr;
                    dev->CreatePixelShader(code.data(), code.size(), nullptr, &ps);
                    // Engine constants; exposure from the shader's own formula, so that level() is what the curve sees.
                    const float ea[4] = {kind == hdr::ToneMap::EvExposure ? -10.f : 0, kind == hdr::ToneMap::EvExposure ? 20.f : 0.01f,
                                         kind == hdr::ToneMap::EvExposure ? 0.3f : 100.f, 0};
                    float exposure;
                    if (kind == hdr::ToneMap::EvExposure) {
                        float ev = log2f(lum * 3030.302979f) - (std::clamp(log10f(lum * 10000 + 1), .1f, 5.2f) - 3) * ea[2] * .5f;
                        exposure = 1 / (exp2f(std::clamp(ev, ea[0], ea[1])) * 0.00012f);
                    } else
                        exposure = std::clamp((1.03f - 2 / (2 + log2f(lum + 1))) / lum, ea[1], ea[2]);
                    const float cbv[64] = {1, 1, 1, 1, shafts, shafts, shafts, 0, ea[0], ea[1], ea[2], 0,
                                           curve[0], curve[1], curve[2], curve[3], .1f, .1f, .1f, 0};
                    ctx->UpdateSubresource(cb, 0, nullptr, cbv, 0, 0);
                    auto scene_px = [&](UINT x, UINT y) {
                        if (y >= 14) {
                            const float bad[4] = {NAN, INFINITY, -5, 65504};
                            return F4{{bad[x % 4], bad[(x / 4) % 4], bad[(x / 16) % 4], 1}};
                        }
                        const float l = level(x) / exposure;
                        const float* t = tints[y / 2];
                        return F4{{l * t[0], l * t[1], l * t[2], 1}};
                    };
                    Tex scene = make(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, scene_px);
                    // half floats and TYPELESS target like the engine's.
                    Tex target = make(W, H, DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UNORM);
                    Tex shaft_t = make(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, [](UINT, UINT) { return F4{{.8f, .7f, .5f, 1}}; });

                    ID3D11ShaderResourceView* srv[10] = {scene.srv, lum_t.srv, scene.srv, nullptr, nullptr, nullptr, nullptr, white.srv, lut.srv, shaft_t.srv};
                    auto engine_draw = [&] {
                        ctx->ClearState();
                        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                        ctx->RSSetViewports(1, &vp);
                        ctx->VSSetShader(vs, nullptr, 0);
                        ctx->PSSetShader(ps, nullptr, 0);
                        ctx->PSSetShaderResources(0, 10, srv);
                        ctx->PSSetSamplers(0, 10, samplers);
                        ctx->PSSetConstantBuffers(0, 1, &cb);
                        ctx->OMSetRenderTargets(1, &target.rtv, nullptr);
                        ctx->Draw(3, 0);
                    };
                    hdr::settings().paper_white = 200;
                    hdr::settings().peak = peak;
                    const float P = peak / 200;

                    // 2. Off: nothing happens.
                    hdr::set_active(false);
                    engine_draw();
                    const auto sdr = read(target.t);
                    ctx->OMSetRenderTargets(1, &target.rtv, nullptr);
                    hdr::after_tonemap(ctx, kind, 3, 0, &draw);
                    CHECK(!hdr::excess(W, H), "excess while off");

                    // 3. On: the engine's image and bindings stay, the excess is sane.
                    hdr::set_active(true);
                    engine_draw();
                    hdr::after_tonemap(ctx, kind, 3, 0, &draw);
                    ID3D11PixelShader* now = nullptr;
                    ID3D11RenderTargetView* now_rtv = nullptr;
                    UINT n = 0;
                    ctx->PSGetShader(&now, nullptr, &n);
                    ctx->OMGetRenderTargets(1, &now_rtv, nullptr);
                    CHECK(now == ps && now_rtv == target.rtv, "engine bindings changed");
                    if (now) now->Release();
                    if (now_rtv) now_rtv->Release();
                    const auto T = read(target.t);
                    CHECK(!memcmp(T.data(), sdr.data(), T.size() * sizeof(F4)), "tone mapped image changed");
                    CHECK(hdr::excess(W, H) != nullptr && !hdr::excess(W, H + 1), "excess missing");
                    const auto E = read(hdr::g_excess.tex);
                    float top = 0;
                    for (UINT y = 0; y < H; ++y)
                        for (UINT x = 0; x < W; ++x)
                            for (int c = 0; c < 3; ++c) {
                                const float e = E[y * W + x][c], t = dec(T[y * W + x][c]);
                                CHECK(e >= 0 && std::isfinite(e) && t + e <= P * 1.01f, "excess %g at %u,%u", e, x, y);
                                if (y >= 13) continue;  // row 13 filters in the garbage below it, in the engine's image too
                                if (t < 0.40f && !shafts) CHECK(e < 1e-4f, "excess %g below the knee (%g) at %u,%u", e, t, x, y);
                                if (y < 2) top = std::max(top, t + e);
                                if (x) {  // never darker towards more light (8-bit steps and dithering aside)
                                    const float t0 = dec(T[y * W + x - 1][c]) , e0 = E[y * W + x - 1][c];
                                    CHECK(t + e >= (t0 + e0) * 0.955f - 0.012f, "step down %g -> %g at %u,%u c%d", t0 + e0, t + e, x, y, c);
                                    CHECK(t + e <= (t0 + e0) * 1.09f + 0.02f, "jump %g -> %g at %u,%u c%d", t0 + e0, t + e, x, y, c);
                                }
                            }
                    if (!shafts) CHECK(top > 0.8f * P, "sun reaches only %.2f of %.2f", top, P);
                    if (&perm == perms && !shafts && peak > 1000) {
                        printf("curve %.1f %.1f %.1f w%.0f, input -> SDR / HDR nits:", curve[0], curve[1], curve[2], curve[3]);
                        for (UINT x = 200; x < W; x += 39)
                            printf("  %.2f -> %.0f/%.0f", level(x), 200 * dec(T[x][0]), 200 * (dec(T[x][0]) + E[x][0]));
                        printf("\n");
                    }

                    // 4. DLSS shown: S = image + excess; the engine gets saturate(S) in 8 bits.
                    auto S_px = [&](UINT x, UINT y) {
                        F4 s;
                        for (int c = 0; c < 3; ++c) s[c] = dec(T[y * W + x][c]) + E[y * W + x][c];
                        s[3] = 1;
                        return s;
                    };
                    Tex S = make(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, S_px);
                    auto W_px = [&](UINT x, UINT y) {
                        F4 s = S_px(x, y);
                        for (int c = 0; c < 3; ++c) s[c] = enc(std::min(s[c], 1.0f));
                        return s;
                    };
                    Tex hud = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, W_px);
                    // Interface: columns 100-199 opaque white, 300-399 half transparent white.
                    auto alpha = [](UINT x) { return x >= 100 && x < 200 ? 1.0f : x >= 300 && x < 400 ? 128 / 255.0f : 0.0f; };
                    Tex ui = make(W, H, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8_UNORM, [&](UINT x, UINT) { return F4{{alpha(x), 0, 0, 0}}; });
                    Tex fin = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM, [&](UINT x, UINT y) {
                        F4 h = W_px(x, y);
                        for (int c = 0; c < 3; ++c) h[c] = std::round(h[c] * 255) / 255 * (1 - alpha(x)) + alpha(x);
                        return h;
                    });
                    Tex out = make(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM);
                    Tex hl = make(W, H, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_R10G10B10A2_UNORM);
                    hdr::on_scene_image(S.srv);
                    hdr::set_layers(hud.srv, ui.srv);
                    CHECK(hdr::write_hudless(ctx, hl.t), "write_hudless");
                    CHECK(hdr::present(ctx, fin.srv, out.t, nullptr), "present");
                    CHECK(!hdr::excess(W, H), "frame state not cleared");
                    const auto O = read(out.t), HL = read(hl.t);
                    for (UINT y = 0; y < 13; ++y)
                        for (UINT x = 0; x < W; ++x) {
                            const F4 o = nits709(O[y * W + x]), s = S_px(x, y);
                            for (int c = 0; c < 3; ++c) {
                                if (alpha(x) == 0) {
                                    CHECK(O[y * W + x][c] == HL[y * W + x][c], "HUD-less differs from the frame at %u,%u", x, y);
                                    const float code = std::round(enc(std::min(s[c], 1.0f)) * 255) / 255;
                                    const float want = 200 * (s[c] <= 1 ? powf(code, 2.2f) : std::min(s[c], P));
                                    CHECK(fabsf(o[c] - want) <= 0.02f * std::max({o[0], o[1], o[2], 10.f}) + 0.3f, "%.2f nits, wanted %.2f at %u,%u c%d", o[c], want, x, y, c);
                                } else if (alpha(x) == 1) {
                                    CHECK(fabsf(o[c] - 200) < 3, "opaque interface %.1f nits at %u,%u", o[c], x, y);
                                }
                            }
                        }

                    // 5. The engine's own image shown (no DLSS): same highlights from the excess.
                    engine_draw();
                    hdr::after_tonemap(ctx, kind, 3, 0, &draw);
                    CHECK(hdr::present(ctx, target.srv, out.t, nullptr), "present, engine image");
                    const auto G = read(out.t);
                    if (!shafts)
                        for (UINT x = 4; x < W; ++x) {
                            const float want = S_px(x, 0)[0];
                            const float got = nits709(G[x])[0] / 200;
                            if (want > 1) CHECK(fabsf(got - want) < 0.08f * want, "engine image %.2f, wanted %.2f at %u", got, want, x);
                        }

                    // 6. No scene (menus, loading): the 8-bit image at paper white; an SDR-only path never adds light.
                    CHECK(hdr::present(ctx, target.srv, out.t, nullptr), "present, no scene");
                    const auto M = read(out.t);
                    for (UINT x = 0; x < W; ++x) {
                        const float want = 200 * powf(T[x][0], 2.2f), got = nits709(M[x])[0];
                        CHECK(fabsf(got - want) < 0.02f * want + 0.3f, "menu %.1f nits, wanted %.1f at %u", got, want, x);
                    }
                    // 7. With our menu drawn on top: same result through the intermediate image.
                    CHECK(hdr::present(ctx, target.srv, out.t, [](ID3D11DeviceContext* c, ID3D11Resource*) { c->ClearState(); }), "present, menu");
                    const auto V = read(out.t);
                    for (UINT x = 0; x < W; ++x)
                        CHECK(fabsf(V[x][0] - M[x][0]) < 1.6f / 1023, "menu path differs at %u", x);
                    // 8. The live switch: off shows exactly the 8-bit image, on brings the highlights back.
                    hdr::settings().highlights = false;
                    engine_draw();
                    hdr::after_tonemap(ctx, kind, 3, 0, &draw);
                    CHECK(!hdr::excess(W, H), "excess while switched off");
                    hdr::on_scene_image(S.srv);
                    CHECK(hdr::present(ctx, target.srv, out.t, nullptr), "present, switched off");
                    const auto N = read(out.t);
                    for (UINT x = 0; x < W; ++x)
                        CHECK(fabsf(N[x][0] - M[x][0]) < 1.6f / 1023, "switched off differs from the 8-bit image at %u", x);
                    hdr::settings().highlights = true;
                    engine_draw();
                    hdr::after_tonemap(ctx, kind, 3, 0, &draw);
                    CHECK(hdr::present(ctx, target.srv, out.t, nullptr), "present, switched on again");
                    const auto Again = read(out.t);
                    for (UINT x = 0; x < W; ++x)
                        CHECK(fabsf(Again[x][0] - G[x][0]) < 1.6f / 1023, "switched on again differs at %u", x);
                    // 9. Menu brightness: only the interface changes in play; without a scene the whole image, eased.
                    hdr::settings().ui_white = 100;
                    auto play = [&] {
                        engine_draw();
                        hdr::after_tonemap(ctx, kind, 3, 0, &draw);
                        hdr::on_scene_image(S.srv);
                        hdr::set_layers(hud.srv, ui.srv);
                    };
                    for (int i = 0; i < 8; ++i) { play(); CHECK(hdr::present(ctx, fin.srv, out.t, nullptr), "present, dim menus"); }
                    play();
                    CHECK(hdr::write_hudless(ctx, hl.t), "write_hudless, dim menus");
                    CHECK(hdr::present(ctx, fin.srv, out.t, nullptr), "present, dim menus");
                    const auto D = read(out.t), DH = read(hl.t);
                    for (UINT x = 0; x < W; ++x)
                        for (int c = 0; c < 3; ++c) {
                            CHECK(fabsf(DH[x][c] - HL[x][c]) < 0.6f / 1023, "menu brightness changed the scene at %u", x);
                            if (alpha(x) == 0) CHECK(fabsf(D[x][c] - O[x][c]) < 0.6f / 1023, "menu brightness changed the scene at %u", x);
                            if (alpha(x) == 1) CHECK(fabsf(nits709(D[x])[c] - 100) < 2, "interface %.1f nits, wanted 100", nits709(D[x])[c]);
                            if (alpha(x) > 0 && alpha(x) < 1) CHECK(D[x][c] <= O[x][c] + 1.1f / 1023, "half transparent interface brighter at %u", x);
                        }
                    float last = 1e9f;
                    for (int i = 0; i < 10; ++i) {
                        CHECK(hdr::present(ctx, target.srv, out.t, nullptr), "present, dim map");
                        const float now = nits709(read(out.t)[W - 1])[0];
                        CHECK(now <= last + 0.3f && (i == 0 || now > last * 0.85f - 0.3f), "brightness jumps from %.1f to %.1f", last, now);
                        last = now;
                    }
                    const auto Q = read(out.t);
                    for (UINT x = 0; x < W; ++x)
                        CHECK(fabsf(nits709(Q[x])[0] - 0.5f * nits709(M[x])[0]) < 0.02f * nits709(M[x])[0] + 0.3f, "map %.1f nits, wanted %.1f", nits709(Q[x])[0], 0.5f * nits709(M[x])[0]);
                    hdr::settings().ui_white = 200;
                    ps->Release();
                    for (Tex* t : {&scene, &target, &shaft_t, &S, &hud, &ui, &fin, &out, &hl}) {
                        t->srv->Release(); t->rtv->Release(); t->t->Release();
                    }
                }
    printf("%s: %d checks, %d failed, module failures %llu\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail, hdr::status().failures);
    return g_fail != 0;
}
