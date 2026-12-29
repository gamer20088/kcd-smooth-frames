// Link with renderer/state_backup.cpp, d3d11.lib.
#include <d3d11_1.h>
#include <wrl/client.h>
#include <cstdio>
#include "renderer/padding_state.h"
#include "renderer/state_backup.h"

int main() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    ComPtr<ID3D11DeviceContext1> c;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx)) || FAILED(ctx.As(&c)))
        return puts("Missing WARP context1"), 1;
    int failures = 0;

    D3D11_BUFFER_DESC storage{256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS,
                              0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4};
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{DXGI_FORMAT_UNKNOWN, D3D11_UAV_DIMENSION_BUFFER};
    view.Buffer.NumElements = 64;
    view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_COUNTER;
    ComPtr<ID3D11Buffer> data, staging;
    ComPtr<ID3D11UnorderedAccessView> uav;
    D3D11_BUFFER_DESC readback{4, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
    if (FAILED(dev->CreateBuffer(&storage, nullptr, &data)) ||
        FAILED(dev->CreateUnorderedAccessView(data.Get(), &view, &uav)) ||
        FAILED(dev->CreateBuffer(&readback, nullptr, &staging)))
        return puts("UAV creation failed"), 1;
    const UINT initial = 37;
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 6, 1, uav.GetAddressOf(), &initial);
    {
        kc::StateBackup guard(ctx.Get());
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    ComPtr<ID3D11UnorderedAccessView> restored;
    ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 6, 1, &restored);
    ctx->CopyStructureCount(staging.Get(), 0, uav.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)))
        return puts("Counter readback failed"), 1;
    const UINT counter = *static_cast<const UINT*>(map.pData);
    ctx->Unmap(staging.Get(), 0);
    const bool ok = restored.Get() == uav.Get() && counter == initial;
    printf("%s OM slot 6 bound %d counter %u\n", ok ? "ok" : "FAIL", !!restored, counter);
    failures += !ok;
    D3D11_TEXTURE2D_DESC td{8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                            D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11RenderTargetView> target, got;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) ||
        FAILED(dev->CreateRenderTargetView(tex.Get(), nullptr, &target)))
        return puts("RTV creation failed"), 1;
    ID3D11RenderTargetView* slots[] = {nullptr, target.Get()};
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(2, slots, nullptr, 6, 1, uav.GetAddressOf(), &initial);
    {
        kc::StateBackup guard(ctx.Get());
        ctx->ClearState();
    }
    restored.Reset();
    ctx->OMGetRenderTargetsAndUnorderedAccessViews(2, slots, nullptr, 6, 1, &restored);
    got.Attach(slots[1]);
    const bool sparse = !slots[0] && got.Get() == target.Get() && restored.Get() == uav.Get();
    if (slots[0]) slots[0]->Release();
    printf("%s sparse RTV and UAV\n", sparse ? "ok" : "FAIL");
    failures += !sparse;

    ctx->ClearState();
    ComPtr<ID3D11ShaderResourceView> srv, gs, hs, ds;
    if (FAILED(dev->CreateShaderResourceView(tex.Get(), nullptr, &srv)))
        return puts("SRV creation failed"), 1;
    ctx->GSSetShaderResources(127, 1, srv.GetAddressOf());
    ctx->HSSetShaderResources(31, 1, srv.GetAddressOf());
    ctx->DSSetShaderResources(0, 1, srv.GetAddressOf());
    {
        kc::StateBackup guard(ctx.Get());
        // D3D11 automatically removes conflicting reads, even on inactive stages.
        ctx->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
    }
    ctx->GSGetShaderResources(127, 1, &gs);
    ctx->HSGetShaderResources(31, 1, &hs);
    ctx->DSGetShaderResources(0, 1, &ds);
    const bool reads = gs.Get() == srv.Get() && hs.Get() == srv.Get() && ds.Get() == srv.Get();
    printf("%s restored GS %d HS %d DS %d\n", reads ? "ok" : "FAIL", !!gs, !!hs, !!ds);
    failures += !reads;
    return failures != 0;
}
