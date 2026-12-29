// Regression test for the 3x path (42731ba ran 2x whatever was selected).
//
// Root cause (static analysis of RTX Encore 2.5.0 version.dll, confirmed by the 42731ba gameplay log: "Live control
// requested: multiplier=3x" followed only by present-route receipts "requested=x2 ... actualPresented=2"):
// Encore's DX11 present route takes its factor from the multiplier request callback 0x115830 (installed at
// 0x11E7C88), which requests 2 instead of clamp(multiplier, 1, 6) whenever
//   keyboardShortcuts.disableKeybinds (0x183A0D6, parsed at 0x1505E3), frameGeneration.mode "game" (0x11C8A4C)
//   or dynamic mode (0x18347BA) is in force.
//
// This test:
//   1. applies backend_settings_changes(own_ui) to a copy of a real rtx-encore.jsonc (argument 1) and checks the
//      result is invisible (menu key 255, overlay off, every shortcut empty) AND that disableKeybinds stays false;
//   2. evaluates Encore's request rule (a model of 0x115830) on the resulting file for multipliers 2-6;
//   3. with a version.dll path (argument 2), checks the model against the binary: the four RIP-relative loads the rule
//      depends on are where and what the model assumes (fails if Encore changes).
//   cl /std:c++20 /EHsc /I..\..\src ..\..\tests\encore_multiplier_test.cpp ..\..\src\encore\backend_settings.cpp
//      ..\..\src\encore\encore_config.cpp
#include <windows.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "encore/backend_settings.h"
#include "encore/encore_config.h"

namespace kc {
void logf(const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    printf("  log: ");
    vprintf(fmt, a);
    printf("\n");
    va_end(a);
}
}  // namespace kc

namespace ec = kc::encore_config;
static int g_fail;
#define CHECK(c, ...)                                   \
    do {                                                \
        if (!(c)) {                                     \
            printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
            ++g_fail;                                   \
        }                                               \
    } while (0)

static std::string read_all(const std::wstring& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream s;
    s << f.rdbuf();
    return s.str();
}

static const char* const kHotkeys[] = {"hotkeyFixed2",        "hotkeyFixed3",        "hotkeyFixed4",
                                       "hotkeyFixed5",        "hotkeyFixed6",        "hotkeyMultiplierUp",
                                       "hotkeyMultiplierDown", "hotkeyToggleDynamic", "hotkeyTargetFpsUp",
                                       "hotkeyTargetFpsDown", "hotkeyGameMode",      "hotkeyOverlay",
                                       "hotkeyOverlayPosition", "hotkeySrCapture",   "hotkeyToggleNr"};

// Model of Encore's request callback 0x115830 (requested factor; its maximum half is not modelled).
static int encore_request(const std::string& mode, int multiplier, bool disable_keybinds) {
    if (mode == "game" || disable_keybinds || mode == "dynamic")
        return 2;
    return std::clamp(multiplier, 1, 6);
}

static int request_from_file() {
    return encore_request(ec::get("frameGeneration", "mode"), atoi(ec::get("frameGeneration", "multiplier").c_str()),
                          ec::get("keyboardShortcuts", "disableKeybinds") == "true");
}

// PE helpers for the binary check.
struct Pe {
    std::string d;
    uint32_t rva_to_off(uint32_t rva) const {
        const uint32_t pe = *reinterpret_cast<const uint32_t*>(&d[0x3C]);
        const uint16_t n = *reinterpret_cast<const uint16_t*>(&d[pe + 6]);
        const uint16_t opt = *reinterpret_cast<const uint16_t*>(&d[pe + 20]);
        for (uint16_t i = 0; i < n; ++i) {
            const char* s = &d[pe + 24 + opt + i * 40];
            const uint32_t va = *reinterpret_cast<const uint32_t*>(s + 12), raw = *reinterpret_cast<const uint32_t*>(s + 16),
                           ptr = *reinterpret_cast<const uint32_t*>(s + 20);
            if (rva >= va && rva < va + raw)
                return ptr + rva - va;
        }
        return 0;
    }
    bool load(uint32_t rva, const uint8_t* op, size_t op_n, size_t len, uint32_t target) const {
        const uint32_t o = rva_to_off(rva);
        if (!o || o + len > d.size() || memcmp(&d[o], op, op_n) != 0)
            return false;
        int32_t rel;
        memcpy(&rel, &d[o + len - 4], 4);
        return rva + len + rel == target;
    }
};

