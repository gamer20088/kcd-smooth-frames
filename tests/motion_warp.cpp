// The camera matrix (camera_motion.cpp), the hair fix (kPrepareCS) and the blur (motion_blur.cpp) without the game, on
// the WARP software rasterizer. Argument: src\renderer\taa_dlss.cpp.
#include "../src/renderer/camera_motion.cpp"
#include "../src/renderer/motion_blur.cpp"

#include <DirectXPackedVector.h>

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
namespace kc {
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
namespace sym { static Status g_s; const Status& status() { return g_s; } }
}  // namespace kc
static int g_fail;
#define CHECK(c, ...) do { const bool ok_ = (c); printf(ok_ ? "ok   " : "FAIL "); printf(__VA_ARGS__); printf("\n"); g_fail += !ok_; } while (0)
using DirectX::PackedVector::XMConvertHalfToFloat;
using DirectX::PackedVector::XMConvertFloatToHalf;

// ---- camera -------------------------------------------------------------------------------------------------------
struct Cam { double x, y, z, yaw, pitch; };
// Row vector view matrix (position * R + t) and reversed-Z projection with an infinite far plane, in float as the game's.
static void view_of(const Cam& c, float* m) {
    const double cy = cos(c.yaw), sy = sin(c.yaw), cp = cos(c.pitch), sp = sin(c.pitch);
    const double r[3] = {cy, sy, 0}, f[3] = {-sy * cp, cy * cp, sp}, u[3] = {sy * sp, -cy * sp, cp};
    const double p[3] = {c.x, c.y, c.z};
    for (int i = 0; i < 3; ++i) {
        m[i * 4 + 0] = float(r[i]); m[i * 4 + 1] = float(u[i]); m[i * 4 + 2] = float(-f[i]); m[i * 4 + 3] = 0;
    }
    for (int j = 0; j < 3; ++j) {
        const double* a = j == 0 ? r : j == 1 ? u : f;
        m[12 + j] = float((j == 2 ? 1 : -1) * (p[0] * a[0] + p[1] * a[1] + p[2] * a[2]));
    }
    m[15] = 1;
}
static void proj_of(float near_z, float* m) {
    memset(m, 0, 64);
    m[0] = 1.0f; m[5] = 16 / 9.0f; m[11] = -1; m[14] = near_z;
}
// The engine's way: everything in single precision.
static void engine_matrix(const float* v, const float* p, const float* pv, const float* pp, float* out) {
    auto mulf = [](const float* a, const float* b, float* r) {
        for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) { float s = 0; for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j]; r[i * 4 + j] = s; }
    };
    float vp[16], pvp[16], inv[16], a[16], b[16];
    mulf(v, p, vp); mulf(pv, pp, pvp);
    double d[16], di[16];
    std::copy(vp, vp + 16, d);
    kc::camera_motion::inverse(di, d);
    for (int i = 0; i < 16; ++i) inv[i] = float(di[i]);
    const float n[16] = {2, 0, 0, 0, 0, -2, 0, 0, 0, 0, 1, 0, -1, 1, 0, 1}, t[16] = {.5f, 0, 0, 0, 0, -.5f, 0, 0, 0, 0, 1, 0, .5f, .5f, 0, 1};
    mulf(n, inv, a); mulf(a, pvp, b); mulf(b, t, out);
}
static float worst(const float* m, float near_z, float dist) {
    float w = 0;
    for (float u : {.1f, .5f, .9f}) for (float v : {.1f, .5f, .9f}) {
        float x, y;
        if (kc::camera_motion::motion(m, true, u, v, near_z / dist, 1707, 960, &x, &y)) w = std::max(w, std::hypot(x, y));
    }
    return w;
}
static void camera_tests() {
    using namespace kc::camera_motion;
    const float nz = 0.1f;
    float v0[16], v1[16], p[16], ours[16], eng[16];
    proj_of(nz, p);
    const Cam c0{2431.37, 1377.91, 41.6, 0.7, -0.2};
    view_of(c0, v0);
    CHECK(perspective(p), "projection recognised");
    CHECK(build(v0, p, v0, p, ours) && worst(ours, nz, 0.5f) == 0.0f, "camera at rest: exactly zero motion");
    engine_matrix(v0, p, v0, p, eng);
    printf("     (single precision would give %.3f px at 0.5 m)\n", worst(eng, nz, 0.5f));
    // A turn and a step: the point 10 m ahead, by hand.
    Cam c1 = c0;
    c1.yaw += 0.01; c1.x += 0.05;
    view_of(c1, v1);
    CHECK(build(v1, p, v0, p, ours), "moving camera");
    engine_matrix(v1, p, v0, p, eng);
    Pending q;
    q.row_major = true; q.near_z = nz; q.w = 1707; q.h = 960;
    memcpy(q.ours, ours, 64);
    CHECK(compare(eng, q) == 1, "agrees with the engine's matrix (motion %.1f px)", worst(eng, nz, 1000));
    float col[16];
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) col[i * 4 + j] = eng[j * 4 + i];
    q.row_major = false;
    CHECK(compare(col, q) == 1, "column major constant buffer as well");
    q.row_major = true;
    float back[16];
    build(v0, p, v1, p, back);
    memcpy(q.ours, back, 64);
    CHECK(compare(eng, q) == -1, "a swapped (wrong) matrix is refused");
    build(v0, p, v0, p, back);
    memcpy(q.ours, back, 64);
    CHECK(compare(eng, q) == -1, "an identity (wrong) matrix is refused");
    engine_matrix(v0, p, v0, p, eng);
    CHECK(compare(eng, q) == 0, "a resting camera proves nothing");
    // Cuts: by the camera's position, read back from the view matrix.
    auto step = [&](const Cam& a, const Cam& b, double dt) {
        float va[16], vb[16]; double pa[3], pb[3];
        view_of(a, va); view_of(b, vb); position(va, pa); position(vb, pb);
        return classify(std::hypot(pa[0] - pb[0], pa[1] - pb[1], pa[2] - pb[2]), dt, std::fabs(a.yaw - b.yaw) * 57.3);
    };
    double at[3];
    position(v0, at);
    CHECK(std::hypot(at[0] - c0.x, at[1] - c0.y, at[2] - c0.z) < 0.01, "position read from the view matrix (%.2f %.2f %.2f)", at[0], at[1], at[2]);
    auto moved = [&](double dx, double dyaw) { Cam c = c0; c.x += dx; c.yaw += dyaw; return c; };
    CHECK(step(c0, moved(0, 1.5), 1 / 80.) == Step::InPlace, "a sudden 86 degree flick on the spot is no cut");
    CHECK(step(c0, moved(0.1, 0.8), 1 / 30.) == Step::InPlace, "nor one while walking at 30 fps");
    bool gallop = true;
    for (double fps : {200., 80., 30., 15., 8.}) gallop = gallop && step(c0, moved(15 / fps, 0.3), 1 / fps) != Step::Jumped;
    CHECK(gallop, "nor a gallop with a turn, from 200 down to 8 fps");
    CHECK(step(c0, moved(25 / 30., 0), 1 / 30.) != Step::Jumped, "nor a long fall");
    CHECK(step(c0, moved(1.5, 2.0), 1 / 80.) == Step::Jumped, "a dialogue cut 1.5 m away at 80 fps is one");
    CHECK(step(c0, moved(2.0, 2.0), 1 / 40.) == Step::Jumped, "2 m away at 40 fps too");
    CHECK(step(c0, moved(1.07, 0.73), 0.06) == Step::Jumped, "a dialogue cut as measured in game, with a hitch");
    CHECK(classify(0.8, 0.06, 5, 2.689 / 1.303) == Step::Jumped, "a cut that mostly zooms");
    CHECK(step(c0, moved(1.0, 0.3), 0.06) != Step::Jumped, "a hitch at a gallop is none");
    CHECK(step(c0, moved(400, 0), 0.5) == Step::Jumped, "a teleport after a hitch too");
    CHECK(classify(NAN, 0.01) == Step::Unknown, "an unreadable position decides nothing");
}

