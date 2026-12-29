#pragma once
#include <cstdint>

// Grass and water ripples at the full frame rate. The game simulates grass in 35 ms steps and ripples in 25 ms steps and
// holds the picture in between, so both look like ~30 FPS at any frame rate.
//   Grass: a small piece of code after the simulation moves each point on along its speed by the time still missing.
//   Water: every frame shows a blend of the last two steps (third_party/kcd1-dlss/water).
// Both come from mrtaxerman's kcd1-dlss (Unlicense). The simulations keep their speed. Every piece of game code involved
// must match exactly once, otherwise nothing is changed.
namespace kc::smooth_world {

// Init thread, before our own engine hooks (the water part checks the untouched code of the functions it calls) and
// before the game renders.
void install(uint8_t* whgame, bool grass, bool water);

struct Status {
    bool grass = false, water = false;
};
const Status& status();

}  // namespace kc::smooth_world
