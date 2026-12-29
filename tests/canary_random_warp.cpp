// Software D3D11: the edge clamp under random draws and dispatches (material and screen inputs, mips, two views of one
// texture, unused slots, views released and recreated within a frame). Prints one hash of all textures, the bindings
// and the fill counters per frame, so two versions of canary.cpp can be compared: the output must be identical.
// Fails by itself if a view's reference count is not what it was. Build with /I<src>, plus gpu_timing and state_backup.
#include "renderer/canary.cpp"

#include <cstdarg>
#include <cstdio>
#include <random>
namespace kc {
void logf(const char*, ...) {}
namespace game {
static Vec2 t_scale{2.0f / 3, 2.0f / 3};
Vec2 current_downscale() { return t_scale; }
Vec2 native_size() { return {96, 54}; }
}  // namespace game
namespace taa_dlss {
static Settings t_settings;
static Status t_status;
Settings& settings() { return t_settings; }
const Status& status() { return t_status; }
}  // namespace taa_dlss
}  // namespace kc
static void STDMETHODCALLTYPE draw_fn(ID3D11DeviceContext* c, UINT n, UINT s) { c->Draw(n, s); }
static uint64_t g_h;
static void mix(const void* p, size_t n) {
    for (size_t i = 0; i < n; ++i) g_h = (g_h ^ static_cast<const uint8_t*>(p)[i]) * 1099511628211ull;
}
static ULONG refs(IUnknown* u) { u->AddRef(); return u->Release(); }
int main() {
    ID3D11Device* dev;
    ID3D11DeviceContext* ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)))
        return 1;
    std::mt19937 rng(7);
    auto rnd = [&](int n) { return int(rng() % unsigned(n)); };
    constexpr int kT = 14, kM = 40;
    const DXGI_FORMAT fm[4] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT,
                               DXGI_FORMAT_R16G16_FLOAT};
    ID3D11Texture2D *t[kT], *st[kT], *mt[kM];
    ID3D11ShaderResourceView *s[kT], *s2[kT], *m[kM];
    ID3D11RenderTargetView* r[kT][2] = {};
    UINT mips[kT];
    std::vector<uint8_t> noise(96 * 54 * 8 + 64);
    for (auto& b : noise) b = uint8_t(rng() & 0x3f);
    for (int i = 0; i < kT; ++i) {
        mips[i] = i % 3 ? 1 : 2;
        const UINT w = i % 4 == 3 ? 48 : 96, h = w * 9 / 16;
        D3D11_TEXTURE2D_DESC d{w, h, mips[i], 1, fm[i % 4], {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, 0};
        dev->CreateTexture2D(&d, nullptr, &t[i]);
        for (UINT k = 0; k < mips[i]; ++k) {
            ctx->UpdateSubresource(t[i], k, nullptr, noise.data() + i, w * 8, 0);
            D3D11_RENDER_TARGET_VIEW_DESC rd{};
            rd.Format = d.Format, rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D, rd.Texture2D.MipSlice = k;
            dev->CreateRenderTargetView(t[i], &rd, &r[i][k]);
        }
        dev->CreateShaderResourceView(t[i], nullptr, &s[i]);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = d.Format, sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, sd.Texture2D.MipLevels = 1;
        dev->CreateShaderResourceView(t[i], &sd, &s2[i]);
        d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        dev->CreateTexture2D(&d, nullptr, &st[i]);
    }
    D3D11_TEXTURE2D_DESC md{16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                            D3D11_BIND_SHADER_RESOURCE, 0, 0};
    for (int i = 0; i < kM; ++i) {
        dev->CreateTexture2D(&md, nullptr, &mt[i]);
        dev->CreateShaderResourceView(mt[i], nullptr, &m[i]);
    }
    const char vs[] = "float4 main(uint i:SV_VertexID):SV_Position{return float4(float2((i<<1)&2,i&2)*float2(2,-2)+"
                      "float2(-1,1),0,1);}";
    const char ps[] = "Texture2D a:register(t0);Texture2D b:register(t3);float4 main(float4 p:SV_Position):SV_Target{"
                      "int3 q=int3(p.xy*1.4,0);return frac(a.Load(q)*.6+b.Load(q+int3(3,2,0))*.5+.13);}";
    ID3DBlob *a, *b;
    D3DCompile(vs, sizeof vs - 1, 0, 0, 0, "main", "vs_5_0", 0, 0, &a, 0);
    D3DCompile(ps, sizeof ps - 1, 0, 0, 0, "main", "ps_5_0", 0, 0, &b, 0);
    ID3D11VertexShader* v;
    ID3D11PixelShader* p;
    dev->CreateVertexShader(a->GetBufferPointer(), a->GetBufferSize(), 0, &v);
    dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), 0, &p);
    ctx->VSSetShader(v, 0, 0);
    ctx->PSSetShader(p, 0, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    int bad = 0;
    unsigned long long fills = 0;
    for (int f = 0; f < 120; ++f) {
        if (f % 40 == 39) kc::game::t_scale = {0.5f, 0.5f};
        if (f % 40 == 20) kc::game::t_scale = {1, 1};
        if (f % 40 == 25) kc::game::t_scale = {2.0f / 3, 2.0f / 3};
        g_h = 14695981039346656037ull;
        for (int i = 0; i < 150; ++i) {
            const int w = rnd(kT), k = rnd(int(mips[w]));
            const bool compute = rnd(8) == 0;
            ID3D11ShaderResourceView* none[8] = {};
            ctx->PSSetShaderResources(0, 8, none);
            ctx->VSSetShaderResources(0, 8, none);
            ctx->CSSetShaderResources(0, 8, none);
            if (rnd(3)) {
                kc::canary::on_set_targets(1, &r[w][k], nullptr);
                ctx->OMSetRenderTargets(1, &r[w][k], nullptr);
                const float dw = kc::game::t_scale.x * float((w % 4 == 3 ? 48 : 96) >> k);
                const D3D11_VIEWPORT vp{0, 0, floorf(dw + .05f), floorf(dw * 9 / 16 + .05f), 0, 1};
                ctx->RSSetViewports(1, &vp);
            }
            ID3D11RenderTargetView* cur = nullptr;
            ctx->OMGetRenderTargets(1, &cur, nullptr);
            ID3D11Resource* out = nullptr;
            if (cur) cur->GetResource(&out), out->Release(), cur->Release();
            ID3D11ShaderResourceView *in[8], *vin[8];
            auto pick = [&]() -> ID3D11ShaderResourceView* {
                const int q = rnd(10), x = rnd(kT);
                if (q == 0) return nullptr;
                if (q < 6) return m[rnd(kM)];
                return t[x] == out ? nullptr : q < 8 ? s[x] : s2[x];
            };
            for (auto& x : in) x = pick();
            for (auto& x : vin) x = pick();
            const uint32_t pm = rnd(12) == 0 ? ~0u : 0x9u | unsigned(rnd(256)), vm = rnd(3) ? 0 : unsigned(rnd(256));
            if (compute) {
                ctx->CSSetShaderResources(0, 8, in);
                kc::canary::before_dispatch(ctx, draw_fn, pm, unsigned(i));
            } else {
                ctx->PSSetShaderResources(0, 8, in);
                ctx->VSSetShaderResources(0, 8, vin);
                kc::canary::before_draw(ctx, draw_fn, vm, pm, unsigned(i));
                ID3D11ShaderResourceView *g[8], *gv[8];
                ctx->PSGetShaderResources(0, 8, g);
                ctx->VSGetShaderResources(0, 8, gv);
                for (int z = 0; z < 8; ++z) {
                    bad += g[z] != in[z] || gv[z] != vin[z];
                    if (g[z]) g[z]->Release();
                    if (gv[z]) gv[z]->Release();
                }
                ctx->Draw(3, 0);
            }
            if (rnd(6) == 0) {  // stream a material out and another in, perhaps at the same address
                const int x = rnd(kM);
                ctx->PSSetShaderResources(0, 8, none), ctx->VSSetShaderResources(0, 8, none);
                ctx->CSSetShaderResources(0, 8, none);
                m[x]->Release(), mt[x]->Release();
                dev->CreateTexture2D(&md, nullptr, &mt[x]);
                dev->CreateShaderResourceView(mt[x], nullptr, &m[x]);
                kc::canary::forget_view(m[x]);  // as the CreateShaderResourceView hook does
            }
        }
        ID3D11ShaderResourceView* none[8] = {};
        ctx->PSSetShaderResources(0, 8, none), ctx->VSSetShaderResources(0, 8, none);
        ctx->CSSetShaderResources(0, 8, none);
        kc::canary::on_taa_draw();
        kc::canary::on_present();
        for (auto* x : s) bad += refs(x) != 1;
        for (auto* x : s2) bad += refs(x) != 1;
        for (auto* x : m) bad += refs(x) != 1;
        const kc::canary::Status& cs = kc::canary::status();
        fills += cs.fills;
        mix(&cs.fills, 4), mix(&cs.skipped, sizeof cs.skipped), mix(&cs.clamp_mpx, sizeof cs.clamp_mpx);
        for (int i = 0; i < kT; ++i) {
            ctx->CopyResource(st[i], t[i]);
            for (UINT k = 0; k < mips[i]; ++k) {
                D3D11_MAPPED_SUBRESOURCE mm;
                ctx->Map(st[i], k, D3D11_MAP_READ, 0, &mm);
                const UINT w = (i % 4 == 3 ? 48 : 96) >> k, h = ((i % 4 == 3 ? 27 : 54)) >> k;
                for (UINT y = 0; y < h; ++y)
                    mix(static_cast<char*>(mm.pData) + y * mm.RowPitch, w * (fm[i % 4] == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4));
                ctx->Unmap(st[i], k);
            }
        }
        printf("%d %016llx\n", f, static_cast<unsigned long long>(g_h));
    }
    printf("fills %llu, binding/reference errors %d\n", fills, bad);
    return bad ? 1 : 0;
}
