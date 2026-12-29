// config.cpp with small ini files beside the test program: what an update does with settings that left the menu.
#include "core/config.h"

#include <windows.h>

#include <cstdio>
#include <string>
namespace kc { void logf(const char*, ...) {} }
using namespace kc;
static int g_fail;
#define CHECK(c, m) do { const bool ok_ = (c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", m); g_fail += !ok_; } while (0)
static std::wstring g_path;
static void load(const char* text) {
    FILE* f = nullptr;
    _wfopen_s(&f, g_path.c_str(), L"wb");
    fputs(text, f);
    fclose(f);
    config() = Config{};
    config_load(g_path);
}
static bool has(const wchar_t* key) {
    wchar_t v[16];
    GetPrivateProfileStringW(L"dlss", key, L"none", v, 16, g_path.c_str());
    return wcscmp(v, L"none") != 0;
}
int main() {
    wchar_t p[MAX_PATH];
    GetFullPathNameW(L"config_test.ini", MAX_PATH, p, nullptr);
    g_path = p;
    load("");
    CHECK(config().far_shadows, "new install: lighter far shadows on");
    load("[ui]\r\nconfig_rev=4\r\n[performance]\r\nfar_shadows=0\r\n[dlss]\r\ndlaa_motion_blur=0\r\ndlss_motion_blur=1\r\ncut_guard=0\r\n");
    CHECK(config().far_shadows, "2.5.0 file with the old default: on");
    CHECK(!has(L"dlaa_motion_blur") && !has(L"dlss_motion_blur"), "our motion blur settings are gone");
    CHECK(!config().cut_guard, "a chosen cut guard setting is kept");
    config().far_shadows = false;
    config_save();
    config() = Config{};
    config_load(g_path);
    CHECK(!config().far_shadows, "switched off in the file after the update: stays off");
    load("[dlss]\r\nclamp_band=bad\r\nsky_depth=\r\nsky_bias=0.8e-\r\nmip_bias_offset=-1oops\r\n");
    CHECK(config().clamp_band == 1.f, "invalid band keeps full edge coverage");
    CHECK(config().sky_depth == 1e-4f, "empty sky depth keeps the safe reprojection depth");
    CHECK(config().sky_bias == 0 && config().mip_bias_offset == 0, "partial numbers fall back");
    load("[dlss]\r\nclamp_band=.25 ; experiment\r\nsky_depth=2e-4\r\nsky_bias=2\r\nmip_bias_offset=-2\r\n");
    CHECK(config().clamp_band == .25f && config().sky_depth == 2e-4f, "comments and exponents still work");
    CHECK(config().sky_bias == 1 && config().mip_bias_offset == -1.5f, "finite values still clamp");
    load("[dlss]\r\nclamp_band=0.400000000000000000000000000000000000000000000000000000000000000000000000000oops\r\nsky_depth=1e-999\r\n");
    CHECK(config().clamp_band == 1 && config().sky_depth == 1e-4f, "truncated values and underflow fall back");
    load("[ui]\r\ntoggle_key=0\r\nfg_toggle_key=0\r\n");
    CHECK(config().toggle_key == VK_DELETE && !config().fg_toggle_key, "only the optional shortcut can be cleared");
    load("[ui]\r\ntoggle_key=-1\r\nfg_toggle_key=999\r\n");
    CHECK(config().toggle_key == VK_DELETE && !config().fg_toggle_key, "out of range shortcuts use defaults");
    load("[ui]\r\ntoggle_key=255\r\nfg_toggle_key=255\r\n");
    CHECK(config().toggle_key == VK_DELETE && !config().fg_toggle_key, "reserved key 255 is not a shortcut");
    load("[ui]\r\nconfig_rev=5\r\ntoggle_key=119\r\nfg_toggle_key=118\r\n");
    CHECK(config().toggle_key == VK_F8 && config().fg_toggle_key == VK_F7, "custom F8 and F7 survive on current files");
    DeleteFileW(g_path.c_str());
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
