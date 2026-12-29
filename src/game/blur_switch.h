#pragma once
#include <cstdint>

// Turns the game's motion blur off for the renderer without touching the player's setting. Writing 0 to r_MotionBlur
// worked, but the game saves the variable with its options, so a player who never chose it ended up with blur off.
// The options menu, the profile and cutscenes read the variable by name; the renderer reads its address in exactly
// three places. Those three are pointed at our own copy instead.
namespace kc::blur_switch {

// Init thread, before the game renders. False (nothing changed) unless this is the analysed WHGame.dll.
bool install(uint8_t* whgame);
bool available();
// Render thread: what the renderer sees from now on.
void set(int value);

}  // namespace kc::blur_switch
