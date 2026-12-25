// Offline test for the camera-cut guard in renderer/taa_dlss.cpp, on the WARP software rasterizer (no game, no GPU).
// Extracts kPrepareCS and kCutCS from the source, compiles them, and runs both passes on a synthetic frame whose
// "camera" moved by a given UV offset, frame after frame: small offsets and fast turns that build up over frames
// must keep their motion vectors, a sudden jump out of a calm frame (a cut) must zero them.
//
//   cl /nologo /std:c++20 /EHsc /MT /DNOMINMAX /DWIN32_LEAN_AND_MEAN tests\cut_guard_warp.cpp
//      /Fe:cut_guard_warp.exe /link d3d11.lib d3dcompiler.lib
//   cut_guard_warp.exe src\renderer\taa_dlss.cpp
#include <windows.h>

#include <d3d11.h>
#include <d3dcompiler.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

static std::string g_src;

static std::string shader(const char* name) {
    size_t a = g_src.find(std::string("static const char ") + name + "[] = R\"(");
    if (a == std::string::npos)
        return {};
    a = g_src.find("R\"(", a) + 3;
    size_t b = g_src.find(")\";", a);
    return g_src.substr(a, b - a);
}

static ID3D11ComputeShader* compile(ID3D11Device* dev, const std::string& code, const char* name) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(code.data(), code.size(), name, nullptr, nullptr, "main", "cs_5_0",
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        printf("FAIL: %s does not compile: %s\n", name, err ? static_cast<const char*>(err->GetBufferPointer()) : "");
        return nullptr;
    }
    ID3D11ComputeShader* cs = nullptr;
    dev->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &cs);
    blob->Release();
    return cs;
}

struct Tex {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11UnorderedAccessView* uav = nullptr;
};

static Tex make(ID3D11Device* dev, UINT w, UINT h, DXGI_FORMAT f, bool uav) {
    Tex t;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = d.ArraySize = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
    dev->CreateTexture2D(&d, nullptr, &t.tex);
    dev->CreateShaderResourceView(t.tex, nullptr, &t.srv);
    if (uav)
        dev->CreateUnorderedAccessView(t.tex, nullptr, &t.uav);
    return t;
}

static ID3D11Buffer* cbuf(ID3D11Device* dev, UINT size) {
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = size;
    d.Usage = D3D11_USAGE_DYNAMIC;
    d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* b = nullptr;
    dev->CreateBuffer(&d, nullptr, &b);
    return b;
}

