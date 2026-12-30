#include "game/menu_page.h"

#include <windows.h>

#include <cstring>

#include "core/log.h"
#include "game/builds.h"
#include "game/cvars.h"

namespace kc::menu_page {

namespace {

// gEnv->pCryPak is this far before gEnv->pConsole (builds.h): eleven pointers, the same in every build of 1.9.8.
constexpr uint32_t kPakBeforeConsole = 0x58;
// SetDisable greys only the row's name, and a disabled row is still highlighted: a white stroke behind it, a near-black
// name, a golden value. So the stroke and arrows are hidden, the value is dimmed to the name's grey, and the row gets a
// type the menu's script does not know: it recolours and changes rows by type, so this one keeps its look under the mouse.
// The script never sets opacity. The row is made anew each time the page opens.
struct Dim {
    const char *name, *path, *type, *value;
};
constexpr Dim kDim[] = {{"ksf_aa_type", "_root.Container0.SW_AA.type", "string", "Locked"},
                        {"ksf_aa_stroke", "_root.Container0.SW_AA.bg._alpha", "int", "0"},
                        {"ksf_aa_left", "_root.Container0.SW_AA.arrowLeft._alpha", "int", "0"},
                        {"ksf_aa_right", "_root.Container0.SW_AA.arrowRight._alpha", "int", "0"},
                        {"ksf_aa_colour", "_root.Container0.SW_AA.tfValue.textColor", "int", "16777215"},
                        {"ksf_aa_value", "_root.Container0.SW_AA.tfValue._alpha", "int", "55"}};
constexpr int kFromBufferSlot = 111, kFromFileSlot = 112;
constexpr int kOpen = 37, kRead = 40, kSize = 47, kClose = 56;  // ICryPak: FOpen, FRead (bytes), FGetSize, FClose
// CSystem's two XML loaders, all of their code: found by it, and CSystem's vtable by the two of them side by side.
constexpr uint8_t kFromBufferCode[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x89, 0xB0, 0x08, 0x00, 0x00, 0x48,
                                       0x8B, 0xDA, 0x8A, 0x44, 0x24, 0x60, 0x88, 0x44, 0x24, 0x20, 0x4C, 0x8B, 0x11, 0x41,
                                       0xFF, 0x52, 0x10, 0x48, 0x8B, 0xC3, 0x48, 0x83, 0xC4, 0x30, 0x5B, 0xC3};
constexpr uint8_t kFromFileCode[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8B, 0x89, 0xB0, 0x08, 0x00,
                                     0x00, 0x48, 0x8B, 0xDA, 0xC6, 0x44, 0x24, 0x20, 0x01, 0x48, 0x8B, 0x01,
                                     0xFF, 0x50, 0x08, 0x48, 0x8B, 0xC3, 0x48, 0x83, 0xC4, 0x30, 0x5B, 0xC3};
constexpr std::string_view kPage = "MM_AdvancedGraphics.xml", kElement = "UIElements/MainMenu.xml";

// Both return the address of the XmlNodeRef they fill in.
using FromFile = void**(__fastcall*)(void* system, void** result, const char* file, bool reuse_strings);
using FromBuffer = void**(__fastcall*)(void* system, void** result, const char* text, size_t size, bool reuse_strings);
using Open = void*(__fastcall*)(void* pak, const char* name, const char* mode, unsigned flags);
using Read = size_t(__fastcall*)(void* pak, void* to, size_t size, void* file);
using Size = size_t(__fastcall*)(void* pak, void* file);
using Close = int(__fastcall*)(void* pak, void* file);

void** g_pak;  // &gEnv->pCryPak; set once installed
bool g_can_dim;  // the main menu has the variables of kDim
FromFile g_from_file;
FromBuffer g_from_buffer;
std::string g_text, g_element;  // kept: the parser may point into them (reuse_strings)

template <class F> F method(void* object, int slot) { return reinterpret_cast<F>((*static_cast<void***>(object))[slot]); }

std::string read_page(const char* file) {
    void* pak = *g_pak;
    void* f = pak ? method<Open>(pak, kOpen)(pak, file, "rb", 0) : nullptr;
    if (!f)
        return {};
    const size_t size = method<Size>(pak, kSize)(pak, f);
    std::string text;
    if (size > 1000 && size < (4u << 20)) {
        text.resize(size);
        if (method<Read>(pak, kRead)(pak, text.data(), size, f) != size)
            text.clear();
    }
    method<Close>(pak, kClose)(pak, f);
    return text;
}

bool is_file(const char* file, std::string_view want) {
    std::string name = file ? file : "";
    for (char& c : name)
        c = c == '\\' ? '/' : c;
    if (name.size() < want.size() || _stricmp(name.c_str() + name.size() - want.size(), want.data()) != 0)
        return false;
    return name.size() == want.size() || name[name.size() - want.size() - 1] == '/';
}

void** __fastcall from_file(void* system, void** result, const char* file, bool reuse_strings) {
    if (is_file(file, kElement)) {  // loaded before the pages
        g_element = patch_element(read_page(file));
        void** r = g_element.empty() ? nullptr
                                     : g_from_buffer(system, result, g_element.data(), g_element.size(), reuse_strings);
        g_can_dim = r && *r;
        if (g_can_dim)
            return r;
        logf("game menu: main menu not as expected; only the anti-aliasing row's name is greyed");
    } else if (is_file(file, kPage)) {
        std::string text = patch(read_page(file), g_can_dim);
        if (text.empty()) {
            logf("game menu: Advanced Graphics has another layout; its anti-aliasing row stays as it is");
        } else {
            g_text = std::move(text);
            void** r = g_from_buffer(system, result, g_text.data(), g_text.size(), reuse_strings);
            const bool ok = r && *r;
            logf("game menu: anti-aliasing row %s", ok ? "follows DLSS / DLAA" : "not changed (page not parsed)");
            if (ok)
                return r;
        }
    }
    return g_from_file(system, result, file, reuse_strings);
}

// The number in the last <Node Id="..."> before `at`.
std::string node_before(std::string_view page, size_t at) {
    constexpr std::string_view tag = "<Node Id=\"";
    const size_t node = page.rfind(tag, at);
    if (node == page.npos)
        return {};
    const size_t from = node + tag.size(), to = page.find('"', from);
    const std::string_view id = page.substr(from, to - from);
    return !id.empty() && id.size() < 10 && id.find_first_not_of("0123456789") == id.npos ? std::string(id) : std::string();
}

}  // namespace

std::string patch_element(std::string_view xml) {
    const size_t menu = xml.find("<UIElement name=\"MainMenu\""), functions = xml.find("<functions>", menu);
    if (menu == xml.npos || functions == xml.npos || functions > xml.find("</UIElement>", menu) ||
        xml.find("<variables") != xml.npos)
        return {};
    std::string out(xml.substr(0, functions));
    out += "<variables>";
    for (const Dim& d : kDim)
        out += std::string("<variable name=\"") + d.name + "\" varname=\"" + d.path + "\" type=\"" + d.type + "\" />";
    out += "</variables>\r\n";
    return out += xml.substr(functions);
}

std::string patch(std::string_view page, bool dim) {
    // The page's last button is made after every row, so the row exists when its OnCall fires.
    const size_t row = page.find("buttonId=\"SW_AA\""), back = page.find("id=\"IDD_Back\"");
    const size_t nodes = page.find("</Nodes>"), edges = page.find("</Edges>");
    if (page.find("<Graph") == page.npos || row == page.npos || back == page.npos || nodes == page.npos ||
        edges == page.npos || row > nodes || back > nodes || nodes > edges ||
        page.find("Id=\"98401\"") != page.npos || page.find("Id=\"98402\"") != page.npos ||
        page.find("Id=\"98403\"") != page.npos || page.find("Id=\"98404\"") != page.npos)
        return {};
    const std::string last = node_before(page, back);
    const size_t last_node = page.rfind("<Node ", back);
    if (last.empty() || page.substr(last_node, back - last_node).find("MainMenu:AddButton\"") == page.npos)
        return {};
    // The page fills in the row's value after that, and again on Reset, which also colours it: look again then.
    size_t fill = page.find("MainMenu:SetChoice\"");
    while (fill != page.npos && page.substr(fill, page.find("</Node>", fill) - fill).find("id=\"SW_AA\"") == page.npos)
        fill = page.find("MainMenu:SetChoice\"", fill + 1);
    const std::string filled = fill == page.npos ? std::string() : node_before(page, fill);
    if (filled.empty())
        return {};
    // Called only to disable: the page makes its rows anew each time it opens, and "enable" would also reset the colour
    // of the row's text, which is unreadable while the row is selected (it is, when the page opens).
    std::string out(page.substr(0, nodes));
    out += "<Node Id=\"98401\" Class=\"Debug:ConsoleVariable\" pos=\"1510,2000,0\" flags=\"0\">\r\n<Inputs CVar=\"";
    out += kVariable;
    out += "\" Value=\"0\" />\r\n</Node>\r\n"
           "<Node Id=\"98402\" Class=\"UI:Functions:MainMenu:SetDisable\" pos=\"1990,2000,0\" flags=\"0\">\r\n"
           "<Inputs instanceID=\"-1\" buttonId=\"SW_AA\" containerIndex=\"0\" disable=\"1\" />\r\n</Node>\r\n"
           "<Node Id=\"98403\" Class=\"Math:Equal\" pos=\"1750,2000,0\" flags=\"0\">\r\n"
           "<Inputs A=\"0\" B=\"1\" />\r\n</Node>\r\n";
    int id = 98404;
    for (const Dim& d : kDim)
        if (dim)
            out += "<Node Id=\"" + std::to_string(id++) +
                   "\" Class=\"UI:Variable:Var\" pos=\"2230,2000,0\" flags=\"0\">\r\n"
                   "<Inputs uiVariables_Variable=\"MainMenu:" + d.name + "\" instanceID=\"-1\" Value=\"" + d.value +
                   "\" />\r\n</Node>\r\n";
    out += page.substr(nodes, edges - nodes);
    for (const std::string& from : {last, filled})
        out += "<Edge nodeIn=\"98401\" nodeOut=\"" + from + "\" portIn=\"Get\" portOut=\"OnCall\" enabled=\"1\" />\r\n";
    out += "<Edge nodeIn=\"98403\" nodeOut=\"98401\" portIn=\"A\" portOut=\"CurValue\" enabled=\"1\" />\r\n"
           "<Edge nodeIn=\"98402\" nodeOut=\"98403\" portIn=\"Call\" portOut=\"true\" enabled=\"1\" />\r\n";
    while (id-- > 98404)  // after SetDisable, which picks the name's colour
        out += "<Edge nodeIn=\"" + std::to_string(id) +
               "\" nodeOut=\"98402\" portIn=\"Set\" portOut=\"OnCall\" enabled=\"1\" />\r\n";
    out += page.substr(edges);
    return out;
}

// CSystem's vtable, or nullptr unless both loaders and the vtable are there exactly once.
static void** find_vtable(uint8_t* game, const IMAGE_NT_HEADERS64* nt) {
    uint8_t *from_buffer = nullptr, *from_file = nullptr;
    void** slots = nullptr;
    int buffers = 0, files = 0, tables = 0;
    auto each = [&](bool code, auto&& look) {
        const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
        for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s)
            if (((s->Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) == code && (s->Characteristics & IMAGE_SCN_MEM_READ))
                look(game + s->VirtualAddress, game + s->VirtualAddress + s->Misc.VirtualSize);
    };
    static_assert(sizeof(kFromBufferCode) >= sizeof(kFromFileCode) && kFromBufferCode[0] == kFromFileCode[0]);
    each(true, [&](uint8_t* at, uint8_t* end) {
        for (; at + sizeof(kFromBufferCode) <= end; ++at) {
            at = static_cast<uint8_t*>(memchr(at, kFromBufferCode[0], end - at - sizeof(kFromBufferCode) + 1));
            if (!at)
                break;
            if (memcmp(at, kFromBufferCode, sizeof(kFromBufferCode)) == 0)
                from_buffer = at, ++buffers;
            else if (memcmp(at, kFromFileCode, sizeof(kFromFileCode)) == 0)
                from_file = at, ++files;
        }
    });
    if (buffers != 1 || files != 1)
        return nullptr;
    static_assert(kFromFileSlot == kFromBufferSlot + 1);
    each(false, [&](uint8_t* begin, uint8_t* end) {
        auto** last = reinterpret_cast<void**>(end - 2 * sizeof(void*));
        for (auto** p = reinterpret_cast<void**>(begin) + kFromBufferSlot; p <= last; ++p)
            if (p[0] == from_buffer && p[1] == from_file)
                slots = p - kFromBufferSlot, ++tables;
    });
    return tables == 1 ? slots : nullptr;
}

bool install(uint8_t* whgame) {
    if (!whgame || g_pak)
        return g_pak != nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(whgame);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(whgame + dos->e_lfanew);
    const builds::Build* build = builds::find(nt->FileHeader.TimeDateStamp);
    void** slots = build ? find_vtable(whgame, nt) : nullptr;
    if (!slots) {
        logf("game menu: game code differs; its anti-aliasing row stays as it is");
        return false;
    }
    DWORD old;
    if (!VirtualProtect(&slots[kFromFileSlot], sizeof(void*), PAGE_READWRITE, &old))
        return false;
    g_pak = reinterpret_cast<void**>(whgame + build->console - kPakBeforeConsole);
    g_from_file = reinterpret_cast<FromFile>(slots[kFromFileSlot]);
    g_from_buffer = reinterpret_cast<FromBuffer>(slots[kFromBufferSlot]);
    InterlockedExchangePointer(&slots[kFromFileSlot], reinterpret_cast<void*>(&from_file));
    VirtualProtect(&slots[kFromFileSlot], sizeof(void*), old, &old);
    cvars::register_int(kVariable, "KCD Smooth Frames: DLSS or DLAA replaces the game's anti-aliasing (read only)", 0);
    logf("game menu: found (WHGame.dll+0x%llx)", static_cast<unsigned long long>(reinterpret_cast<uint8_t*>(slots) - whgame));
    return true;
}

void update(bool dlss_on) {
    static int told = 0;  // as registered
    if (!g_pak || told == static_cast<int>(dlss_on))
        return;
    if (cvars::set_int(kVariable, dlss_on))
        told = dlss_on;
}

}  // namespace kc::menu_page
