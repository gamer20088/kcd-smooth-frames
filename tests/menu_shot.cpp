// Draws the Delete menu's Display page into menu_<name>.bmp (software D3D11, hidden window), to look at without the
// game. Links the mod's own objects except overlay.cpp (included here for its page variable) and dllmain.cpp.
#include "../src/ui/overlay.cpp"

#include <cstdio>
#include "core/state.h"
#include <vector>

namespace kc { State& state() { static State s; return s; } }  // dllmain.cpp's
using namespace kc;
static ID3D11Device* dev;
static ID3D11DeviceContext* ctx;
static void shot(const char* name, UINT W, UINT H, overlay::Page page = overlay::Page::Display) {
    D3D11_TEXTURE2D_DESC d{W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    ID3D11Texture2D *t, *s;
    dev->CreateTexture2D(&d, nullptr, &t);
    for (int i = 0; i < 40; ++i) {
        ID3D11RenderTargetView* r;
        dev->CreateRenderTargetView(t, nullptr, &r);
        const float grey[4] = {0.3f, 0.33f, 0.3f, 1};
        ctx->ClearRenderTargetView(r, grey);
        r->Release();
        overlay::begin_frame();
        overlay::g_menu_visible = true;
        overlay::g_page = page;
        overlay::draw_hdr_image(ctx, t);
        Sleep(15);
    }
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    dev->CreateTexture2D(&d, nullptr, &s);
    ctx->CopyResource(s, t);
    D3D11_MAPPED_SUBRESOURCE m;
    ctx->Map(s, 0, D3D11_MAP_READ, 0, &m);
    char path[128];
    snprintf(path, sizeof(path), "menu_%s.bmp", name);
    BITMAPFILEHEADER fh{0x4D42, 54 + W * H * 4, 0, 0, 54};
    BITMAPINFOHEADER ih{40, LONG(W), -LONG(H), 1, 32, BI_RGB, 0, 0, 0, 0, 0};
    FILE* f = nullptr;
    fopen_s(&f, path, "wb");
    fwrite(&fh, 14, 1, f);
    fwrite(&ih, 40, 1, f);
    std::vector<uint8_t> row(W * 4);
    for (UINT y = 0; y < H; ++y) {
        const uint8_t* p = static_cast<uint8_t*>(m.pData) + y * m.RowPitch;
        for (UINT x = 0; x < W; ++x) {
            row[x * 4] = p[x * 4 + 2];
            row[x * 4 + 1] = p[x * 4 + 1];
            row[x * 4 + 2] = p[x * 4];
            row[x * 4 + 3] = 255;
        }
        fwrite(row.data(), row.size(), 1, f);
    }
    fclose(f);
    ctx->Unmap(s, 0);
    s->Release();
    t->Release();
}
int main() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"menu_shot";
    RegisterClassW(&wc);
    HWND w = CreateWindowExW(0, L"menu_shot", L"", WS_POPUP, 0, 0, 2560, 1440, nullptr, nullptr, wc.hInstance, nullptr);
    D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx);
    overlay::ensure_init(dev, w);
    config().hdr_enabled = true;
    hdr::settings().peak = 1140;
    hdr::set_active(true);
    shot("hdr_on", 2560, 1440);
    config().hdr_enabled = false;  // switched off, live
    shot("hdr_off", 2560, 1440);
    hdr::set_active(false);
    config().hdr_enabled = true;
    shot("hdr_refused", 2560, 1440);
    taa_dlss::settings().output = taa_dlss::Output::Dlss;
    shot("graphics", 2560, 1440, overlay::Page::Graphics);
    config().limiter_fps = 120;
    config().show_fps = true;
    shot("display", 2560, 1440);
    shot("framegen", 2560, 1440, overlay::Page::FrameGen);
    shot("advanced", 2560, 1440, overlay::Page::Advanced);
    ExitProcess(0);
}
