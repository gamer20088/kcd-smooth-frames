// menu_page.cpp against the player's own WHGame.dll (mapped, none of its code runs) and Advanced Graphics page.
// Arguments: WHGame.dll, the page's XML, the main menu's description (tests/run_offline.py takes them out of the game's paks).
#include "../src/game/menu_page.cpp"

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>
namespace kc {
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
namespace cvars {
int registered, value = -1, writes;
bool ready = true;
void register_int(const char*, const char*, int v) { ++registered; value = v; }
bool set_int(const char*, int v) { if (ready) value = v, ++writes; return ready; }
}  // namespace cvars
}  // namespace kc
using namespace kc::menu_page;
static int g_fail;
#define CHECK(c, m) do { const bool ok_ = (c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", m); g_fail += !ok_; } while (0)

// Where they are in the Steam build of 1.9.8; install() has to find them by itself.
constexpr uint32_t kSystemVtable = 0x268A6A8, kFromFile = 0xEA3D98, kPak = 0x29D1710;
static std::string g_page, g_parsed;
static int g_opened, g_closed, g_stock;
static bool g_parse_fails, g_short;
static void* __fastcall open(void*, const char*, const char*, unsigned) { return g_page.empty() ? nullptr : (++g_opened, &g_page); }
static size_t __fastcall read(void*, void* to, size_t n, void*) { n -= g_short; memcpy(to, g_page.data(), n); return n; }
static size_t __fastcall size(void*, void*) { return g_page.size(); }
static int __fastcall close(void*, void*) { return ++g_closed, 0; }
static void** __fastcall stock(void*, void** r, const char*, bool) { ++g_stock; *r = &g_stock; return r; }
static void** __fastcall parse(void*, void** r, const char* t, size_t n, bool) {
    g_parsed.assign(t, n);
    *r = g_parse_fails ? nullptr : &g_parsed;
    return r;
}
static std::string without(std::string s, const char* from, const char* to) {
    const size_t a = s.find(from), b = s.find(to, a);
    return a == s.npos || b == s.npos ? "?" : s.erase(a, b - a);
}

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    std::ifstream in(argv[2], std::ios::binary);
    const std::string page{std::istreambuf_iterator<char>(in), {}};
    const std::string p = patch(page, true), plain = patch(page, false);
    std::ifstream in2(argv[3], std::ios::binary);
    const std::string element{std::istreambuf_iterator<char>(in2), {}}, e = patch_element(element);
    CHECK(element.size() > 5000 && without(e, "<variables>", "<functions>") == element, "the main menu gets variables, nothing else");
    CHECK(patch_element(e).empty() && patch_element("").empty() && patch_element("<UIElement name=\"MainMenu\"></UIElement><functions>").empty(),
          "not twice, not on other text");
    for (const Dim& d : kDim)
        CHECK(e.find(std::string("name=\"") + d.name + "\"") != e.npos && p.find(std::string("\"MainMenu:") + d.name + "\"") != p.npos &&
              plain.find(d.name) == plain.npos, d.name);
    CHECK(p.find("nodeIn=\"98404\" nodeOut=\"98402\" portIn=\"Set\" portOut=\"OnCall\"") != p.npos &&
          p.find("nodeIn=\"98409\" nodeOut=\"98402\" portIn=\"Set\"") != p.npos && p.find("nodeIn=\"98410\"") == p.npos,
          "dimmed only once the row is disabled");
    CHECK(p.find("nodeIn=\"98401\" nodeOut=\"146\" portIn=\"Get\"") != p.npos &&
          p.find("nodeIn=\"98401\" nodeOut=\"819\" portIn=\"Get\"") != p.npos, "looked at when the page is built and when its value is filled in");
    CHECK(!plain.empty() && plain.find("98404") == plain.npos, "without the variables: the name is still greyed");
    CHECK(page.size() > 10000 && !p.empty(), "the game's page is accepted");
    CHECK(without(without(p, "<Node Id=\"98401\"", "</Nodes>"), "<Edge nodeIn=\"98401\"", "</Edges>") == page,
          "without the added lines it is byte for byte the game's");
    CHECK(p.find("nodeIn=\"98401\" nodeOut=\"146\"") != p.npos, "read when the page's last button is there");
    CHECK(p.find("nodeIn=\"98402\" nodeOut=\"98403\" portIn=\"Call\" portOut=\"true\"") != p.npos &&
          p.find("nodeIn=\"98402\" nodeOut=\"98401\"") == p.npos, "the row is only touched to disable it");
    CHECK(patch(p, true).empty() && patch("", true).empty() && patch("<Graph></Graph>", true).empty(), "not twice, not on other text");
    std::string other = page;
    other.replace(other.find("buttonId=\"SW_AA\""), 16, "buttonId=\"SW_XX\"");
    CHECK(patch(page.substr(0, page.size() / 2), true).empty(), "cut off: refused");
    while (other.find("buttonId=\"SW_AA\"") != other.npos) other.replace(other.find("buttonId=\"SW_AA\""), 16, "buttonId=\"SW_XX\"");
    CHECK(patch(other, true).empty(), "no anti-aliasing row: refused");

    auto* base = reinterpret_cast<uint8_t*>(LoadLibraryExA(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES));
    if (!base) { printf("cannot map\n"); return 2; }
    auto* slots = reinterpret_cast<void**>(base + kSystemVtable);
    update(true);
    CHECK(kc::cvars::writes == 0, "nothing written before install");
    DWORD old;
    VirtualProtect(base + kFromFile, 1, PAGE_EXECUTE_READWRITE, &old);
    base[kFromFile] ^= 1;
    CHECK(!install(base) && slots[kFromFileSlot] == base + kFromFile, "other code: refused, nothing changed");
    base[kFromFile] ^= 1;
    VirtualProtect(slots - 1, 8 * 256, PAGE_READWRITE, &old);
    void** again = reinterpret_cast<void**>(base + kPak) + 64;  // a second place with both loaders
    VirtualProtect(again, 16, PAGE_READWRITE, &old);
    void* const kept[] = {again[0], again[1]};
    again[0] = slots[kFromBufferSlot], again[1] = slots[kFromFileSlot];
    CHECK(!install(base), "two tables with the loaders: refused");
    again[0] = kept[0], again[1] = kept[1];
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    VirtualProtect(nt, sizeof *nt, PAGE_READWRITE, &old);
    ++nt->FileHeader.TimeDateStamp;
    CHECK(!install(base), "a build that is not known: refused");
    --nt->FileHeader.TimeDateStamp;
    const std::vector<void*> before(slots, slots + 213);
    CHECK(install(base) && install(base) && kc::cvars::registered == 1, "installs, once");
    CHECK(reinterpret_cast<uint8_t*>(g_pak) == base + kPak, "the file system is where it was found by hand");
    int changed = 0;
    for (int i = 0; i < 213; ++i) changed += slots[i] != before[i];
    CHECK(changed == 1 && slots[kFromFileSlot] == &from_file && g_from_buffer == (FromBuffer)before[kFromBufferSlot],
          "only LoadXmlFromFile is ours");

    void* methods[64]{};
    methods[kOpen] = &open, methods[kRead] = &read, methods[kSize] = &size, methods[kClose] = &close;
    void** pak = methods;
    VirtualProtect(base + kPak, 8, PAGE_READWRITE, &old);
    *reinterpret_cast<void**>(base + kPak) = &pak;
    g_from_file = &stock, g_from_buffer = &parse;
    void* node = nullptr;
    auto load = [&](const char* f) { g_stock = 0; g_parsed.clear(); return from_file(nullptr, &node, f, true) == &node && node; };
    g_page = page;
    CHECK(load("Libs/UI/UIActions/MM_AdvancedGraphics.xml") && !g_stock && g_parsed == plain, "no main menu seen: only the name");
    CHECK(load("Libs/UI/UIElements/MainMenu.xml") && g_stock == 1 && !g_can_dim, "another main menu: the game's own");
    g_page = element;
    CHECK(load("libs/ui/uiactions/mainmenu.xml") && g_stock == 1, "the main menu's page is not its description");
    CHECK(load("Libs\\UI\\UIElements\\MainMenu.xml") && !g_stock && g_parsed == e && g_can_dim, "the main menu is changed");
    g_page = page;
    CHECK(load("Libs/UI/UIActions/MM_AdvancedGraphics.xml") && !g_stock && g_parsed == p, "then the page is, with the value");
    CHECK(load("libs\\ui\\uiactions\\mm_advancedgraphics.xml") && !g_stock, "whatever its case and slashes");
    CHECK(load("Libs/UI/UIActions/MM_IngameMenu.xml") && g_stock == 1 && g_parsed.empty(), "other pages are not");
    CHECK(load("My_MM_AdvancedGraphics.xml") && g_stock == 1, "nor one with a longer name");
    CHECK(load(nullptr) && g_stock == 1, "no name");
    g_parse_fails = true;
    CHECK(load("MM_AdvancedGraphics.xml") && g_stock == 1, "not parsed: the game's page");
    g_parse_fails = false, g_short = true;
    CHECK(load("MM_AdvancedGraphics.xml") && g_stock == 1, "not read: the game's page");
    g_short = false, g_page.clear();
    CHECK(load("MM_AdvancedGraphics.xml") && g_stock == 1, "not found: the game's page");
    CHECK(g_opened == g_closed, "every opened file is closed");

    kc::cvars::ready = false;
    update(true);
    kc::cvars::ready = true;
    update(true), update(true);
    CHECK(kc::cvars::value == 1 && kc::cvars::writes == 1, "DLSS on: grey, written once");
    update(false), update(false);
    CHECK(kc::cvars::value == 0 && kc::cvars::writes == 2, "Game AA: free again");
    if (argc > 4) std::ofstream(argv[4], std::ios::binary) << p;
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
