// Our menu in frame generation's inputs. Links the mod's own objects except overlay.cpp, hudless.cpp (included here) and
// dllmain.cpp. Checks, for every page while scrolling, with a popup, for the counter and the hint:
//   outside the marked areas the final image equals the HUD-less image we hand over (bit for bit), inside it is opaque.
// Argument "bench": GPU time of the HDR passes at 2560x1440 instead.
#include "../src/ui/overlay.cpp"
#include "../src/renderer/hudless.cpp"

#include <cstdio>
#include <cstring>
#include <vector>

namespace kc { State& state() { static State s; return s; } }
using namespace kc;
static ID3D11Device* dev;
static ID3D11DeviceContext* ctx;
static int g_checks, g_fail;
#define CHECK(c, ...) do { ++g_checks; if (!(c) && ++g_fail <= 20) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

struct Tex { ID3D11Texture2D* t; ID3D11ShaderResourceView* srv; ID3D11RenderTargetView* rtv; };
static Tex make(UINT w, UINT h, DXGI_FORMAT f, const void* px = nullptr, UINT pitch = 0) {
    D3D11_TEXTURE2D_DESC d{w, h, 1, 1, f, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    D3D11_SUBRESOURCE_DATA sd{px, pitch, 0};
    Tex t{};
    if (FAILED(dev->CreateTexture2D(&d, px ? &sd : nullptr, &t.t))) { printf("texture\n"); ExitProcess(2); }
    dev->CreateShaderResourceView(t.t, nullptr, &t.srv);
    dev->CreateRenderTargetView(t.t, nullptr, &t.rtv);
    return t;
}
static std::vector<uint8_t> read(ID3D11Texture2D* t, UINT bpp) {
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* s;
    dev->CreateTexture2D(&d, nullptr, &s);
    ctx->CopyResource(s, t);
    D3D11_MAPPED_SUBRESOURCE m;
    ctx->Map(s, 0, D3D11_MAP_READ, 0, &m);
    std::vector<uint8_t> v(size_t(d.Width) * d.Height * bpp);
    for (UINT y = 0; y < d.Height; ++y)
        memcpy(&v[size_t(y) * d.Width * bpp], static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch, d.Width * bpp);
    ctx->Unmap(s, 0);
    s->Release();
    return v;
}
static std::vector<uint8_t> scene(UINT W, UINT H) {
    std::vector<uint8_t> p(size_t(W) * H * 4);
    for (UINT y = 0; y < H; ++y)
        for (UINT x = 0; x < W; ++x) {
            uint8_t* q = &p[(size_t(y) * W + x) * 4];
            const unsigned n = (x / 7 * 2654435761u) ^ (y / 5 * 40503u);
            q[0] = uint8_t(n >> 8); q[1] = uint8_t(n >> 13); q[2] = uint8_t(n >> 17); q[3] = 255;
        }
    return p;
}
static bool marked(const overlay::Marks& m, LONG x, LONG y) {
    for (int i = 0; i < m.n; ++i)
        if (x >= m.rect[i].left && x < m.rect[i].right && y >= m.rect[i].top && y < m.rect[i].bottom) return true;
    return false;
}

enum What { Menu, Counter, Hint };
static void begin(What w, overlay::Page page, float wheel, bool popup) {
    config().show_fps = w == Counter;
    config().fps_corner = 3;
    config().start_hint = w == Hint;
    overlay::g_hint_done = w != Hint; overlay::g_hint_start = 0;
    overlay::begin_frame();
    overlay::g_menu_visible = w == Menu;
    if (w == Menu && page != overlay::g_page) overlay::g_page = page;
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.55f);
    if (wheel) io.AddMouseWheelEvent(0, wheel);
    (void)popup;
}