int main(int argc, char** argv) {
    if (argc < 2) {
        printf("usage: encore_multiplier_test <copy of rtx-encore.jsonc (modified)> [version.dll]\n");
        return 2;
    }
    wchar_t w[MAX_PATH];
    MultiByteToWideChar(CP_UTF8, 0, argv[1], -1, w, MAX_PATH);
    ec::set_path(w);

    // The 42731ba state reproduces the regression in the model.
    ec::set("keyboardShortcuts", "disableKeybinds", "true");
    ec::set("frameGeneration", "mode", ec::str("fixed"));
    ec::set("frameGeneration", "multiplier", "3");
    CHECK(request_from_file() == 2, "42731ba settings should model as 2x (got %d)", request_from_file());

    // Invisible backend settings.
    std::vector<ec::Entry> c = kc::encore::backend_settings_changes(true);
    CHECK(!c.empty(), "changes expected from the 42731ba state");
    CHECK(ec::set_many(c), "apply");
    CHECK(kc::encore::backend_settings_changes(true).empty(), "idempotent: a second pass changes nothing");
    CHECK(ec::get("keyboardShortcuts", "disableKeybinds") == "false", "disableKeybinds must be false (pins 2x)");
    CHECK(ec::get("compatibility", "disableInGameMenu") == "false", "menu module attached (request callback)");
    CHECK(ec::get("menuState", "menuKey") == "255", "menu unreachable");
    CHECK(ec::get("overlay", "showOverlay") == "false", "overlay off");
    for (const char* k : kHotkeys)
        CHECK(ec::has("keyboardShortcuts", k) && ec::get("keyboardShortcuts", k).empty(), "%s must be empty", k);
    for (int m = 2; m <= 6; ++m) {
        ec::set("frameGeneration", "multiplier", std::to_string(m));
        CHECK(request_from_file() == m, "fixed %dx must request %dx (got %d)", m, m, request_from_file());
    }

    // A new install: Encore's default mode "game" would pin 2x. A choice made in the menu is kept.
    ec::set("frameGeneration", "mode", ec::str("game"));
    ec::set("frameGeneration", "multiplier", "4");
    ec::set_many(kc::encore::backend_settings_changes(true));
    CHECK(ec::get("frameGeneration", "mode") == "fixed" && request_from_file() == 2, "mode game becomes fixed 2x");
    ec::set("frameGeneration", "multiplier", "3");
    CHECK(kc::encore::backend_settings_changes(true).empty() && request_from_file() == 3, "3x is kept");
    ec::set("frameGeneration", "mode", ec::str("dynamic"));
    CHECK(kc::encore::backend_settings_changes(true).empty(), "dynamic is kept");
    ec::set("frameGeneration", "mode", ec::str("fixed"));

    // Recovery gives Encore's shortcuts and menu key back.
    c = kc::encore::backend_settings_changes(false);
    CHECK(ec::set_many(c), "apply recovery");
    CHECK(ec::get("keyboardShortcuts", "hotkeyFixed3") == "Ctrl+Alt+3, Ctrl+Alt+Num3", "recovery hotkey");
    CHECK(ec::get("menuState", "menuKey") == "45", "recovery menu key");
    CHECK(ec::get("keyboardShortcuts", "disableKeybinds") == "false", "recovery keeps disableKeybinds false");

    if (argc > 2) {
        wchar_t v[MAX_PATH];
        MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, v, MAX_PATH);
        Pe pe{read_all(v)};
        CHECK(pe.d.size() > 0x1000, "version.dll readable");
        if (pe.d.size() > 0x1000) {
            static const uint8_t mov_ebp[] = {0x8B, 0x2D}, movzx_r14d[] = {0x44, 0x0F, 0xB6, 0x35},
                                 movzx_eax[] = {0x0F, 0xB6, 0x05};
            CHECK(pe.load(0x115848, mov_ebp, 2, 6, 0x11C89A0), "callback reads the multiplier at 0x11C89A0");
            CHECK(pe.load(0x11584E, movzx_r14d, 4, 8, 0x18347BA), "callback reads dynamic at 0x18347BA");
            CHECK(pe.load(0x11593A, movzx_eax, 3, 7, 0x11C8A4C), "callback reads game mode at 0x11C8A4C");
            CHECK(pe.load(0x115945, movzx_eax, 3, 7, 0x183A0D6), "callback reads disableKeybinds at 0x183A0D6");
            static const uint8_t lea_rcx[] = {0x48, 0x8D, 0x0D};
            CHECK(pe.load(0x1505E3, lea_rcx, 3, 7, 0x183A0D6) && pe.load(0x15065D, lea_rcx, 3, 7, 0x183A0D6),
                  "parser stores disableKeybinds into 0x183A0D6");
        }
    }
    printf(g_fail ? "encore_multiplier_test: %d FAILED\n" : "encore_multiplier_test: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