// ---- D3D ----------------------------------------------------------------------------------------------------------
static ID3D11Device* g_dev;
static ID3D11DeviceContext* g_ctx;
using T = kc::motion_blur::Tex;
static T tex(UINT w, UINT h, DXGI_FORMAT f) { T t; if (!kc::motion_blur::make(g_dev, w, h, f, &t)) { printf("FAIL texture\n"); exit(1); } return t; }
template <class P> static void put(T& t, const std::vector<P>& d, UINT w) { g_ctx->UpdateSubresource(t.tex, 0, nullptr, d.data(), UINT(w * sizeof(P)), 0); }
struct H4 { uint16_t v[4]; };
struct H2 { uint16_t v[2]; };
static H4 h4(float a, float b, float c, float d) { return {{XMConvertFloatToHalf(a), XMConvertFloatToHalf(b), XMConvertFloatToHalf(c), XMConvertFloatToHalf(d)}}; }
static H2 h2(float a, float b) { return {{XMConvertFloatToHalf(a), XMConvertFloatToHalf(b)}}; }
template <class P> static std::vector<P> get(ID3D11Texture2D* t) {
    D3D11_TEXTURE2D_DESC d; t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* s; g_dev->CreateTexture2D(&d, nullptr, &s); g_ctx->CopyResource(s, t);
    D3D11_MAPPED_SUBRESOURCE m; g_ctx->Map(s, 0, D3D11_MAP_READ, 0, &m);
    std::vector<P> r(d.Width * d.Height);
    for (UINT y = 0; y < d.Height; ++y) memcpy(&r[y * d.Width], static_cast<char*>(m.pData) + y * m.RowPitch, d.Width * sizeof(P));
    g_ctx->Unmap(s, 0); s->Release();
    return r;
}

