// WARP, link renderer/screen_size_fix.cpp, renderer/state_backup.cpp, d3d11 and d3dcompiler.
// Exercise the real constant rewrite and observe what the lighting dispatch would receive.
#include "renderer/screen_size_fix.h"
#include "game/renderer.h"
#include <d3dcompiler.h>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>
#include <wrl/client.h>

namespace kc {
void logf(const char*, ...) {}
namespace game {
Vec2 output, scale;
Vec2 current_downscale() { return scale; }
Vec2 current_viewport_scale() { return scale; }
Vec2 native_size() { return output; }
bool inside_scaled_fullscreen_tri() { return false; }
bool inside_engine_region_tri() { return false; }
}
}

using Microsoft::WRL::ComPtr;
static ComPtr<ID3D11Buffer> engine;
static UINT gx, gy, gz, calls;
static bool patched;
static void STDMETHODCALLTYPE observe(ID3D11DeviceContext* ctx, UINT x, UINT y, UINT z) {
    ++calls;
    gx = x;
    gy = y;
    gz = z;
    ComPtr<ID3D11Buffer> cb;
    ctx->CSGetConstantBuffers(1, 1, &cb);
    patched = cb && cb.Get() != engine.Get();
}

// The materials' side: look the tile up the way the engine does (screen UVs span 0..scale, PS_ScreenSize is the scaled
// viewport) and return what the light list holds there. The dispatch lit only the sub-rect's tiles.
static const char kReader[] = R"(
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(id == 2 ? 3 : -1, id == 1 ? 3 : -1, 0, 1); }
cbuffer PB : register(b2) { float4 other; float4 PS_ScreenSize; float4 FullSize; };
Buffer<uint> TileLightIndices : register(t22);
uint ps(float4 pos : SV_Position) : SV_Target {
    uint2 tiles = ceil(PS_ScreenSize.xy / 8.0);
    uint2 t = uint2(pos.xy / FullSize.xy * tiles);
    return TileLightIndices[t.y * tiles.x + t.x] + uint(other.x);
}
float4 plain(float4 pos : SV_Position) : SV_Target { return PS_ScreenSize; }
)";

static bool compile(const char* entry, const char* target, ComPtr<ID3DBlob>* out) {
    ComPtr<ID3DBlob> errors;
    return SUCCEEDED(D3DCompile(kReader, sizeof(kReader) - 1, nullptr, nullptr, nullptr, entry, target, 0, 0,
                                out->GetAddressOf(), &errors));
}

