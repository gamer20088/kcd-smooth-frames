#pragma once
#include <chrono>
#include <thread>

// Set a fresh deadline for each frame. Never catch up with a burst after a slow frame.
class HardwareFrame {
    using Clock = std::chrono::steady_clock;
    Clock::time_point start_ = Clock::now();

public:
    ~HardwareFrame() {
        std::this_thread::sleep_until(start_ + std::chrono::nanoseconds(16'666'667));
    }
};