static void blur_tests() {
    const UINT W = 640, H = 360, RW = 427, RH = 240;
    kc::motion_blur::g_frame_time = 1 / 125.0;  // shutter 1/250: half the motion
    T col = tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT), mv = tex(W, H, DXGI_FORMAT_R16G16_FLOAT), dep = tex(W, H, DXGI_FORMAT_R32_FLOAT), vel = tex(W, H, DXGI_FORMAT_R16G16_FLOAT);
    std::vector<H4> c(W * H); std::vector<H2> m(W * H), v(W * H); std::vector<float> d(W * H, 0.01f);
    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) { const float g = (x / 8) % 2 ? 1.0f : 0.1f; c[y * W + x] = h4(g, g, g, 0); }
    c[180 * W + 320] = h4(12, 12, 12, 0);
    put(col, c, W); put(mv, m, W); put(dep, d, W); put(vel, v, W);
    const kc::motion_blur::Inputs in{col.srv, mv.srv, dep.srv, vel.srv, RW, RH, W, H, 0.1f};
    ID3D11ShaderResourceView* r = kc::motion_blur::draw(g_ctx, in);
    CHECK(r != nullptr, "blur runs");
    if (!r) return;
    auto o = get<H4>(kc::motion_blur::g_out.tex);
    CHECK(!memcmp(o.data(), c.data(), o.size() * sizeof(H4)), "still picture: unchanged, bit for bit");
    // The camera pans 20 render px, outside the sub-rect garbage: 10 px of it are exposed, limited to 1% of the width.
    for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) m[y * W + x] = x < RW && y < RH ? h2(20.0f / W, 0) : h2(9, 9);
    put(mv, m, W);
    kc::motion_blur::draw(g_ctx, in);
    o = get<H4>(kc::motion_blur::g_out.tex);
    double si = 0, so = 0; int bad = 0, soft = 0;
    for (UINT i = 0; i < W * H; ++i) {
        const float a = XMConvertHalfToFloat(o[i].v[0]); bad += !std::isfinite(a) || a < 0;
        si += XMConvertHalfToFloat(c[i].v[0]); so += a;
    }
    for (UINT x = 200; x < 440; ++x) { const float a = XMConvertHalfToFloat(o[90 * W + x].v[0]); soft += a > 0.12f && a < 0.98f; }
    CHECK(!bad, "pan: all pixels finite");
    CHECK(fabs(so / si - 1) < 0.02, "pan: brightness kept (%.4f)", so / si);
    // 1% of 640 = 6.4 px on stripes of 8 px: most of each stripe, not its middle.
    CHECK(soft > 240 * 0.55 && soft < 240 * 0.95, "pan: stripes softened by about 6 px (%d of 240 pixels)", soft);
    // A person walks in front of a still background: blurred inside, the far background untouched.
    std::fill(m.begin(), m.end(), h2(0, 0));
    for (UINT y = 80; y < 160; ++y) for (UINT x = 180; x < 240; ++x) { m[y * W + x] = h2(30.0f / W, 0); v[y * W + x] = h2(0.6f, 0.5f); d[y * W + x] = 0.05f; }
    put(mv, m, W); put(vel, v, W); put(dep, d, W);
    kc::motion_blur::draw(g_ctx, in);
    o = get<H4>(kc::motion_blur::g_out.tex);
    int inside = 0, away = 0;
    for (UINT x = 285; x < 345; ++x) inside += memcmp(&o[180 * W + x], &c[180 * W + x], 8) != 0;
    for (UINT x = 0; x < 150; ++x) away += memcmp(&o[180 * W + x], &c[180 * W + x], 8) != 0;
    CHECK(inside > 50 && away == 0, "moving person: %d of 60 pixels blurred, %d of the background", inside, away);
}

