#pragma once

// Redraws the sun's far shadow cascades less often, for scenes limited by the CPU (towns).
//
// The game splits the sun's shadow into 5 cascades (reaching about 3, 9, 27, 81, 243 m) and redraws 2, 3 and 4 on every
// second frame, 3 and 4 in the same one: thousands of draw calls on one frame, none on the next. Here cascade 3 is
// redrawn every 8th and cascade 4 every 16th frame, never both at once, and early when the camera moved or turned.
// Near shadows (0 and 1) and cascade 2 keep the game's own rhythm.
//
// Method and code signatures: "CPU Performance Patch" by mrtaxerman (github.com/qahtni/kcd1-cpu-performance-patch,
// public domain, The Unlicense). The game's code is found by signatures that must each match exactly once.
#include <cstdint>

namespace kc::far_shadows {

// Finds the code and puts the hooks in; they pass everything through until set_on(true). False: nothing was changed.
bool install(uint8_t* whgame);
bool available();
// Any thread; takes effect on the game's own thread at the next cascade it sets up.
void set_on(bool on);

struct Stats {
    uint64_t redraws[5], skips[5];
};
Stats stats();

}  // namespace kc::far_shadows
