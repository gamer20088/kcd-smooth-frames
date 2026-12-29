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
//      ..\..\src\renderer\state_backup.cpp /Fe:canary_clamp_warp.exe /link d3d11.lib d3dcompiler.lib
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
    ID3D11Texture2D* t = tex(dev, W, H, 1, DXGI_FORMAT_R8G8B8A8_TYPELESS);
    ID3D11ShaderResourceView* v = nullptr;
    D3D11_SHADER_RESOURCE_VIEW_DESC vd{DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_SRV_DIMENSION_TEXTURE2D};
    vd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(t, &vd, &v);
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
    frame();
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->PSSetShaderResources(27, 1, &v);
    kc::canary::before_draw(ctx, draw_fn, 0, 0x0c00003f, 0x5bdcfb79);
    check("sparse material: GI at t27 keeps its narrow rule", bx, by, 0xDEADBEEF);
    ctx->VSSetShaderResources(31, 1, &v);
    kc::canary::before_draw(ctx, draw_fn, 0x80000001, 0x0c00003f, 0x5bdcfb79);
    check("sparse vertex read at t31 widens the band", W, H, 0);
    ctx->VSSetShaderResources(31, 1, &none);
    ctx->PSSetShaderResources(27, 1, &none);
    ctx->PSSetShaderResources(0, 1, &v);
    frame();
    // Lighting t6 requests the narrow band, t7 widens that same job to the full texture.
    ID3D11ShaderResourceView* pair[] = {v, v};
    ctx->CSSetShaderResources(6, 2, pair);
    const auto temps = kc::canary::g_clamp.temps.size();
    kc::canary::before_dispatch(ctx, draw_fn, 3u << 6, 0x2a2a242e);
    check("lighting alias: full", W, H, 0);
    const auto& stats = kc::canary::g_consumers.at({0x2a2a242e, true});
    CHECK(stats.fills == 1 && fabs(stats.mpx * 1e6 - (W * H - sw * sh)) < 0.5,
          "lighting alias: expected one full fill, got %llu fills %.6f Mpx", stats.fills, stats.mpx);
    CHECK(kc::canary::g_clamp.temps.size() == temps, "lighting alias allocated a second scratch pair");
    frame();
    vd.Format = DXGI_FORMAT_R8G8B8A8_UINT;
    ID3D11ShaderResourceView* integer = nullptr;
    CHECK(SUCCEEDED(dev->CreateShaderResourceView(t, &vd, &integer)), "integer view");
    ctx->PSSetShaderResources(0, 1, &integer);
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kOther);
    check("integer view stays untouched", sw, sh, 0xDEADBEEF);
    ctx->PSSetShaderResources(0, 1, &v);
    kc::canary::before_draw(ctx, draw_fn, 0, 1, kNearPs);
    check("UNORM after integer", bx, by, 0xDEADBEEF);
    if (integer) integer->Release();
    v->Release();
    t->Release();
    kc::game::t_native = native;
}

// Reuse one device and one lighting input per output size across live quality changes.
static void resize_lighting(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    using namespace kc;
    ctx->ClearState();
    struct Size { UINT w, h; };
    for (auto [w, h] : {Size{1920, 1080}, Size{3840, 2160}, Size{3440, 1440}, Size{1919, 1079}}) {
        game::t_native = {float(w), float(h)};
        auto* t = tex(dev, w, h, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
        ID3D11ShaderResourceView* v = nullptr;
        dev->CreateShaderResourceView(t, nullptr, &v);
        ctx->CSSetShaderResources(6, 1, &v);
        for (float scale : {2.f / 3, .58f, 1.f, .5f, 1.f / 3}) {
            const UINT sw = UINT(w * scale), sh = UINT(h * scale);
            game::t_scale = {float(sw) / w, float(sh) / h};
            canary::on_taa_draw();
            canary::on_present();
            const auto pixel = [](UINT x, UINT y) { return 0xff000000u | (y << 12) | x; };
            std::vector<uint32_t> data(size_t(w) * h, 0xdeadbeef);
            for (UINT y = 0; y < sh; ++y)
                for (UINT x = 0; x < sw; ++x)
                    data[y * w + x] = pixel(x, y);
            ctx->UpdateSubresource(t, 0, nullptr, data.data(), w * 4, 0);
            canary::before_dispatch(ctx, draw_fn, 1u << 6, 0x2a2a242e);
            const auto result = read(dev, ctx, t, 0);
            int bad = 0;
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    const auto want = x < sw + 64 && y < sh + 64
                                          ? pixel(std::min(x, sw - 1), std::min(y, sh - 1)) : 0xdeadbeef;
                    bad += result[y * w + x] != want;
                }
            CHECK(!bad, "%ux%u at %ux%u: %d wrong lighting texels", w, h, sw, sh, bad);
            CHECK(canary::g_clamp.temps.size() == 1, "%ux%u: %zu scratch pairs retained", w, h,
                  canary::g_clamp.temps.size());
        }
        ctx->ClearState();
        v->Release();
        t->Release();
    }
}

