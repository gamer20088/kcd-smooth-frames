#pragma once
#include <cstdint>

// The game reads the keyboard through DirectInput, which window messages have no say in: with our menu open, Escape
// opened the game's pause menu and digits typed into the FPS limit drew weapons. While blocked, the game's DirectInput
// keyboard and mouse report nothing pressed. Releases still pass, so a key held as the menu opened does not stick.
namespace kc::direct_input {

// Once. `create`: the real DirectInput8Create. False: not hooked, the game keeps getting the keys.
bool install(void* create);
void set_blocked(bool on);

// Buffered events (DIDEVICEOBJECTDATA, `stride` bytes apart) with everything but releases taken out; returns how many
// are left, moved to the front. Mouse: buttons start at offset 12, movement before that. Pure (tests).
uint32_t keep_releases(void* events, uint32_t stride, uint32_t count, bool mouse);

}  // namespace kc::direct_input
