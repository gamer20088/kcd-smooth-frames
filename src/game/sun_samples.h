#pragma once

#include <algorithm>

namespace kc::game {

// Runs the engine's sun visibility test with the sample count of a full-size target instead of the sub-rect's.
// The test stores a new count only while the sun is in front of the camera. Otherwise the count must stay as it was:
// scaled again on every frame it overflowed, and the shafts were wrong in the first frame back in the sun.
template <class Test>
bool with_full_target_samples(int* samples, float area, Test test) {
    const int raw = *samples;
    const int scaled = static_cast<int>(std::min(double(raw) / area, 2e9));
    *samples = scaled;
    const bool visible = test();
    if (*samples == scaled)
        *samples = raw;
    return visible;
}

}  // namespace kc::game
