// Runs each DLSS model on the real graphics card through the mod's own wrapper (src/upscaler/dlss), switching live as
// the menu does: which model the runtime reports, that the image comes out, and its GPU time.
// Needs an RTX card. argv[1] = folder with nvngx_dlss.dll. Links the mod's objects except dllmain.cpp.
#include <d3d11.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/config.h"
#include "core/state.h"
#include "upscaler/dlss.h"

namespace kc { State& state() { static State s; return s; } }
using namespace kc;

static int g_failed;
#define CHECK(c, ...) do { if (!(c)) { ++g_failed; printf("FAIL: " __VA_ARGS__); puts(""); } } while (0)

static ID3D11Device* dev;
static ID3D11DeviceContext* ctx;
static ID3D11Texture2D* tex(UINT w, UINT h, DXGI_FORMAT f, UINT bind, const void* data = nullptr, UINT pitch = 0) {
    D3D11_TEXTURE2D_DESC d{w, h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
    D3D11_SUBRESOURCE_DATA s{data, pitch, 0};
    ID3D11Texture2D* t = nullptr;
    dev->CreateTexture2D(&d, data ? &s : nullptr, &t);
    return t;
}

int main(int, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string dir = argv[1];
    state().mod_dir = std::wstring(dir.begin(), dir.end());
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    const UINT W = 2560, H = 1440;
    for (UINT w : {2560u, 1707u}) {
        const UINT h = w == W ? H : 960;
        std::vector<float> c(w * h * 4), z(w * h, 0.5f), m(w * h * 2, 0.0f);
        double mean_in = 0;
        for (UINT i = 0; i < w * h; ++i) {
            const float v = 0.3f + 0.2f * sinf((i % w) * 0.05f) * cosf((i / w) * 0.05f);
            c[i * 4] = c[i * 4 + 1] = c[i * 4 + 2] = v;
            c[i * 4 + 3] = 1;
            mean_in += v;
        }
        mean_in /= w * h;
        dlss::EvalInputs in;
        in.colour = tex(w, h, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, c.data(), w * 16);
        in.depth = tex(w, h, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, z.data(), w * 4);
        in.motion = tex(w, h, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_SHADER_RESOURCE, m.data(), w * 8);
        ID3D11Texture2D* out = tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
        in.output = out;
        in.render_width = w;
        in.render_height = h;
        // E, M, then E again: what switching in the menu does.
        for (int preset : {Config::kPresetE, Config::kPresetM, Config::kPresetE, 11, 12}) {
            config().dlss_preset = preset;
            bool made = false;
            CHECK(dlss::ensure(ctx, w, h, W, H, &made) && made, "preset %d: no feature", preset);
            const char want[2] = {char('A' + preset - 1), 0};
            const dlss::Status& s = dlss::status();
            if (made) printf("%s", s.older_rtx ? "[RTX 20/30] " : "");
            CHECK(!strcmp(s.running_preset, want), "wanted %s, runtime runs %s", want, s.running_preset);
            CHECK(s.requested_preset == preset, "requested_preset %d", s.requested_preset);
            CHECK(dlss::ensure(ctx, w, h, W, H, &made) && !made, "preset %d: recreated without a change", preset);
            D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP, 0}, dd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            ID3D11Query *a, *b, *dj;
            dev->CreateQuery(&qd, &a);
            dev->CreateQuery(&qd, &b);
            dev->CreateQuery(&dd, &dj);
            std::vector<double> ms;
            // Batches, so the card stays busy and at its full clock; the first 1.5 s only warm it up.
            constexpr int kBatch = 20;
            const ULONGLONG start = GetTickCount64();
            for (int i = 0; GetTickCount64() - start < 3000; ++i) {
                in.reset = i == 0;
                ctx->Begin(dj);
                ctx->End(a);
                for (int n = 0; n < kBatch; ++n) {
                    CHECK(dlss::evaluate(ctx, in), "preset %d: evaluate failed", preset);
                    in.reset = false;
                }
                ctx->End(b);
                ctx->End(dj);
                D3D11_QUERY_DATA_TIMESTAMP_DISJOINT f;
                UINT64 t0, t1;
                while (ctx->GetData(dj, &f, sizeof(f), 0) != S_OK) {}
                while (ctx->GetData(a, &t0, 8, 0) != S_OK) {}
                while (ctx->GetData(b, &t1, 8, 0) != S_OK) {}
                if (!f.Disjoint && GetTickCount64() - start > 1500)
                    ms.push_back(double(t1 - t0) * 1000 / double(f.Frequency) / kBatch);
            }
            std::sort(ms.begin(), ms.end());
            a->Release(); b->Release(); dj->Release();
            D3D11_TEXTURE2D_DESC sd;
            out->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* st;
            dev->CreateTexture2D(&sd, nullptr, &st);
            ctx->CopyResource(st, out);
            D3D11_MAPPED_SUBRESOURCE map;
            ctx->Map(st, 0, D3D11_MAP_READ, 0, &map);
            double mean = 0;
            for (UINT y = 0; y < H; y += 8)
                for (UINT x = 0; x < W; x += 8) {
                    const uint16_t v = *(reinterpret_cast<uint16_t*>(static_cast<char*>(map.pData) + y * map.RowPitch) + x * 4);
                    mean += ldexp(double(v & 1023 | (v >> 10 & 31 ? 1024 : 0)), int(v >> 10 & 31) - 25);
                }
            mean /= (W / 8) * (H / 8);
            ctx->Unmap(st, 0);
            st->Release();
            CHECK(fabs(mean - mean_in) < 0.02, "preset %s: mean %.3f, input %.3f", want, mean, mean_in);
            printf("%ux%u -> %ux%u  model %s: median %.2f ms GPU\n", w, h, W, H, s.running_preset, ms.empty() ? 0 : ms[ms.size() / 2]);
        }
        in.colour->Release(); in.depth->Release(); in.motion->Release(); out->Release();
    }
    printf(g_failed ? "FAILED: %d\n" : "PASS\n", g_failed);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), g_failed != 0);
}
