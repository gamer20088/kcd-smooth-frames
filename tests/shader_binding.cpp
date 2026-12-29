// The D3D11 hooks' shader bookkeeping, through the real hooks on a real device (no game): shaders the fixes need are found
// again when bound, all others skip the search, a new shader at a freed one's address does not inherit its entry, and
// draw calls are timed on one frame in 16. Links the mod's own objects except d3d11_hooks.cpp (included here) and dllmain.cpp.
#include "../src/hooks/d3d11_hooks.cpp"
#include "hardware_frame.h"

#include <MinHook.h>
#include <d3dcompiler.h>

#include <cstdio>

#include "core/state.h"

namespace kc { State& state() { static State s; return s; } }  // dllmain.cpp's
using namespace kc;
using namespace kc::d3d11;

static int g_fail, g_checks;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fail; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static ID3DBlob* compile(const char* src, const char* target) {
    ID3DBlob *code = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(src, strlen(src), "t", nullptr, nullptr, "main", target, 0, 0, &code, &err)))
        printf("compile: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
    return code;
}

int main() {
    LoadLibraryW(L"d3d11.dll");
    CHECK(MH_Initialize() == MH_OK && d3d11::install(), "hooks not installed");
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx)))
        return printf("no device\n"), 1;

    ID3DBlob* taa_code = compile(
        "cbuffer B:register(b3){float4 pad;float4x4 mReprojection;};SamplerState s;Texture2D _tex3:register(t3);"
        "Texture2D _tex4:register(t4);Texture2D _tex5:register(t5);Texture2D PostAA_DepthTex:register(t16);"
        "float4 main(float4 p:SV_Position):SV_Target{float2 u=mul(p,mReprojection).xy;return _tex3.Sample(s,u)+"
        "_tex4.Sample(s,u)+_tex5.Sample(s,u)+PostAA_DepthTex.Sample(s,u);}", "ps_5_0");
    ID3DBlob* lum_code = compile("float4 SampleLumOffsets0;float4 main():SV_Target{return SampleLumOffsets0;}", "ps_5_0");
    ID3DBlob* plain_code = compile("float4 main(float4 p:SV_Position):SV_Target{return p;}", "ps_5_0");
    ID3DBlob* dof_code = compile("float4 vDofParamsFocus;float4 main():SV_Position{return vDofParamsFocus;}", "vs_5_0");
    ID3DBlob* vs_code = compile("float4 main(uint i:SV_VertexID):SV_Position{return float4((i<<1)&2,i&2,0,1);}", "vs_5_0");
    ID3DBlob* tiled_code = compile(
        "cbuffer B:register(b0){float4 FrustumTL,FrustumTR,FrustumBL,ProjParams;};StructuredBuffer<float4> TiledLightsCullInfo;"
        "RWTexture2D<float4> o;[numthreads(1,1,1)]void main(uint3 i:SV_DispatchThreadID){o[i.xy]=TiledLightsCullInfo[i.x]+"
        "FrustumTL+FrustumTR+FrustumBL+ProjParams;}", "cs_5_0");
    ID3DBlob* cs_code = compile("RWTexture2D<float4> o;[numthreads(1,1,1)]void main(uint3 i:SV_DispatchThreadID){o[i.xy]=1;}", "cs_5_0");
    auto ps = [dev](ID3DBlob* b) { ID3D11PixelShader* s = nullptr; dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s); return s; };
    auto vs = [dev](ID3DBlob* b) { ID3D11VertexShader* s = nullptr; dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s); return s; };
    auto cs = [dev](ID3DBlob* b) { ID3D11ComputeShader* s = nullptr; dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s); return s; };
    ID3D11PixelShader *taa = ps(taa_code), *lum = ps(lum_code), *plain = ps(plain_code);
    ID3D11VertexShader *dof = vs(dof_code), *tri = vs(vs_code);
    ID3D11ComputeShader *tiled = cs(tiled_code), *plain_cs = cs(cs_code);
    CHECK(taa && lum && plain && dof && tri && tiled && plain_cs, "shader creation");

    // Listed shaders are found on every bind, others give nothing, in any order.
    for (int round = 0; round < 2; ++round) {
        ctx->PSSetShader(taa, nullptr, 0);
        CHECK(g_bound_taa && g_bound_taa->shader == taa && !g_bound_fix, "TAA shader not found");
        CHECK(g_bound_taa && g_bound_taa->slot_depth == 16 && g_bound_taa->cb_slot == 3, "TAA slots");
        ctx->PSSetShader(plain, nullptr, 0);
        CHECK(!g_bound_taa && !g_bound_fix, "plain pixel shader taken for a listed one");
        ctx->PSSetShader(lum, nullptr, 0);
        CHECK(g_bound_fix && g_bound_fix->shader == lum && !g_bound_taa, "luminance shader not found");
        ctx->PSSetShader(nullptr, nullptr, 0);
        CHECK(!g_bound_taa && !g_bound_fix, "no pixel shader, but one is listed");
        ctx->VSSetShader(dof, nullptr, 0);
        CHECK(g_bound_fix_vs && g_bound_fix_vs->shader == dof, "DOF vertex shader not found");
        ctx->VSSetShader(tri, nullptr, 0);
        CHECK(!g_bound_fix_vs, "plain vertex shader taken for a listed one");
        ctx->CSSetShader(tiled, nullptr, 0);
        CHECK(g_bound_fix_cs && g_bound_fix_cs->shader == tiled, "tiled lighting shader not found");
        ctx->CSSetShader(plain_cs, nullptr, 0);
        CHECK(!g_bound_fix_cs, "plain compute shader taken for a listed one");
    }
    // A freed listed shader's entry stays in the list; `plain` now sits at that address.
    TaaShader stale = g_taa.at(0);
    stale.shader = plain;
    g_taa.push_back(stale);
    ctx->PSSetShader(plain, nullptr, 0);
    CHECK(!g_bound_taa, "new shader inherited a freed TAA shader's entry");
    ctx->PSSetShader(nullptr, nullptr, 0);
    // A shader the hooks did not see being created (no tag) is still searched for.
    ID3D11PixelShader* untagged = nullptr;
    {
        ScopedInside inside;
        untagged = ps(taa_code);
    }
    g_taa.back().shader = untagged;
    ctx->PSSetShader(untagged, nullptr, 0);
    CHECK(g_bound_taa && g_bound_taa->shader == untagged, "untagged shader not searched for");
    ctx->PSSetShader(plain, nullptr, 0);

    // Timing: 1 frame in 16, and only that frame counts calls.
    D3D11_TEXTURE2D_DESC td{64, 64, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    ID3D11Texture2D* t = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    dev->CreateTexture2D(&td, nullptr, &t);
    dev->CreateRenderTargetView(t, nullptr, &rtv);
    const D3D11_VIEWPORT vp{0, 0, 64, 64, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    take_frame_cost();
    int measured = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int frame = 0; frame < 160; ++frame) {
        HardwareFrame cap;
        for (int i = 0; i < 10; ++i)
            ctx->Draw(3, 0);
        const FrameCost c = take_frame_cost();
        measured += c.measured;
        CHECK(c.draws == (c.measured ? 10u : 0u) && (c.hook_ms > 0) == c.measured, "frame %d: %u draws, measured %d", frame, c.draws, c.measured);
    }
    CHECK(measured == 10, "%d of 160 frames measured, expected 10", measured);
    CHECK(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() >= 160.0 / 60,
          "hardware test exceeded 60 FPS");
    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    fflush(stdout);
    ExitProcess(g_fail != 0);
}
