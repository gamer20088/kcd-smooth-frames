// WARP, link renderer/screen_size_fix.cpp, renderer/state_backup.cpp, d3d11 and d3dcompiler.
// Exercise the real constant rewrite and observe what the lighting dispatch would receive.
#include "renderer/screen_size_fix.h"
#include "game/renderer.h"
#include <cstdio>
#include <initializer_list>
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
    printf("lighting_dispatch_warp: %d failures in %d checks\n", failures, tests);
    return failures != 0;
}
