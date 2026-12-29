#pragma once

namespace kc {
// Loads System32\dinput8.dll and fills the export jump table. Called from DllMain.
bool proxy_load();
// The real DirectInput8Create, null before proxy_load().
void* proxy_direct_input_create();
}