static int reader_test(ID3D11Device* dev, ID3D11DeviceContext* ctx, const kc::screen_size_fix::Shader& cs, int* tests) {
    using namespace kc;
    constexpr UINT W = 960, H = 544, TX = W / 8, TY = H / 8, kUnlit = 255;
    int failures = 0;
    auto expect = [&](bool ok, const char* what) {
        ++*tests;
        if (!ok) {
            ++failures;
            printf("FAIL reader: %s\n", what);
        }
    };
    ComPtr<ID3DBlob> vsb, psb, plain;
    if (!compile("vs", "vs_5_0", &vsb) || !compile("ps", "ps_5_0", &psb) || !compile("plain", "ps_5_0", &plain))
        return 1;
    const auto fwd = screen_size_fix::reflect_forward_ps(psb->GetBufferPointer(), psb->GetBufferSize());
    expect(fwd.slot == 2 && fwd.offset == 16, "PS_ScreenSize found");
    expect(screen_size_fix::reflect_forward_ps(plain->GetBufferPointer(), plain->GetBufferSize()).slot == 0xffff,
           "shader without the list left alone");
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    D3D11_BUFFER_DESC ld{TX * TY * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
    ComPtr<ID3D11Buffer> list, list_read;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    dev->CreateBuffer(&ld, nullptr, &list);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{DXGI_FORMAT_R32_UINT, D3D11_UAV_DIMENSION_BUFFER};
    ud.Buffer.NumElements = TX * TY;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{DXGI_FORMAT_R32_UINT, D3D11_SRV_DIMENSION_BUFFER};
    sd.Buffer.NumElements = TX * TY;
    dev->CreateUnorderedAccessView(list.Get(), &ud, &uav);
    dev->CreateShaderResourceView(list.Get(), &sd, &srv);
    D3D11_BUFFER_DESC rd{ld.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
    dev->CreateBuffer(&rd, nullptr, &list_read);
    D3D11_TEXTURE2D_DESC td{W, H, 1, 1, DXGI_FORMAT_R32_UINT, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET};
    ComPtr<ID3D11Texture2D> target, target_read;
    ComPtr<ID3D11RenderTargetView> rtv;
    dev->CreateTexture2D(&td, nullptr, &target);
    dev->CreateRenderTargetView(target.Get(), nullptr, &rtv);
    td.Usage = D3D11_USAGE_STAGING, td.BindFlags = 0, td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&td, nullptr, &target_read);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    game::output = {float(W), float(H)};
    for (float s : {2.f / 3, .5f, 1.f}) {
        const UINT sw = UINT(W * s + .5f), sh = UINT(H * s + .5f), lx = (sw + 7) / 8, ly = (sh + 7) / 8;
        game::scale = {float(sw) / W, float(sh) / H};
        // A dispatch that crops marks every tile empty first.
        const UINT zero[4] = {};
        ctx->ClearUnorderedAccessViewUint(uav.Get(), zero);
        ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
        screen_size_fix::dispatch(ctx, cs, TX, TY, 1, observe);
        ID3D11UnorderedAccessView* none = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
        ctx->CopyResource(list_read.Get(), list.Get());
        D3D11_MAPPED_SUBRESOURCE m;
        ctx->Map(list_read.Get(), 0, D3D11_MAP_READ, 0, &m);
        bool empty = true;
        for (UINT i = 0; i < TX * TY; ++i)
            empty &= static_cast<const UINT*>(m.pData)[i] == (s < 1 ? kUnlit : 0u);
        ctx->Unmap(list_read.Get(), 0);
        expect(empty, "unlit tiles empty");
        // What the lighting pass writes: each lit tile gets its own number.
        std::vector<UINT> tiles(TX * TY, kUnlit);
        for (UINT y = 0; y < ly; ++y)
            for (UINT x = 0; x < lx; ++x)
                tiles[y * TX + x] = 1000 + y * TX + x;
        ctx->UpdateSubresource(list.Get(), 0, nullptr, tiles.data(), 0, 0);
        const float cb[12] = {0, 0, 0, 0, float(sw), float(sh), .5f / sw, .5f / sh, float(W), float(H), 0, 0};
        D3D11_BUFFER_DESC bd{sizeof(cb), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
        D3D11_SUBRESOURCE_DATA init{cb};
        ComPtr<ID3D11Buffer> buffer;
        dev->CreateBuffer(&bd, &init, &buffer);
        ctx->PSSetConstantBuffers(2, 1, buffer.GetAddressOf());
        ctx->PSSetShaderResources(22, 1, srv.GetAddressOf());
        ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
        const D3D11_VIEWPORT vp{0, 0, float(sw), float(sh), 0, 1};
        ctx->RSSetViewports(1, &vp);
        for (bool fix : {false, true}) {
            screen_size_fix::status().enabled = fix;
            {
                screen_size_fix::TiledForwardDraw scope(ctx, fwd);
                ctx->Draw(3, 0);
            }
            ComPtr<ID3D11Buffer> after;
            ctx->PSGetConstantBuffers(2, 1, &after);
            expect(after.Get() == buffer.Get(), "engine constants bound again");
            ctx->CopyResource(target_read.Get(), target.Get());
            ctx->Map(target_read.Get(), 0, D3D11_MAP_READ, 0, &m);
            UINT wrong = 0, unlit = 0;
            for (UINT y = 0; y < sh; ++y)
                for (UINT x = 0; x < sw; ++x) {
                    const UINT v = reinterpret_cast<const UINT*>(static_cast<const char*>(m.pData) + y * m.RowPitch)[x];
                    unlit += v == kUnlit;
                    wrong += v != 1000 + y / 8 * TX + x / 8;
                }
            ctx->Unmap(target_read.Get(), 0);
            if (fix || s == 1)
                expect(!wrong, "every pixel reads its own tile");
            else  // the bug this guards against: bands of pixels on tiles nobody lit
                expect(wrong > sw * sh / 2 && unlit > sw * sh / 10, "the bug shows without the fix");
            printf("reader at %.3f, fix %d: %u wrong, %u unlit of %u pixels\n", s, fix, wrong, unlit, sw * sh);
        }
        screen_size_fix::status().enabled = true;
    }
    return failures;
}

int main() {
    using namespace kc;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
                                 &dev, nullptr, &ctx)))
        return 1;
    D3D11_BUFFER_DESC desc{64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    const float values[16] = {};
    D3D11_SUBRESOURCE_DATA init{values};
    if (FAILED(dev->CreateBuffer(&desc, &init, &engine)))
        return 1;
    ctx->CSSetConstantBuffers(1, 1, engine.GetAddressOf());
    screen_size_fix::Shader cs{};
    cs.kind = screen_size_fix::Shader::TiledShadingCS;
    cs.cb_slot = 1;
    cs.tiled[0] = 16;
    cs.tiled[1] = 32;
    cs.tiled[2] = 48;
    int failures = 0, tests = 0;
    struct Size { UINT w, h; };
    for (auto [w, h] : {Size{1920, 1080}, Size{3840, 2160}, Size{3440, 1440}, Size{1919, 1079}}) {
        game::output = {float(w), float(h)};
        const UINT x = (w + 7) / 8, y = (h + 7) / 8;
        for (float s : {2.f / 3, .58f, 1.f, .5f, 1.f / 3}) {
            const UINT sw = UINT(w * s), sh = UINT(h * s);
            game::scale = {float(sw) / w, float(sh) / h};
            auto check = [&](UINT a, UINT b, UINT c, bool crop) {
                calls = 0;
                screen_size_fix::dispatch(ctx.Get(), cs, a, b, c, observe);
                ComPtr<ID3D11Buffer> after;
                ctx->CSGetConstantBuffers(1, 1, &after);
                ++tests;
                if (calls != 1 || gx != (crop ? (sw + 7) / 8 : a) || gy != (crop ? (sh + 7) / 8 : b) ||
                    gz != c || patched != crop || after.Get() != engine.Get()) {
                    ++failures;
                    printf("FAIL %ux%ux%u -> %ux%ux%u patched %d expected crop %d\n", a,b,c,gx,gy,gz,patched,crop);
                }
            };
            check(x, y, 1, s < 1);
            check(x + 1, y, 1, false);
            check(x, y - 1, 1, false);
            check(x, y, 2, false);
        }
    }
    failures += reader_test(dev.Get(), ctx.Get(), cs, &tests);
    printf("lighting_dispatch_warp: %d failures in %d checks\n", failures, tests);
    return failures != 0;
}
