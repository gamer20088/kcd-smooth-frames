#pragma once
#include <string>

#include "encore/backend.h"

// The one place every user-facing setting is changed: each setter saves it (kcd_clarity.ini for Clarity's own,
// rtx-encore.jsonc for RTX Encore's) and applies it live where the backend allows. The interface only draws.
namespace kc::controls {

// Anti-aliasing: DLSS, DLAA, or whatever the game's own options say (r_AntialiasingMode).
enum class Aa { Dlss, Dlaa, Game, Count };
const char* aa_name(Aa a);
Aa aa();
void set_aa(Aa a);
bool aa_is_dlss(Aa a);
int game_aa();               // the mode chosen in the game's options (aa::Native), -1 unknown
bool aa_game_vectors(Aa a);  // the mode gives RTX Encore the game's motion vectors
int dlss_quality();          // 1 Quality .. 4 Ultra Performance
void set_dlss_quality(int q);

// Frame generation and latency: RTX Encore's settings, through its backend adapter (encore/backend.h).
using Fg = encore::Fg;
using EncoreStartup = encore::Startup;
inline Fg fg() { return encore::fg(); }
inline void set_fg(const Fg& f) { encore::set_fg(f); }
void toggle_fg();  // the frame generation key
inline EncoreStartup encore_startup() { return encore::startup(); }
inline void set_encore_startup(const EncoreStartup& e) { encore::set_startup(e); }
inline std::string restart_pending() { return encore::restart_pending(); }
inline int reflex_mode() { return encore::reflex_mode(); }
inline int vsync() { return encore::vsync(); }
inline void set_reflex_mode(int mode) { encore::set_reflex_mode(mode); }
inline void set_vsync(int v) { encore::set_vsync(v); }

// Frame limiter (renderer/frame_limiter.h): frames on screen per second (presented with FG, rendered without); 0 off.
void set_limiter(int fps);

void set_menu_pause(bool on);

// Render thread, once per frame (RT_EndFrame).
void on_frame();

}  // namespace kc::controls
