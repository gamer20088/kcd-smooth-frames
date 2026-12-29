// Offline test (software D3D11) of canary.cpp's edge clamp with one engine-state backup shared by all fills of a
// draw: two screen inputs bound to one engine draw, one of them a mip chain (a fill copies from mip m+1 right after
// mip m was the bound target). Checks:
//   - every texel outside the sub-rect is the clamp-to-edge value of the sub-rect (band 1.0: whole texture), on
//     every mip; texels inside are untouched;
//   - the engine's state (targets, shader inputs, shaders, viewport, scissor, blend) is exactly as before;
//   - fill count and the per-consumer statistics.
//
// x64 developer prompt, from build\test:
//   cl /nologo /W4 /std:c++20 /EHsc /MT /DNOMINMAX /DWIN32_LEAN_AND_MEAN /I..\..\src ..\..\tests\canary_clamp_warp.cpp
//      /Fe:canary_clamp_warp.exe /link d3d11.lib d3dcompiler.lib
#include "../src/renderer/canary.cpp"

#include <cstdarg>
#include <cstdio>

namespace kc {
void logf(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    printf("  log: ");
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
}
namespace game {
static Vec2 t_native{64, 36}, t_scale{0.5f, 0.5f};
Vec2 current_downscale() { return t_scale; }
Vec2 native_size() { return t_native; }
}  // namespace game
namespace taa_dlss {
static Settings t_settings;
static Status t_status;
Settings& settings() { return t_settings; }
const Status& status() { return t_status; }
}  // namespace taa_dlss
namespace gpu_timing {
static int t_begin, t_end;
void fill_begin(ID3D11DeviceContext*) { ++t_begin; }
void fill_end(ID3D11DeviceContext*) { ++t_end; }
}  // namespace gpu_timing
}  // namespace kc

static int g_fail;
#define CHECK(c, ...)                                   \
    do {                                                \
        if (!(c)) {                                     \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
            ++g_fail;                                   \
        }                                               \
    } while (0)

static void STDMETHODCALLTYPE draw_fn(ID3D11DeviceContext* c, UINT n, UINT s) { c->Draw(n, s); }