static void one(What w, overlay::Page page, bool hdr_on, UINT W, UINT H, const char* name) {
    const auto px = scene(W, H);
    Tex S = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px.data(), W * 4);
    Tex final_ = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM), slot = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM);
    Tex out = make(W, H, DXGI_FORMAT_R10G10B10A2_UNORM), hl = make(W, H, DXGI_FORMAT_R10G10B10A2_UNORM);
    hdr::set_active(hdr_on);
    encore_uir::set_ui_alpha_only(hdr_on);
    hudless::g_enabled = true;
    hudless::g_render_thread = GetCurrentThreadId();
    float largest = 0;
    std::vector<uint8_t> before;
    int moved = 0;
    for (int i = 0; i < 16; ++i) {
        // The engine's frame: scene, nothing of the game's interface.
        ctx->CopyResource(final_.t, S.t);
        ctx->CopyResource(slot.t, S.t);
        begin(w, page, i > 11 ? -1.0f : 0.0f, false);
        hudless::g_ctx = ctx;
        hudless::g_final = hudless::g_last_draw_res = final_.t;
        hudless::g_shared_hud_srv = nullptr;
        hudless::ensure_ui(ctx, final_.t);
        ctx->CopyResource(hudless::g_hud, final_.t);
        if (!hdr_on) { hudless::g_shared_hud_srv = slot.srv; slot.srv->AddRef(); }
        const float zero[4] = {};
        ctx->ClearRenderTargetView(hudless::g_ui_rtv, zero);
        // The order of hudless::on_end_frame.
        const overlay::Marks* m = overlay::prepare(ctx, W, H);
        CHECK(m && (m->n > 0 || i == 0), "%s: nothing marked", name);  // ImGui hides a new auto-sized window for a frame
        if (!m) break;
        if (!hdr_on) CHECK(hudless::mark_before_close(ctx, *m), "%s: not markable", name);
        ID3D11Texture2D* layer = hudless::close_ui_layer(ctx);
        CHECK(layer != nullptr, "%s: no layer", name);
        if (hdr_on) {
            hdr::set_layers(hudless::g_hud_srv, hudless::g_ui_alpha_srv);
            CHECK(hdr::write_hudless(ctx, hl.t, m->shade ? &overlay::draw_shade : nullptr), "write_hudless");
            layer = hudless::marked_alpha(ctx, *m);
            CHECK(hdr::present(ctx, final_.srv, out.t, overlay::wants_hdr_image() ? &overlay::draw_hdr_image : nullptr), "present");
        } else {
            overlay::on_end_frame();  // the regular call: must not draw a second time
        }
        CHECK(overlay::prepare(ctx, W, H) == m, "laid out twice in one frame");
        if (i > 4 && i < 11) { Sleep(12); hudless::rel(hudless::g_shared_hud_srv); continue; }  // fade in
        const auto F = read(hdr_on ? out.t : final_.t, 4), HL = read(hdr_on ? hl.t : slot.t, 4), A = read(layer, hdr_on ? 1 : 4);
        int worst = 0;
        size_t area = 0, bad_out = 0, bad_a = 0, bad_sum = 0, menu = 0;
        for (UINT y = 0; y < H; ++y)
            for (UINT x = 0; x < W; ++x) {
                const size_t k = size_t(y) * W + x;
                const bool in = marked(*m, LONG(x), LONG(y));
                area += in;
                if (memcmp(&F[k * 4], &HL[k * 4], 4)) {
                    ++menu;
                    if (!in && hdr_on && !m->shade) {  // two passes against one: rounding, at most one 10-bit step
                        uint32_t p, q;
                        memcpy(&p, &F[k * 4], 4);
                        memcpy(&q, &HL[k * 4], 4);
                        for (int c = 0; c < 30; c += 10)
                            worst = std::max(worst, abs(int(p >> c & 1023) - int(q >> c & 1023)));
                    } else {
                        bad_out += !in;
                    }
                }
                const uint8_t a = hdr_on ? A[k] : A[k * 4 + 3];
                if (in ? a != 255 : a != 0) ++bad_a;
                if (!hdr_on)
                    for (int c = 0; c < 3; ++c)  // what DLSS-G rebuilds
                        if (abs(int(F[k * 4 + c]) - int(A[k * 4 + c] + (255 - a) * HL[k * 4 + c] / 255)) > 1 + 4 * !in) { ++bad_sum; break; }
            }
        CHECK(!bad_out, "%s frame %d: %zu pixels of ours outside the marks", name, i, bad_out);
        CHECK(worst <= 1, "%s frame %d: %d steps between final and HUD-less image", name, i, worst);
        CHECK(!bad_a, "%s frame %d: opacity wrong at %zu pixels", name, i, bad_a);
        CHECK(!bad_sum, "%s frame %d: %zu pixels not rebuilt", name, i, bad_sum);
        CHECK(menu > 500 || !m->n, "%s frame %d: nothing drawn", name, i);
        largest = std::max(largest, float(area) / (float(W) * H));
        if (i > 11 && !before.empty() && before != F) ++moved;
        before = F;
        hudless::rel(hudless::g_shared_hud_srv);
    }
    printf("%-28s %s %ux%u: marked %.1f %% of the image, %d of 4 wheel steps moved it\n", name, hdr_on ? "HDR" : "SDR", W, H, 100 * largest, moved);
    CHECK(largest < (w == Menu ? 0.60f : 0.03f), "%s marks %.1f %%", name, 100 * largest);
    for (Tex* t : {&S, &final_, &slot, &out, &hl}) { t->srv->Release(); t->rtv->Release(); t->t->Release(); }
    hudless::release_ui();
    overlay::on_resize_begin();
}