static void upload(ID3D11DeviceContext* ctx, ID3D11Buffer* b, const void* data, size_t n) {
    D3D11_MAPPED_SUBRESOURCE m;
    ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
    memcpy(m.pData, data, n);
    ctx->Unmap(b, 0);
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "src\\renderer\\taa_dlss.cpp";
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    g_src = ss.str();
    std::string prep = shader("kPrepareCS"), cut = shader("kCutCS");
    if (prep.empty() || cut.empty()) {
        printf("FAIL: shaders not found in %s\n", path);
        return 1;
    }

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx))) {
        printf("FAIL: no WARP device\n");
        return 1;
    }
    ID3D11ComputeShader* prep_cs = compile(dev, prep, "kPrepareCS");
    ID3D11ComputeShader* cut_cs = compile(dev, cut, "kCutCS");
    if (!prep_cs || !cut_cs)
        return 1;

    const UINT W = 160, H = 90;
    Tex colour = make(dev, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
    Tex depth = make(dev, W, H, DXGI_FORMAT_R32_FLOAT, false);
    Tex vel = make(dev, W, H, DXGI_FORMAT_R16G16_FLOAT, false);  // zero: camera motion everywhere
    Tex out_c = make(dev, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, true);
    Tex out_d = make(dev, W, H, DXGI_FORMAT_R32_FLOAT, true);
    Tex out_mv = make(dev, W, H, DXGI_FORMAT_R16G16_FLOAT, true);
    Tex out_bias = make(dev, W, H, DXGI_FORMAT_R8_UNORM, true);  // u4: sky bias mask

    // Counter: the same raw buffer + views as taa_dlss.cpp.
    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;
    bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    ID3D11Buffer* cnt = nullptr;
    dev->CreateBuffer(&bd, nullptr, &cnt);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 4;
    ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_TYPELESS;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx.NumElements = 4;
    sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    ID3D11UnorderedAccessView* cnt_uav = nullptr;
    ID3D11ShaderResourceView* cnt_srv = nullptr;
    dev->CreateUnorderedAccessView(cnt, &ud, &cnt_uav);
    dev->CreateShaderResourceView(cnt, &sd, &cnt_srv);
    D3D11_BUFFER_DESC pd{};
    pd.ByteWidth = 16;
    pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Buffer* prev = nullptr;  // the previous frame's fast count, like g_cut_prev
    dev->CreateBuffer(&pd, nullptr, &prev);
    const D3D11_BOX prev_box = {0, 0, 0, 4, 1, 1}, fast_box = {4, 0, 0, 8, 1, 1};

    ID3D11Buffer* engine = cbuf(dev, 256 * 16);
    ID3D11Buffer* params = cbuf(dev, 64);
    float sky_depth_param = 0.0f;  // kPrepareCS SkyDepth (0 = the former 1e-6)
    float sky_bias_param = 0.0f;   // kPrepareCS SkyBias (0 = off, mask unbound)
    ID3D11Buffer* cut_params = cbuf(dev, 16);

    D3D11_TEXTURE2D_DESC rd{};
    rd.Width = W;
    rd.Height = H;
    rd.MipLevels = rd.ArraySize = 1;
    rd.Format = DXGI_FORMAT_R16G16_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Usage = D3D11_USAGE_STAGING;
    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* readback = nullptr;
    dev->CreateTexture2D(&rd, nullptr, &readback);

    ID3D11ShaderResourceView* excess_srv = nullptr;  // t4: native HDR highlights, null in SDR
    // Returns the motion vector x at the selected pixel after both passes.
    auto run = [&](float ox, UINT rw, UINT rh, UINT x, UINT y, float perspective) -> float {
        float e[256 * 4] = {};
        // Row-major reprojection with an optional projective term for far sky.
        e[0] = 1;
        e[3] = perspective;
        e[5] = 1;
        e[10] = 1;
        e[12] = ox;
        e[15] = 1 - 0.5f * perspective;
        upload(ctx, engine, e, sizeof(e));
        struct {
            UINT reproj_reg, row_major;
            float inv_target[2];
            UINT render[2];
            float mv_sign[2];
            float scale[2];
            UINT vel_mask;
            float cut_mv;
            float sky_depth, sky_bias, pad[2];
        } p = {0, 1, {1.0f / W, 1.0f / H}, {rw, rh}, {1, 1},
               {static_cast<float>(rw) / W, static_cast<float>(rh) / H}, 0, 0.25f, sky_depth_param, sky_bias_param, {}};
        static_assert(sizeof(p) == 64, "Params cbuffer");
        upload(ctx, params, &p, sizeof(p));
        const UINT cp[4] = {rw, rh, static_cast<UINT>(0.5f * rw * rh),
                            static_cast<UINT>(0.3f * rw * rh)};  // kCutFraction, kCutPrevMax
        upload(ctx, cut_params, cp, sizeof(cp));

        const UINT zero[4] = {};
        ctx->ClearUnorderedAccessViewUint(cnt_uav, zero);
        ctx->CopySubresourceRegion(cnt, 0, 8, 0, 0, prev, 0, &prev_box);
        ID3D11ShaderResourceView* srvs[5] = {colour.srv, depth.srv, vel.srv, nullptr, excess_srv};
        ID3D11UnorderedAccessView* uavs[5] = {out_c.uav, out_d.uav, out_mv.uav, cnt_uav,
                                              sky_bias_param > 0 ? out_bias.uav : nullptr};  // as taa_dlss.cpp
        ID3D11Buffer* cbs[2] = {engine, params};
        ctx->CSSetShader(prep_cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 5, srvs);
        ctx->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
        ctx->CSSetConstantBuffers(0, 2, cbs);
        ctx->Dispatch((rw + 7) / 8, (rh + 7) / 8, 1);
        ID3D11ShaderResourceView* ns[5] = {};
        ID3D11UnorderedAccessView* nu[5] = {};
        ctx->CSSetShaderResources(0, 5, ns);
        ctx->CSSetUnorderedAccessViews(0, 5, nu, nullptr);

        ctx->CSSetShader(cut_cs, nullptr, 0);
        ctx->CSSetShaderResources(0, 1, &cnt_srv);
        ctx->CSSetUnorderedAccessViews(0, 1, &out_mv.uav, nullptr);
        ctx->CSSetConstantBuffers(0, 1, &cut_params);
        ctx->Dispatch((rw + 7) / 8, (rh + 7) / 8, 1);
        ctx->CSSetShaderResources(0, 1, ns);
        ctx->CSSetUnorderedAccessViews(0, 1, nu, nullptr);
        ctx->CopySubresourceRegion(prev, 0, 0, 0, 0, cnt, 0, &fast_box);

        ctx->CopyResource(readback, out_mv.tex);
        D3D11_MAPPED_SUBRESOURCE m;
        ctx->Map(readback, 0, D3D11_MAP_READ, 0, &m);
        const auto* row = reinterpret_cast<const unsigned short*>(static_cast<const char*>(m.pData) + y * m.RowPitch);
        unsigned short hx = row[x * 2];
        ctx->Unmap(readback, 0);
        // half -> float
        unsigned sign = (hx >> 15) & 1, ex = (hx >> 10) & 31, man = hx & 1023;
        float v = ex == 0 ? std::ldexp(static_cast<float>(man), -24) : std::ldexp(1.0f + man / 1024.0f, static_cast<int>(ex) - 15);
        return sign ? -v : v;
    };

    struct Case {
        float offset;
        bool expect_zero;
        const char* what;
    } cases[] = {{0.0f, true, "still camera"},  // frames run in this order
                 {0.02f, false, "normal camera move"},
                 {0.2f, false, "fast turn below the threshold"},
                 {0.02f, false, "calm again"},
                 {0.6f, true, "camera cut"},
                 {0.02f, false, "normal move right after a cut"},
                 {0.15f, false, "head shake starts"},
                 {0.3f, false, "head shake, very fast"},
                 {0.6f, false, "head shake, faster still"},
                 {0.0f, true, "still"},
                 {0.4f, true, "second cut"}};
    int failures = 0;
    // Zero reverse-Z depth and the engine's no-object-velocity sentinel.
    const std::vector<float> sky_depth(W * H, 0.0f);
    const std::vector<unsigned> no_object_velocity(W * H, 0);
    ctx->UpdateSubresource(depth.tex, 0, nullptr, sky_depth.data(), W * sizeof(float), 0);
    ctx->UpdateSubresource(vel.tex, 0, nullptr, no_object_velocity.data(), W * sizeof(unsigned), 0);
    for (const Case& c : cases) {
        float mv = run(c.offset, W, H, W / 2, H / 2, 0);
        bool zero = std::fabs(mv) < 1e-4f;
        bool ok = c.expect_zero ? zero : std::fabs(mv - c.offset) < 2e-3f;
        printf("%s: %-32s offset %.3f -> mv %.4f\n", ok ? "ok  " : "FAIL", c.what, c.offset, mv);
        failures += ok ? 0 : 1;
    }
    constexpr UINT rw = 106, rh = 60;
    for (const float sd : {0.0f, 1e-4f})
    for (const UINT x : {0u, rw - 1}) {
        sky_depth_param = sd;
        // The previous UV is offscreen at each edge in its corresponding turn direction.
        const float offset = x == 0 ? -0.035f : 0.035f;
        const float perspective = x == 0 ? 0.05f : -0.05f;
        const float uv = (x + 0.5f) / rw;
        const float previous = (uv + offset) / (1.0f + (uv - 0.5f) * perspective);
        const float expected = (previous - uv) * rw / W;
        const float mv = run(offset, rw, rh, x, 0, perspective);
        const bool ok = (previous < 0 || previous > 1) && std::fabs(mv - expected) < 1e-4f;
        printf("%s: reverse-Z sky at top %s (sky_depth %g) previous U %.4f, mv %.4f (expected %.4f)\n",
               ok ? "ok  " : "FAIL", x == 0 ? "left" : "right", sd, previous, mv, expected);
        failures += ok ? 0 : 1;
    }
    // Sky bias mask: sky (reverse-Z depth exactly 0) gets SkyBias, geometry 0; off (0) leaves the mask unwritten.
    {
        std::vector<float> half(W * H, 0.0f);
        for (UINT y = 0; y < H; ++y)
            for (UINT x = W / 2; x < W; ++x)
                half[y * W + x] = 0.5f;  // right half: geometry
        ctx->UpdateSubresource(depth.tex, 0, nullptr, half.data(), W * sizeof(float), 0);
        D3D11_TEXTURE2D_DESC bdsc{};
        out_bias.tex->GetDesc(&bdsc);
        bdsc.Usage = D3D11_USAGE_STAGING;
        bdsc.BindFlags = 0;
        bdsc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* brb = nullptr;
        dev->CreateTexture2D(&bdsc, nullptr, &brb);
        auto bias_at = [&](UINT x, UINT y) {
            ctx->CopyResource(brb, out_bias.tex);
            D3D11_MAPPED_SUBRESOURCE m;
            ctx->Map(brb, 0, D3D11_MAP_READ, 0, &m);
            const unsigned v = static_cast<const unsigned char*>(m.pData)[y * m.RowPitch + x];
            ctx->Unmap(brb, 0);
            return v;
        };
        const float marker[4] = {0.2f, 0.2f, 0.2f, 0.2f};  // 51
        ctx->ClearUnorderedAccessViewFloat(out_bias.uav, marker);
        sky_depth_param = 1e-4f;
        sky_bias_param = 0.0f;
        run(0.01f, W, H, 0, 0, 0);
        const bool off_ok = bias_at(10, 10) == 51 && bias_at(W - 10, 10) == 51;
        sky_bias_param = 0.75f;
        run(0.01f, W, H, 0, 0, 0);
        const unsigned sky = bias_at(10, 10), geo = bias_at(W - 10, 10);
        const bool on_ok = sky >= 190 && sky <= 192 && geo == 0;
        printf("%s: sky bias off leaves the mask unwritten\n", off_ok ? "ok  " : "FAIL");
        printf("%s: sky bias 0.75: sky %u/255, geometry %u/255\n", on_ok ? "ok  " : "FAIL", sky, geo);
        failures += (off_ok ? 0 : 1) + (on_ok ? 0 : 1);
        sky_bias_param = 0.0f;
        brb->Release();
    }
    // Colour input: untouched in SDR (no excess bound); in HDR plus the excess, scaled down where the image was darkened.
    {
        const unsigned short h1 = 0x3C00, h05 = 0x3800, h025 = 0x3400, h2 = 0x4000;  // 1, 0.5, 0.25, 2
        std::vector<unsigned short> c(W * H * 4), e(W * H * 4);
        for (UINT i = 0; i < W * H; ++i) {
            const bool dark = i % W >= W / 2;
            c[i * 4] = c[i * 4 + 1] = c[i * 4 + 2] = dark ? h025 : h05;
            e[i * 4] = e[i * 4 + 1] = e[i * 4 + 2] = h2;
            c[i * 4 + 3] = h1;
            e[i * 4 + 3] = h05;  // the tone mapper drew 0.5 everywhere
        }
        Tex ex = make(dev, W, H, DXGI_FORMAT_R16G16B16A16_FLOAT, false);
        ctx->UpdateSubresource(colour.tex, 0, nullptr, c.data(), W * 8, 0);
        ctx->UpdateSubresource(ex.tex, 0, nullptr, e.data(), W * 8, 0);
        D3D11_TEXTURE2D_DESC cd{};
        out_c.tex->GetDesc(&cd);
        cd.Usage = D3D11_USAGE_STAGING;
        cd.BindFlags = 0;
        cd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* crb = nullptr;
        dev->CreateTexture2D(&cd, nullptr, &crb);
        auto half_at = [&](UINT x) {
            ctx->CopyResource(crb, out_c.tex);
            D3D11_MAPPED_SUBRESOURCE m;
            ctx->Map(crb, 0, D3D11_MAP_READ, 0, &m);
            const unsigned short v = static_cast<const unsigned short*>(m.pData)[x * 4];
            ctx->Unmap(crb, 0);
            return v;
        };
        auto value = [](unsigned short v) { return std::ldexp(1.0f + (v & 1023) / 1024.0f, ((v >> 10) & 31) - 15); };
        run(0.01f, W, H, 0, 0, 0);
        const bool sdr = half_at(10) == h05 && half_at(W - 10) == h025;
        excess_srv = ex.srv;
        run(0.01f, W, H, 0, 0, 0);
        excess_srv = nullptr;
        const float lit = value(half_at(10)), dark = value(half_at(W - 10));
        const bool hdr = std::fabs(lit - 2.5f) < 0.01f && std::fabs(dark - (0.25f + 2.0f * 0.2539f / 0.5039f)) < 0.01f;
        printf("%s: SDR colour input is bit-identical\n", sdr ? "ok  " : "FAIL");
        printf("%s: HDR colour input %.3f, darkened %.3f\n", hdr ? "ok  " : "FAIL", lit, dark);
        failures += (sdr ? 0 : 1) + (hdr ? 0 : 1);
        crb->Release();
    }
    if (failures) {
        printf("FAIL: %d case(s)\n", failures);
        return 1;
    }
    printf("PASS: prepare and cut-guard shaders compile; vectors kept on normal and fast motion, zeroed on a cut.\n");
    return 0;
}
