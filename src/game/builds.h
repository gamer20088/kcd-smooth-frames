// The WHGame.dll builds the mod knows, told apart by their PE timestamp. Functions are found by signature
// (generated/kcd_symbols.h); what is listed here are the addresses that have none.
#pragma once
#include <cstdint>

#include "generated/kcd_symbols.h"

namespace kc::builds {

struct DataSymbol {
    kcd::sym::Id id;
    uint32_t rva;
};

struct Build {
    const char* name;
    uint32_t timestamp;
    // cvars.cpp: IConsole*, and the start of r_AntialiasingMode's change callback that must be there before it is used.
    uint32_t console, guard;
    uint8_t guard_bytes[29];
    // camera_motion.cpp: view and unjittered projection of the frame.
    uint32_t view, projection;
    // motion_blur.cpp: r_MotionBlurShutterSpeed, r_MotionBlurCameraMotionScale.
    uint32_t shutter, camera_scale;
    // blur_switch.cpp: r_MotionBlur and the three instructions that read it.
    uint32_t motion_blur, blur_sites[3];
    // The symbols without a signature, where they differ from kcd_symbols.h.
    DataSymbol data[11];
};

using kcd::sym::Id;

inline constexpr Build kBuilds[] = {
    {"Steam 1.9.8", 0x69ccd815,
     0x29D1768, 0x1FBE43B,
     {0x48, 0x8B, 0x0D, 0x26, 0x33, 0xA1, 0x00, 0x48, 0x8D, 0x15, 0xD7, 0x84, 0x7E, 0x00, 0x89,
      0x05, 0x75, 0x18, 0x5D, 0x01, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xB8, 0x00, 0x00, 0x00},
     0x34B95B8, 0x34B95F8, 0x358FCF8, 0x3786EB8,
     0x3786EC8, {0x29CAEA, 0x34A4EF, 0x34A93A},
     {{Id::CD3D9Renderer__vftable, 0x23E90B0}, {Id::CPostAA__vftable, 0x27A3080},
      {Id::CV_r_AntialiasingMode, 0x378F3FC}, {Id::CV_r_AntialiasingTAAPattern, 0x3786EA4},
      {Id::CV_r_CustomResWidth, 0x378F350}, {Id::CV_r_MotionBlur, 0x3786EC8},
      {Id::CV_r_ReverseDepth, 0x3786ADC}, {Id::CV_r_Supersampling, 0x3786E58}, {Id::gRenDev, 0x34C6980},
      {Id::g_AntialiasingModeActive, 0x358FCC4}, {Id::g_TAAFrameIndex, 0x2FEB998}}},
    {"Epic Games Store", 0x69ccdca1,
     0x29CC728, 0x1FBAAFF,
     {0x48, 0x8B, 0x0D, 0x22, 0x1C, 0xA1, 0x00, 0x48, 0x8D, 0x15, 0x07, 0x6F, 0x7E, 0x00, 0x89,
      0x05, 0x2D, 0xFD, 0x5C, 0x01, 0x48, 0x8B, 0x01, 0xFF, 0x90, 0xB8, 0x00, 0x00, 0x00},
     0x34B4138, 0x34B4178, 0x358A878, 0x37819D8,
     0x37819BC, {0x29CD1A, 0x34A71F, 0x34AB6A},
     {{Id::CD3D9Renderer__vftable, 0x23E0CF0}, {Id::CPostAA__vftable, 0x279E1C8},
      {Id::CV_r_AntialiasingMode, 0x3789ED8}, {Id::CV_r_AntialiasingTAAPattern, 0x37819D0},
      {Id::CV_r_CustomResWidth, 0x3789E40}, {Id::CV_r_MotionBlur, 0x37819BC},
      {Id::CV_r_ReverseDepth, 0x3781BB0}, {Id::CV_r_Supersampling, 0x3781958}, {Id::gRenDev, 0x34C1500},
      {Id::g_AntialiasingModeActive, 0x358A840}, {Id::g_TAAFrameIndex, 0x2FE64E0}}},
};

// The build with this timestamp, or nullptr.
inline const Build* find(uint32_t timestamp) {
    for (const Build& b : kBuilds)
        if (b.timestamp == timestamp)
            return &b;
    return nullptr;
}

}  // namespace kc::builds
