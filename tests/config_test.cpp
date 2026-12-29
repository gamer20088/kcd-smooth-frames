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
    DeleteFileW(g_path.c_str());
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
