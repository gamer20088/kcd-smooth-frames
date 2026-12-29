#include "ui/direct_input.h"

#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <MinHook.h>
#include <dinput.h>

#include <atomic>
#include <cstring>

#include "core/log.h"

namespace kc::direct_input {

namespace {
// dinput.h only declares these (dxguid.lib defines them).
constexpr GUID kInterfaces[] = {{0xBF798030, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}},   // A
                                {0xBF798031, 0x483A, 0x4DA2, {0xAA, 0x99, 0x5D, 0x64, 0xED, 0x36, 0x97, 0x00}}};  // W
constexpr GUID kKeyboard = {0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr int kGetCapabilities = 3, kGetDeviceState = 9, kGetDeviceData = 10;  // IDirectInputDevice8 slots

using GetStateFn = HRESULT(WINAPI*)(IDirectInputDevice8W*, DWORD, void*);
using GetDataFn = HRESULT(WINAPI*)(IDirectInputDevice8W*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
std::atomic<bool> g_blocked;

BYTE device_type(IDirectInputDevice8W* device) {
    DIDEVCAPS caps{};
    caps.dwSize = sizeof(caps);
    return SUCCEEDED(device->GetCapabilities(&caps)) ? BYTE(caps.dwDevType) : 0;
}

// One pair per interface version: the ANSI and the Unicode device may have their own functions.
template <int N>
struct Hooks {
    static inline GetStateFn state;
    static inline GetDataFn data;

    static HRESULT WINAPI hk_state(IDirectInputDevice8W* device, DWORD size, void* out) {
        const HRESULT hr = state(device, size, out);
        if (g_blocked && SUCCEEDED(hr) && out) {
            const BYTE type = device_type(device);
            if (type == DI8DEVTYPE_KEYBOARD || type == DI8DEVTYPE_MOUSE)
                memset(out, 0, size);
        }
        return hr;
    }
    static HRESULT WINAPI hk_data(IDirectInputDevice8W* device, DWORD stride, DIDEVICEOBJECTDATA* out, DWORD* count,
                                  DWORD flags) {
        const HRESULT hr = data(device, stride, out, count, flags);
        if (g_blocked && SUCCEEDED(hr) && out && count && *count) {
            const BYTE type = device_type(device);
            if (type == DI8DEVTYPE_KEYBOARD || type == DI8DEVTYPE_MOUSE)
                *count = keep_releases(out, stride, *count, type == DI8DEVTYPE_MOUSE);
        }
        return hr;
    }
};

bool hook(void* target, void* detour, void** original) {
    const MH_STATUS created = MH_CreateHook(target, detour, original);
    if (created == MH_ERROR_ALREADY_CREATED)  // both versions share the function
        return true;
    return created == MH_OK && MH_EnableHook(target) == MH_OK;
}

template <int N>
bool hook_version(void* create) {
    using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, const IID&, void**, IUnknown*);
    IDirectInput8W* di = nullptr;
    IDirectInputDevice8W* device = nullptr;
    if (FAILED(reinterpret_cast<CreateFn>(create)(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, kInterfaces[N],
                                                  reinterpret_cast<void**>(&di), nullptr)) || !di)
        return false;
    bool ok = false;
    if (SUCCEEDED(di->CreateDevice(kKeyboard, &device, nullptr)) && device) {
        void** table = *reinterpret_cast<void***>(device);
        ok = hook(table[kGetDeviceState], reinterpret_cast<void*>(&Hooks<N>::hk_state),
                  reinterpret_cast<void**>(&Hooks<N>::state)) &&
             hook(table[kGetDeviceData], reinterpret_cast<void*>(&Hooks<N>::hk_data),
                  reinterpret_cast<void**>(&Hooks<N>::data));
        device->Release();
    }
    di->Release();
    return ok;
}
}  // namespace

uint32_t keep_releases(void* events, uint32_t stride, uint32_t count, bool mouse) {
    auto* at = static_cast<uint8_t*>(events);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < count; ++i) {
        DWORD offset, value;
        memcpy(&offset, at + size_t(i) * stride + offsetof(DIDEVICEOBJECTDATA, dwOfs), 4);
        memcpy(&value, at + size_t(i) * stride + offsetof(DIDEVICEOBJECTDATA, dwData), 4);
        if ((value & 0x80) || (mouse && offset < 12))
            continue;
        if (kept != i)
            memmove(at + size_t(kept) * stride, at + size_t(i) * stride, stride);
        ++kept;
    }
    return kept;
}

void set_blocked(bool on) { g_blocked = on; }

bool install(void* create) {
    const bool a = create && hook_version<0>(create), w = create && hook_version<1>(create);
    logf("input: game keyboard %s while the menu is open", a && w ? "blocked" : "NOT fully blocked");
    return a && w;
}

}  // namespace kc::direct_input
