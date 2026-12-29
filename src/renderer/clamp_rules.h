#pragma once
#include <cstdint>

// How far outside the sub-rect the game's passes read each input, for the edge clamp (canary.cpp). Taken from the
// shaders' bytecode (game 1.9.8; names are DXBC hashes) and checked in game with everything left unfilled painted magenta. Whatever is not
// listed gets the full fill, as before: a changed or unknown shader costs time, never the picture.
namespace kc::canary {

enum class Need : uint8_t {
    None = 0,  // reads its own pixel only (integer load, or point sampling at the pixel's own coordinates)
    Near = 1,  // reads at most a few dozen texels away (blur taps, edge search: 35 at most): kNearBand texels
    Full = 2,
};
inline constexpr uint32_t kNearBand = 64;

struct ClampRule {
    uint32_t hash;
    uint32_t none, near_;  // SRV slots, one bit each
};
inline constexpr uint32_t slot_bit(int s) { return 1u << s; }
inline constexpr uint32_t kGi = slot_bit(26) | slot_bit(27);  // forward passes: bounced light at the own pixel

inline constexpr ClampRule kPixelRules[] = {
    {0x5f8554f9, 0, 3},                                          // ambient light upsampling, +-2
    {0xb2c7fc6c, 0, 1},                                          // bloom downsampling, +-2
    {0x55d91cdc, 0, 1},                                          // bloom downsampling, +-2
    {0x3622c0bf, 0, 1},                                          // 5-tap downsampling
    {0xa27a34bb, 0, 1},                                          // SMAA edges, -4..+2
    {0x2629cec4, 0, 1},                                          // SMAA weights, search up to 35
    {0x010972dd, 0, 3},                                          // SMAA blending, +-2
    // TAA: current frame +-2. History: full. Velocity: full, motion blur reads it later, when no fills are made.
    {0x1db8dafe, 0, slot_bit(4)},
    {0xeacf6c53, 0, 0xf},                                        // exposure measurement
    {0x2da1e7b2, 0, 0x1f},                                       // own coordinates, filtered
    {0xc094afe5, 0, slot_bit(0) | slot_bit(9)},                  // final composite
    {0x19ba4f25, 1, 0},                                          // copy
    {0x22ff9c9b, 1, 0},                                          // masked copy
    {0xb1281025, slot_bit(8), 0},                                // bounced light: velocity
    {0xa6c354f8, slot_bit(8), slot_bit(14)},                     // bounced light: velocity, normals
    {0xa2a20a4e, 0, slot_bit(0) | slot_bit(6)},                  // decals at the own pixel
    {0xb0e70d5d, 0, slot_bit(0) | slot_bit(6)},
    {0xae1b624e, 0, 3},
    {0x4006e5a4, 0, slot_bit(12)},
    {0xe108b18f, 0, slot_bit(2)},
    {0x38cdeb13, 0, slot_bit(12)},
    {0x61731b07, 0, slot_bit(3) | slot_bit(5) | slot_bit(6)},
    {0xd59dce5a, 0, slot_bit(3) | slot_bit(5) | slot_bit(6)},
    {0x434ee58d, 0, slot_bit(2) | slot_bit(4)},
    {0x88329a4b, 0, slot_bit(2) | slot_bit(4)},
    {0xa77bfcd6, 0, kGi | slot_bit(3)},                          // forward: hair, glass, particles, ...
    {0x7f6e9033, 0, kGi | slot_bit(11)},
    {0xc19c9427, 0, kGi},
    {0x5bdcfb79, 0, kGi},                                        // water (refraction, reflection: full)
    {0x9a4150e5, 0, kGi | slot_bit(11)},
    {0x29a6f757, 0, kGi},
    {0x9bb48439, 0, kGi | slot_bit(11)},
    {0x86c636ba, 0, kGi},
    {0x2976e661, 0, kGi},
    {0xffde65ba, 0, kGi},
};
inline constexpr ClampRule kComputeRules[] = {
    // Main lighting: G-buffer, occlusion and clip volume by integer load; the rest filtered at the own pixel.
    {0x2a2a242e, slot_bit(1) | slot_bit(2) | slot_bit(3) | slot_bit(5) | slot_bit(8),
     slot_bit(6) | slot_bit(9) | slot_bit(10) | slot_bit(12)},
};

// stage: 0 vertex, 1 pixel, 2 compute; hash: of the pixel or compute shader.
inline Need clamp_need(uint32_t hash, unsigned stage, unsigned slot) {
    if (stage == 0 || slot >= 32)
        return Need::Full;
    const auto find = [&](const ClampRule* r, size_t n) {
        for (size_t i = 0; i < n; ++i)
            if (r[i].hash == hash)
                return (r[i].none >> slot & 1) ? Need::None : (r[i].near_ >> slot & 1) ? Need::Near : Need::Full;
        return Need::Full;
    };
    return stage == 2 ? find(kComputeRules, sizeof(kComputeRules) / sizeof(kComputeRules[0]))
                      : find(kPixelRules, sizeof(kPixelRules) / sizeof(kPixelRules[0]));
}

}  // namespace kc::canary
