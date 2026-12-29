// direct_input.cpp with the system's own dinput8.dll: hooks both interface versions, then reads an unacquired-safe
// background keyboard blocked and unblocked. No keys are sent.
#include "../src/ui/direct_input.cpp"
#include "../src/ui/input.cpp"

#include <cstdarg>
#include <cstdio>
#include <vector>
namespace kc {
void* proxy_direct_input_create() { return nullptr; }
void logf(const char* f, ...) { va_list a; va_start(a, f); printf("  log: "); vprintf(f, a); printf("\n"); va_end(a); }
}  // namespace kc
using namespace kc::direct_input;
static int g_fail;
#define CHECK(c, m) do { const bool ok_ = (c); printf("%s %s\n", ok_ ? "ok  " : "FAIL", m); g_fail += !ok_; } while (0)
static DIDEVICEOBJECTDATA ev(DWORD ofs, DWORD data) { DIDEVICEOBJECTDATA d{}; d.dwOfs = ofs; d.dwData = data; return d; }
template <class D>  // a stand-in device: only the slots the hooks use
struct Fake {
    void* table[32]{};
    void** vt = table;
    BYTE type;
};
static BYTE g_type;
static HRESULT WINAPI fake_caps(void*, DIDEVCAPS* c) { c->dwDevType = g_type; return DI_OK; }
static HRESULT WINAPI fake_state(IDirectInputDevice8W*, DWORD n, void* out) { memset(out, 0x80, n); return DI_OK; }
static HRESULT WINAPI fake_data(IDirectInputDevice8W*, DWORD, DIDEVICEOBJECTDATA* o, DWORD* n, DWORD) {
    if (o) o[0] = ev(1, 0x80), o[1] = ev(17, 0);
    *n = 2;
    return DI_OK;
}
int main() {
    DIDEVICEOBJECTDATA k[] = {ev(1, 0x80), ev(17, 0), ev(2, 0x80), ev(30, 0)};
    CHECK(keep_releases(k, sizeof k[0], 4, false) == 2 && k[0].dwOfs == 17 && k[1].dwOfs == 30, "keyboard: only releases stay, in order");
    DIDEVICEOBJECTDATA m[] = {ev(0, 5), ev(12, 0x80), ev(12, 0), ev(8, 120)};
    CHECK(keep_releases(m, sizeof m[0], 4, true) == 1 && m[0].dwOfs == 12 && m[0].dwData == 0, "mouse: movement, wheel and presses gone");
    Fake<void> f;
    f.table[kGetCapabilities] = reinterpret_cast<void*>(&fake_caps);
    auto* dev = reinterpret_cast<IDirectInputDevice8W*>(&f.vt);
    Hooks<1>::state = fake_state, Hooks<1>::data = fake_data;
    BYTE keys[256]; DIDEVICEOBJECTDATA d[4]; DWORD n = 4;
    g_type = DI8DEVTYPE_KEYBOARD;
    Hooks<1>::hk_state(dev, 256, keys); Hooks<1>::hk_data(dev, sizeof d[0], d, &n, 0);
    CHECK(keys[1] == 0x80 && n == 2, "menu closed: untouched");
    set_blocked(true); n = 4;
    Hooks<1>::hk_state(dev, 256, keys); Hooks<1>::hk_data(dev, sizeof d[0], d, &n, 0);
    CHECK(keys[1] == 0 && n == 1 && d[0].dwOfs == 17, "menu open: nothing pressed, the release passes");
    n = 4; Hooks<1>::hk_data(dev, sizeof d[0], nullptr, &n, 0);
    CHECK(n == 2, "a flush (no buffer) is left alone");
    g_type = DI8DEVTYPE_GAMEPAD;
    Hooks<1>::hk_state(dev, 80, keys);
    CHECK(keys[1] == 0x80, "gamepads are left alone");
    set_blocked(false);

    // Cursor hooks can fail independently of DirectInput. The overlay checks captured before releasing.
    kc::input::set_captured(true);
    CHECK(g_blocked && kc::input::status().captured, "capture is tracked even without cursor hooks");
    if (kc::input::status().captured)
        kc::input::set_captured(false);
    CHECK(!g_blocked, "closing the menu restores DirectInput without cursor hooks");

    MH_Initialize();
    auto* create = reinterpret_cast<void*>(GetProcAddress(LoadLibraryW(L"dinput8.dll"), "DirectInput8Create"));
    CHECK(install(create), "hooks the system's DirectInput");
    CHECK(Hooks<0>::data || Hooks<1>::data, "originals kept");
    using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, const IID&, void**, IUnknown*);
    for (const GUID& v : kInterfaces) {
        IDirectInput8W* di = nullptr; IDirectInputDevice8W* kb = nullptr;
        reinterpret_cast<CreateFn>(create)(GetModuleHandleW(nullptr), 0x800, v, reinterpret_cast<void**>(&di), nullptr);
        di->CreateDevice(kKeyboard, &kb, nullptr);
        BYTE s[256];
        CHECK(kb->GetDeviceState(256, s) == DIERR_NOTACQUIRED || kb->GetDeviceState(256, s) == DIERR_INVALIDPARAM, "real device: errors come through the hook");
        CHECK(device_type(kb) == DI8DEVTYPE_KEYBOARD, "real device: recognised as a keyboard");
        IDirectInputDevice8W* mouse = nullptr;
        CHECK(SUCCEEDED(di->CreateDevice(GUID_SysMouse, &mouse, nullptr)) && mouse, "system mouse created");
        if (mouse) {
            void** table = *reinterpret_cast<void***>(mouse);
            CHECK(device_type(mouse) == DI8DEVTYPE_MOUSE, "real device: recognised as a mouse");
            CHECK(MH_EnableHook(table[kGetDeviceState]) == MH_ERROR_ENABLED, "mouse state already hooked");
            CHECK(MH_EnableHook(table[kGetDeviceData]) == MH_ERROR_ENABLED, "mouse events already hooked");
            mouse->Release();
        }
        kb->Release(); di->Release();
    }
    MH_Uninitialize();
    printf(g_fail ? "%d FAILED\n" : "all ok\n", g_fail);
    return g_fail != 0;
}