static ID3D11Texture2D* tex(ID3D11Device* dev, UINT w, UINT h, UINT mips, DXGI_FORMAT f) {
    D3D11_TEXTURE2D_DESC d{w, h, mips, 1, f, {1, 0}, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
    ID3D11Texture2D* t = nullptr;
    dev->CreateTexture2D(&d, nullptr, &t);
    return t;
}

// Reads one mip of a 4-byte-per-texel texture back as uint32 per texel.
static std::vector<uint32_t> read(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* t, UINT mip) {
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    const UINT w = std::max(1u, d.Width >> mip), h = std::max(1u, d.Height >> mip);
    D3D11_TEXTURE2D_DESC s{w, h, 1, 1, d.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    ID3D11Texture2D* st = nullptr;
    dev->CreateTexture2D(&s, nullptr, &st);
    ctx->CopySubresourceRegion(st, 0, 0, 0, 0, t, D3D11CalcSubresource(mip, 0, d.MipLevels), nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    ctx->Map(st, 0, D3D11_MAP_READ, 0, &m);
    std::vector<uint32_t> v(size_t(w) * h);
    for (UINT y = 0; y < h; ++y)
        memcpy(&v[size_t(y) * w], static_cast<const char*>(m.pData) + y * m.RowPitch, w * 4);
    ctx->Unmap(st, 0);
    st->Release();
    return v;
}

static void upload(ID3D11DeviceContext* ctx, ID3D11Texture2D* t, UINT mip, UINT mips, UINT w, UINT h,
                   uint32_t (*f)(UINT, UINT, UINT)) {
    std::vector<uint32_t> v(size_t(w) * h);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            v[size_t(y) * w + x] = f(x, y, mip);
    ctx->UpdateSubresource(t, D3D11CalcSubresource(mip, 0, mips), nullptr, v.data(), w * 4, 0);
}

// Inside the sub-rect: a distinct pattern per texel; outside: stale garbage.
static UINT g_sw[4], g_sh[4];
static uint32_t pattern(UINT x, UINT y, UINT mip) {
    if (x >= g_sw[mip] || y >= g_sh[mip])
        return 0xDEADBEEF;
    return 0xFF000000u | (mip << 20) | (y << 10) | x;  // A=1, distinct and exact in R8G8B8A8_UNORM / R32_UINT bits
}

static void check_clamped(const char* name, const std::vector<uint32_t>& v, UINT w, UINT h, UINT sw, UINT sh, UINT mip,
                          bool float32) {
    int bad = 0;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const uint32_t want = pattern(std::min(x, sw - 1), std::min(y, sh - 1), mip);
            uint32_t got = v[size_t(y) * w + x];
            if (float32) {  // R32_FLOAT holds float(pattern)
                float fv;
                memcpy(&fv, &got, 4);
                got = static_cast<uint32_t>(fv);
            }
            const uint32_t want_cmp = float32 ? static_cast<uint32_t>(static_cast<float>(want)) : want;
            if (got != want_cmp && bad++ < 3)
                printf("  %s mip %u (%u,%u): got %08x want %08x\n", name, mip, x, y, got, want_cmp);
        }
    CHECK(bad == 0, "%s mip %u: %d texels wrong", name, mip, bad);
}

// clamp_rules.h in use: narrow band, no fill, a wider need after a narrow one.
static void rules(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    const auto native = kc::game::t_native;
    kc::game::t_native = {640, 360};
    const UINT W = 640, H = 360, sw = 320, sh = 180, bx = sw + kc::canary::kNearBand, by = sh + kc::canary::kNearBand;
    g_sw[0] = sw, g_sh[0] = sh;
    ID3D11Texture2D* t = tex(dev, W, H, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D11ShaderResourceView* v = nullptr;
    dev->CreateShaderResourceView(t, nullptr, &v);
    ctx->PSSetShaderResources(0, 1, &v);
    // wide: the band that must hold the edge (0: none). beyond: what must be outside it.
    const auto check = [&](const char* name, UINT x1, UINT y1, uint32_t beyond) {
        const auto px = read(dev, ctx, t, 0);
        int bad = 0;
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x)
                bad += px[size_t(y) * W + x] !=
                       (x < x1 && y < y1 ? pattern(std::min(x, sw - 1), std::min(y, sh - 1), 0) : beyond);
        CHECK(!bad, "%s: %d texels wrong", name, bad);
    };
    const auto frame = [&]() {
        kc::canary::on_taa_draw();
        kc::canary::on_present();
        kc::canary::on_taa_draw();
        kc::canary::on_present();
        upload(ctx, t, 0, 1, W, H, pattern);
    };
    const uint32_t kNearPs = 0xa27a34bb, kNonePs = 0x19ba4f25, kOther = 0x1234;
    frame();
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kNonePs);
    check("own pixel: no fill", sw, sh, 0xDEADBEEF);
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kNearPs);
    check("near", bx, by, 0xDEADBEEF);
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kNonePs);
    check("near, then own pixel", bx, by, 0xDEADBEEF);
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kOther);
    check("near, then unknown shader", W, H, 0);
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kNearPs);
    check("unknown shader, then near", W, H, 0);
    frame();
    kc::canary::before_draw(ctx, draw_fn, 1, 1, kNearPs);
    ctx->VSSetShaderResources(0, 1, &v);
    kc::canary::before_draw(ctx, draw_fn, 1, 1, kNearPs);
    check("the vertex shader reads it too: full", W, H, 0);
    ID3D11ShaderResourceView* none = nullptr;
    ctx->VSSetShaderResources(0, 1, &none);
    kc::game::t_native = native;
}