// Queue two mips at the cache limit without submitting a potentially dangling RTV to D3D.
static void cache_boundary(ID3D11Device* dev) {
    using namespace kc::canary;
    flush_views();
    auto* t = tex(dev, 64, 36, 2, DXGI_FORMAT_R8G8B8A8_UNORM);
    D3D11_TEXTURE2D_DESC td;
    t->GetDesc(&td);
    for (UINT i = 0; i < 256; ++i) {
        auto* other = tex(dev, 1, 1, 1, td.Format);
        view_for(dev, other, td.Format, 0, false);
        other->Release();
    }
    std::vector<ClampFill::Job> jobs;
    for (UINT m = 0; m < 2; ++m) {
        ClampFill::Job j{};
        CHECK(make_job(dev, t, td, td.Format, m, 64 >> m, 36 >> m, 32 >> m, 18 >> m, false, false, jobs, &j),
              "queue mip %u", m);
        jobs.push_back(j);
    }
    for (const auto& j : jobs)
        CHECK(g_views.contains({t, j.mip, td.Format}), "cache released queued mip %u", j.mip);
    flush_views();
    t->Release();
}

// Model an aligned pool of material views. Only compare identities, never dereference.
static void material_cache() {
    using namespace kc::canary;
    const auto view = [](uintptr_t i) {
        return reinterpret_cast<ID3D11ShaderResourceView*>(0x1000000 + 256 * i);
    };
    for (UINT i = 0; i < 2000; ++i)
        not_screen_slot(view(i)) = view(i);
    unsigned hits = 0;
    for (UINT i = 0; i < 2000; ++i)
        hits += is_material(view(i));
    CHECK(hits >= 1800, "material cache kept %u of 2000 identities", hits);
    forget_view(view(5));
    CHECK(!is_material(view(5)) && is_material(view(6)), "a new view keeps its freed predecessor's entry");
    for (UINT i = 0; i < 64; ++i)
        forget_materials(i * std::size(g_not_screen) / 64, std::size(g_not_screen) / 64);
    hits = 0;
    for (UINT i = 0; i < 2000; ++i)
        hits += is_material(view(i));
    CHECK(!hits, "%u entries survive a full round of the recheck", hits);
}

// A material is looked at once, not once a frame; a screen texture whose view reuses a material's address is filled.
static void material_memory(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    using namespace kc::canary;
    ID3D11Texture2D *mt = tex(dev, 16, 16, 1, DXGI_FORMAT_R8G8B8A8_UNORM), *st = tex(dev, 64, 36, 1, DXGI_FORMAT_R8G8B8A8_UNORM);
    ID3D11ShaderResourceView *m = nullptr, *none = nullptr;
    dev->CreateShaderResourceView(mt, nullptr, &m);
    const auto next_frame = [] { on_taa_draw(), on_present(); };
    next_frame();
    ctx->PSSetShaderResources(0, 1, &m);
    unsigned looked = 0;
    for (int f = 0; f < 64; ++f) {
        before_draw(ctx, draw_fn, 0, 1);
        looked += g_inputs.contains(m);
        next_frame();
    }
    CHECK(looked >= 1 && looked <= 3, "material looked up in %u of 64 frames", looked);
    before_draw(ctx, draw_fn, 0, 1);
    next_frame();
    ctx->PSSetShaderResources(0, 1, &none);
    ctx->Flush();
    CHECK(m->Release() == 0, "the clamp keeps a reference on a material view");
    ID3D11ShaderResourceView* s = nullptr;
    dev->CreateShaderResourceView(st, nullptr, &s);
    not_screen_slot(s) = s;  // as left behind by a freed material view at this address
    forget_view(s);
    ctx->PSSetShaderResources(0, 1, &s);
    before_draw(ctx, draw_fn, 0, 1);
    CHECK(g_frame.fills == 1, "screen texture at a freed material's address: %u fills", g_frame.fills);
    ctx->PSSetShaderResources(0, 1, &none);
    next_frame();
    s->Release(), mt->Release(), st->Release();
}

int main() {
    material_cache();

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
    resize_lighting(dev, ctx);
    material_memory(dev, ctx);
    cache_boundary(dev);
    printf(g_fail ? "canary_clamp_warp: %d FAILED\n" : "canary_clamp_warp: all checks passed (shared backup, 4 fills, "
                                                       "mip chain, state restored)\n",
           g_fail);
    return g_fail ? 1 : 0;
}
