#include "encore/backend_settings.h"

#include <string>

namespace kc::encore {

namespace ec = encore_config;

namespace {

// Encore's keyboard shortcuts and their defaults (Encore 2.5.0's rtx-encore.jsonc), restored by recovery.
struct Hotkey {
    const char* key;
    const char* encore_default;
};
constexpr Hotkey kHotkeys[] = {
    {"hotkeyFixed2", "Ctrl+Alt+2, Ctrl+Alt+Num2"},
    {"hotkeyFixed3", "Ctrl+Alt+3, Ctrl+Alt+Num3"},
    {"hotkeyFixed4", "Ctrl+Alt+4, Ctrl+Alt+Num4"},
    {"hotkeyFixed5", "Ctrl+Alt+5, Ctrl+Alt+Num5"},
    {"hotkeyFixed6", "Ctrl+Alt+6, Ctrl+Alt+Num6"},
    {"hotkeyMultiplierUp", "Ctrl+Alt+PageUp"},
    {"hotkeyMultiplierDown", "Ctrl+Alt+PageDown"},
    {"hotkeyToggleDynamic", "Ctrl+Alt+D"},
    {"hotkeyTargetFpsUp", "Ctrl+Alt+Up, Ctrl+Alt+Plus, Ctrl+Alt+NumAdd"},
    {"hotkeyTargetFpsDown", "Ctrl+Alt+Down, Ctrl+Alt+Minus, Ctrl+Alt+NumSubtract"},
    {"hotkeyGameMode", "Ctrl+Alt+G"},
    {"hotkeyOverlay", "Ctrl+Alt+O"},
    {"hotkeyOverlayPosition", "Ctrl+Alt+P"},
    {"hotkeySrCapture", "Ctrl+Alt+F9"},
    {"hotkeyToggleNr", "Ctrl+Alt+N"},
};

}  // namespace

std::vector<encore_config::Entry> backend_settings_changes(bool own_ui) {
    struct Want {
        const char* section;
        const char* key;
        std::string json;
    };
    // Encore's in-game menu module must stay attached: on the DX11 present route it installs the multiplier request
    // callbacks (0x126A22-0x126A53 -> 0x11E7C88, skipped while disableInGameMenu is set), without which the present
    // route stays at its 2x default whatever the file asks ("present trial ready ... multiplier=menu" only appears
    // with the menu attached; 025c06d's disableInGameMenu made 3x request 2x). So the menu is attached but its key is
    // 255, a virtual-key code no keyboard sends, and its first-launch auto-open is marked done.
    //
    // keyboardShortcuts.disableKeybinds must stay false: Encore's request callback 0x115830 reads it (0x183A0D6,
    // parsed at 0x1505E3) and then requests 2x whatever the multiplier (42731ba set it: 3x ran 2x). Its shortcuts are
    // turned off one by one instead, with empty bindings ("empty disables the action", Encore's own file comment).
    std::vector<Want> want = {
        {"compatibility", "disableInGameMenu", "false"},
        {"keyboardShortcuts", "disableKeybinds", "false"},
    };
    for (const Hotkey& h : kHotkeys) {
        if (own_ui)
            want.push_back({"keyboardShortcuts", h.key, ec::str("")});
        else if (ec::get("keyboardShortcuts", h.key).empty())
            want.push_back({"keyboardShortcuts", h.key, ec::str(h.encore_default)});  // recovery
    }
    if (own_ui) {
        want.push_back({"menuState", "menuKey", "255"});
        want.push_back({"menuState", "menuFirstLaunchShown", "true"});
    } else if (ec::get("menuState", "menuKey") == "255") {
        want.push_back({"menuState", "menuKey", "45"});  // recovery: Encore's default key, Insert
    }
    if (own_ui) {
        want.push_back({"overlay", "showOverlay", "false"});
        // What KCD NativeFG relies on: DLSS-G added to a game without frame generation, from the game's vectors.
        want.push_back({"renderingEngines", "frameGenerationEngine", ec::str("dlss-fg")});
        want.push_back({"frameGeneration", "frameGenerationWithoutGameFg", "true"});
        // Encore's own default, mode "game", pins the present route at 2x whatever the multiplier says, and this mod's menu
        // does not offer it. 2x is what ran, so it is what the menu then shows. Encore applies both live.
        if (const std::string mode = ec::get("frameGeneration", "mode"); mode != "fixed" && mode != "dynamic") {
            want.push_back({"frameGeneration", "mode", ec::str("fixed")});
            want.push_back({"frameGeneration", "multiplier", "2"});
        }
        want.push_back({"dlssSuperResolution", "presentOpticalFlow", ec::str("game")});
        // Clarity is the only DLSS / anti-aliasing provider: no Encore upscaling or SR overrides on its DLSS call.
        want.push_back({"dlssSuperResolution", "nativeSrEnabled", "false"});
        want.push_back({"dlssSuperResolution", "dlssWithoutGameDlss", "false"});
        want.push_back({"dlssSuperResolution", "dlssRenderScale", ec::str("game")});
        want.push_back({"dlssPresets", "dlssSrPreset", ec::str("game")});
        want.push_back({"superResolutionSharpening", "srSharpening", ec::str("off")});
    }
    std::vector<ec::Entry> change;
    for (const Want& w : want) {
        const std::string cur = ec::get(w.section, w.key);
        const std::string want_v = w.json.size() >= 2 && w.json.front() == '"' ? w.json.substr(1, w.json.size() - 2) : w.json;
        if (cur != want_v || !ec::has(w.section, w.key))  // a missing hotkey would get Encore's default binding
            change.push_back({w.section, w.key, w.json});
    }
    return change;
}

}  // namespace kc::encore