static std::string prepare_source(const char* path) {
    std::ifstream f(path); std::stringstream ss; ss << f.rdbuf(); const std::string s = ss.str();
    size_t a = s.find("static const char kPrepareCS[] = R\"("); if (a == std::string::npos) return {};
    a = s.find("R\"(", a) + 3; return s.substr(a, s.find(")\";", a) - a);
}
static void hair_tests(const char* path) {
    const std::string src = prepare_source(path);
    ID3DBlob *b = nullptr, *e = nullptr; ID3D11ComputeShader* cs = nullptr;
    if (FAILED(D3DCompile(src.data(), src.size(), "prepare", nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &e))) {
        CHECK(false, "prepare compiles: %s", e ? (char*)e->GetBufferPointer() : ""); return;
    }
    g_dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &cs);
    const UINT W = 640, H = 360, RW = 427, RH = 240;
    T col = tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT), dep = tex(W, H, DXGI_FORMAT_R32_FLOAT), vel = tex(W, H, DXGI_FORMAT_R16G16_UNORM), vd = tex(W, H, DXGI_FORMAT_R32_FLOAT),
      oc = tex(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT), od = tex(W, H, DXGI_FORMAT_R32_FLOAT), om = tex(W, H, DXGI_FORMAT_R16G16_FLOAT);
    const float nz = 0.1f, head = 4.0f / W;
    auto enc = [](float x) { const float s = x > 0 ? 1.f : -1.f; const float k = 0.5f * s * sqrtf(fabsf(x)) + 127 / 255.f; return uint16_t(lroundf(std::clamp(k, 0.f, 1.f) * 65535)); };
    struct U2 { uint16_t x, y; };
    std::vector<U2> v(W * H, U2{0, 0}); std::vector<float> d(W * H, nz / 40);  // background 40 m away
    auto block = [&](UINT x0, UINT x1, float dist, float part) {
        for (UINT y = 100; y < 140; ++y) for (UINT x = x0; x < x1; ++x) { v[y * W + x] = U2{enc(head * part), enc(0)}; d[y * W + x] = nz / dist; }
    };
    block(100, 120, 2.0f, 1.0f);   // head
    block(120, 123, 2.05f, 0.3f);  // strands on the head's depth, 30% opaque
    block(97, 100, 40.0f, 0.4f);   // strands over the background
    block(200, 220, 2.0f, 1.0f);   // a walking person ...
    block(220, 230, 12.0f, 0.0f);  // ... in front of one who
    for (UINT y = 100; y < 140; ++y) for (UINT x = 220; x < 230; ++x) v[y * W + x] = U2{enc(-head * 0.5f), enc(head)};  // walks elsewhere
    put(dep, d, W); put(vel, v, W); put(vd, d, W);
    auto cbuf = [&](const void* p, UINT n) { D3D11_BUFFER_DESC bd{}; bd.ByteWidth = n; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; D3D11_SUBRESOURCE_DATA sd{p, 0, 0}; ID3D11Buffer* r = nullptr; g_dev->CreateBuffer(&bd, &sd, &r); return r; };
    const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    auto run = [&](float near_z) {
        struct { UINT reg, row; float inv[2]; UINT rw, rh; float sign[2], scale[2]; UINT mask; float cut, sky, bias, nz, step; } p =
            {0, 1, {1.f / W, 1.f / H}, RW, RH, {1, 1}, {float(RW) / W, float(RH) / H}, 1, 0, 1e-4f, 0, near_z, 0.002f};
        ID3D11Buffer* cb[2] = {cbuf(identity, 64), cbuf(&p, 64)};
        ID3D11ShaderResourceView* s[5] = {col.srv, dep.srv, vel.srv, vd.srv, nullptr}; ID3D11UnorderedAccessView* u[4] = {oc.uav, od.uav, om.uav, nullptr};
        g_ctx->CSSetShader(cs, nullptr, 0); g_ctx->CSSetConstantBuffers(0, 2, cb); g_ctx->CSSetShaderResources(0, 5, s); g_ctx->CSSetUnorderedAccessViews(0, 4, u, nullptr);
        g_ctx->Dispatch((RW + 7) / 8, (RH + 7) / 8, 1);
        ID3D11ShaderResourceView* ns[5] = {}; ID3D11UnorderedAccessView* nu[4] = {}; g_ctx->CSSetShaderResources(0, 5, ns); g_ctx->CSSetUnorderedAccessViews(0, 4, nu, nullptr);
        cb[0]->Release(); cb[1]->Release();
        return get<H2>(om.tex);
    };
    auto x_at = [&](const std::vector<H2>& r, UINT x) { return XMConvertHalfToFloat(r[120 * W + x].v[0]) / head; };
    auto old = run(0), now = run(nz);
    printf("     before: head %.2f, strands %.2f and %.2f\n", x_at(old, 110), x_at(old, 121), x_at(old, 98));
    CHECK(fabsf(x_at(now, 110) - 1) < 0.02f, "head keeps its motion (%.3f)", x_at(now, 110));
    CHECK(fabsf(x_at(now, 121) - 1) < 0.02f, "strands on the head move with it (%.3f)", x_at(now, 121));
    CHECK(fabsf(x_at(now, 98) - 1) < 0.02f, "strands over the background as well (%.3f)", x_at(now, 98));
    CHECK(fabsf(x_at(now, 221) + 0.5f) < 0.03f, "another person behind keeps their own (%.3f)", x_at(now, 221));
    CHECK(x_at(now, 95) == 0 && x_at(now, 300) == 0 && x_at(now, 10) == 0, "the background beside it and a resting camera: exactly 0");
    int changed = 0;
    for (UINT y = 0; y < RH; ++y) for (UINT x = 0; x < RW; ++x) if (!v[y * W + x].x) changed += memcmp(&old[y * W + x], &now[y * W + x], 4) != 0;
    CHECK(!changed, "pixels without object motion are untouched");
}

int main(int argc, char** argv) {
    camera_tests();
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) return 1;
    blur_tests();
    hair_tests(argc > 1 ? argv[1] : "src\\renderer\\taa_dlss.cpp");
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