int main() {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx))) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    const UINT W = 64, H = 36;
    // Sub-rect per mip as canary computes it for the clamp: floor(size * 0.5 + 0.05).
    for (UINT m = 0; m < 3; ++m) {
        g_sw[m] = UINT(floorf(float(W >> m) * 0.5f + 0.05f));
        g_sh[m] = UINT(floorf(float(H >> m) * 0.5f + 0.05f));
    }
    g_sw[3] = g_sw[0];
    g_sh[3] = g_sh[0];

    // Input A: R32_FLOAT, one mip (float values of the pattern). Input B: R8G8B8A8_UNORM with 3 mips.
    ID3D11Texture2D* a = tex(dev, W, H, 1, DXGI_FORMAT_R32_FLOAT);
    ID3D11Texture2D* b = tex(dev, W, H, 3, DXGI_FORMAT_R8G8B8A8_UNORM);
    {
        std::vector<float> fa(size_t(W) * H);
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x)
                fa[size_t(y) * W + x] = (x < g_sw[0] && y < g_sh[0]) ? static_cast<float>(pattern(x, y, 0)) : -1.0f;
        ctx->UpdateSubresource(a, 0, nullptr, fa.data(), W * 4, 0);
    }
    for (UINT m = 0; m < 3; ++m)
        upload(ctx, b, m, 3, W >> m, H >> m, pattern);
    ID3D11ShaderResourceView *sa = nullptr, *sb = nullptr;
    dev->CreateShaderResourceView(a, nullptr, &sa);
    dev->CreateShaderResourceView(b, nullptr, &sb);

    // The engine's state at its draw.
    ID3D11Texture2D* et = tex(dev, W, H, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D11RenderTargetView* ertv = nullptr;
    dev->CreateRenderTargetView(et, nullptr, &ertv);
    ID3DBlob* blob = nullptr;
    const char kPs[] = "float4 main(float4 p:SV_Position):SV_Target{return 1;}";
    D3DCompile(kPs, sizeof(kPs) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &blob, nullptr);
    ID3D11PixelShader* eps = nullptr;
    dev->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &eps);
    blob->Release();
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].RenderTargetWriteMask = 0xF;
    ID3D11BlendState* eblend = nullptr;
    dev->CreateBlendState(&bd, &eblend);
    ctx->OMSetRenderTargets(1, &ertv, nullptr);
    ID3D11ShaderResourceView* in[2] = {sa, sb};
    ctx->PSSetShaderResources(0, 2, in);
    ctx->PSSetShader(eps, nullptr, 0);
    const float factor[4] = {0.1f, 0.2f, 0.3f, 0.4f};
    ctx->OMSetBlendState(eblend, factor, 0xFF00FF00);
    const D3D11_VIEWPORT evp = {0, 0, 32, 18, 0, 1};
    ctx->RSSetViewports(1, &evp);
    const D3D11_RECT esc = {1, 2, 30, 17};
    ctx->RSSetScissorRects(1, &esc);

    // Arm the canary: a frame with a TAA draw, then the next frame starts.
    kc::canary::on_taa_draw();
    kc::canary::on_present();
    CHECK(kc::canary::status().active && kc::canary::status().clamping, "clamp active at 50%%");

    kc::canary::before_draw(ctx, draw_fn, 0, 0x3, 0x1234ABCD);

    // Engine state restored.
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;
    ctx->OMGetRenderTargets(1, &rtv, &dsv);
    CHECK(rtv == ertv && !dsv, "render target restored");
    ID3D11ShaderResourceView* got[2] = {};
    ctx->PSGetShaderResources(0, 2, got);
    CHECK(got[0] == sa && got[1] == sb, "shader inputs restored");
    ID3D11PixelShader* ps = nullptr;
    ctx->PSGetShader(&ps, nullptr, nullptr);
    CHECK(ps == eps, "pixel shader restored");
    ID3D11BlendState* bs = nullptr;
    float f[4];
    UINT mask = 0;
    ctx->OMGetBlendState(&bs, f, &mask);
    CHECK(bs == eblend && mask == 0xFF00FF00 && f[2] == 0.3f, "blend state restored");
    D3D11_VIEWPORT vp;
    UINT nvp = 1;
    ctx->RSGetViewports(&nvp, &vp);
    CHECK(nvp == 1 && vp.Width == 32 && vp.Height == 18, "viewport restored");
    D3D11_RECT sc;
    UINT nsc = 1;
    ctx->RSGetScissorRects(&nsc, &sc);
    CHECK(nsc == 1 && sc.left == 1 && sc.bottom == 17, "scissor restored");
    for (IUnknown* u : {static_cast<IUnknown*>(rtv), static_cast<IUnknown*>(got[0]), static_cast<IUnknown*>(got[1]),
                        static_cast<IUnknown*>(ps), static_cast<IUnknown*>(bs)})
        if (u)
            u->Release();

    // Contents: clamp to edge outside, untouched inside, every mip.
    check_clamped("R32_FLOAT", read(dev, ctx, a, 0), W, H, g_sw[0], g_sh[0], 0, true);
    for (UINT m = 0; m < 3; ++m)
        check_clamped("RGBA8 chain", read(dev, ctx, b, m), W >> m, H >> m, g_sw[m], g_sh[m], m, false);

    // Counters: 1 + 3 fills this frame, timed as one batch.
    kc::canary::on_present();
    CHECK(kc::canary::status().fills == 4, "4 fills (got %u)", kc::canary::status().fills);
    CHECK(kc::gpu_timing::t_begin == 1 && kc::gpu_timing::t_end == 1, "fills timed (%d/%d)", kc::gpu_timing::t_begin,
          kc::gpu_timing::t_end);
    const auto it = kc::canary::g_consumers.find({0x1234ABCD, false});
    CHECK(it != kc::canary::g_consumers.end() && it->second.fills == 4, "consumer statistics");

    rules(dev, ctx);
    printf(g_fail ? "canary_clamp_warp: %d FAILED\n" : "canary_clamp_warp: all checks passed (shared backup, 4 fills, "
                                                       "mip chain, state restored)\n",
           g_fail);
    return g_fail ? 1 : 0;
}