static double gpu_ms(void (*f)()) {
    ID3D11Query *dj, *a, *b;
    D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, t{D3D11_QUERY_TIMESTAMP, 0};
    dev->CreateQuery(&q, &dj); dev->CreateQuery(&t, &a); dev->CreateQuery(&t, &b);
    std::vector<double> v;
    for (int i = 0; i < 60; ++i) {
        ctx->Begin(dj); ctx->End(a);
        for (int k = 0; k < 10; ++k) f();
        ctx->End(b); ctx->End(dj);
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d; UINT64 x, y;
        while (ctx->GetData(dj, &d, sizeof d, 0) != S_OK) Sleep(0);
        while (ctx->GetData(a, &x, 8, 0) != S_OK) Sleep(0);
        while (ctx->GetData(b, &y, 8, 0) != S_OK) Sleep(0);
        if (!d.Disjoint) v.push_back(double(y - x) * 1000 / d.Frequency / 10);
    }
    std::sort(v.begin(), v.end());
    return v.empty() ? -1 : v[v.size() / 2];
}
static Tex b_fin, b_hud, b_a, b_dlss, b_out, b_slot;
static bool b_lit;
static void bench() {
    const UINT W = 2560, H = 1440;
    const auto px = scene(W, H);
    b_fin = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px.data(), W * 4);
    b_hud = make(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, px.data(), W * 4);
    b_a = make(W, H, DXGI_FORMAT_R8_UNORM);
    b_dlss = make(W, H, DXGI_FORMAT_R16G16B16A16_FLOAT);
    b_out = make(W, H, DXGI_FORMAT_R10G10B10A2_UNORM);
    b_slot = make(W, H, DXGI_FORMAT_R10G10B10A2_UNORM);
    hdr::set_active(true);
    static auto layers = [] { hdr::on_scene_image(b_dlss.srv); hdr::set_layers(b_hud.srv, b_a.srv); };
    gpu_ms([] { layers(); hdr::present(ctx, b_fin.srv, b_out.t, nullptr); });  // clocks up
    printf("HUD-less image for frame generation: %.3f ms\n", gpu_ms([] { layers(); hdr::write_hudless(ctx, b_slot.t); }));
    printf("HDR output at Present:               %.3f ms\n", gpu_ms([] { layers(); hdr::present(ctx, b_fin.srv, b_out.t, nullptr); }));
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool gpu = argc > 1 && !strcmp(argv[1], "bench");
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"menu_marks";
    RegisterClassW(&wc);
    const UINT W = argc > 1 && !strcmp(argv[1], "1080") ? 1920 : 2560, H = W * 9 / 16;
    HWND w = CreateWindowExW(0, L"menu_marks", L"", WS_POPUP, 0, 0, W, H, nullptr, nullptr, wc.hInstance, nullptr);
    D3D11CreateDevice(nullptr, gpu ? D3D_DRIVER_TYPE_HARDWARE : D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    if (!hdr::prepare()) return 2;
    hdr::settings().paper_white = 360;  // interface dimmer than the scene
    hdr::settings().ui_white = 160;
    hdr::settings().peak = 1140;
    if (gpu) { bench(); ExitProcess(0); }
    overlay::ensure_init(dev, w);
    for (bool on : {true, false}) {
        one(Menu, overlay::Page::Display, on, W, H, "menu, Display");
        one(Menu, overlay::Page::Advanced, on, W, H, "menu, Advanced");
        one(Menu, overlay::Page::FrameGen, on, W, H, "menu, Frame generation");
        CHECK(input::status().captured, "open menu captures input");
        // Standalone fast present with no hint or counter skips rendering entirely after closing.
        overlay::g_menu_visible = false;
        overlay::begin_frame();
        CHECK(!input::status().captured, "closing releases input even without another overlay draw");
        one(Counter, overlay::Page::Display, on, W, H, "frame counter");
        one(Hint, overlay::Page::Display, on, W, H, "start hint");
    }
    printf("%s: %d checks, %d failed\n", g_fail ? "FAIL" : "PASS", g_checks, g_fail);
    ExitProcess(g_fail != 0);
}
