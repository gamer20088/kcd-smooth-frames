#pragma once
#include <cstdint>
#include <string>
#include <string_view>

// The game's own Advanced Graphics page: its anti-aliasing row is greyed out while DLSS or DLAA does that job.
// The page is a flow graph (Libs/UI/UIActions/MM_AdvancedGraphics.xml) that the game parses once at start. A few nodes
// are added to the text in memory: read our console variable when the page has been built and, if it is 1, call the menu's
// own SetDisable for that row. That greys only the row's name, so its value is dimmed and its hover look removed too,
// through variables added to the menu's description (UIElements/MainMenu.xml), also in memory. No game file is changed,
// none of the page's nodes or edges is touched, and nothing depends on the new nodes: if they do nothing, the page is the
// game's. The way in (ISystem::LoadXmlFromFile) is qahtni/kcd1-dlss's.
namespace kc::menu_page {

inline constexpr char kVariable[] = "ksf_dlss_active";  // 1: the row is greyed out the next time the page opens

// The page with the new nodes, or empty if its layout is not the expected one. dim: the variables below exist.
std::string patch(std::string_view page, bool dim);
// The main menu's description with the variables for the row's look, or empty as above.
std::string patch_element(std::string_view xml);
// Init thread, before the game loads its interface. False (and nothing changed) if the game's code differs.
bool install(uint8_t* whgame);
// Render thread, once per frame.
void update(bool dlss_on);

}  // namespace kc::menu_page
