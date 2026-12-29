# KCD Smooth Frames: architecture

KCD Smooth Frames (formerly KCD NativeFG) is a `dinput8.dll` proxy, loaded by the game's `WHGame.dll`. It hooks the
game's Direct3D 11 renderer, replaces the temporal anti-aliasing resolve with NVIDIA DLSS or DLAA when selected, and
drives a frame generation runtime (`version.dll`, version 2.5.0; credited in the README) as a hidden backend. The runtime runs DLSS Frame
Generation (DLSS-G) through NVIDIA Streamline on its own Direct3D 12 swap chain.

```
KCD1 (D3D11) ──► dinput8.dll (KCD Smooth Frames)
                   ├─ TAA resolve ──► DLSS / DLAA (NGX) with the game's motion vectors + depth ──► image on screen
                   │                     └─ same call ──► the runtime reads motion vectors + depth for DLSS-G
                   ├─ HUD-less image + UI alpha (shared D3D11/D3D12 textures) ──► DLSS-G UI recomposition
                   ├─ settings file + status file ──► runtime: mode, multiplier, Reflex, V-Sync
                   └─ in-game menu (Dear ImGui), drawn into the frame before it is presented
```

## Components (`src/`)

| Module | Role |
| --- | --- |
| `core/` | DLL entry and the `dinput8` export proxy (the entry also makes the game system DPI-aware before it creates its window, unless Windows' compatibility setting already did), `kcd_clarity.ini` (`config`), the log, the crash logger, and a read-only view of the game's NVIDIA driver profile (`nv_drs`: NVAPI read calls only, never writes). |
| `game/` | Engine access: symbol and pattern resolution in `WHGame.dll` (`symbols`, `generated/kcd_symbols.h`), the `CD3D9Renderer` instance (`renderer`), console variables set through the engine's own console so its change callbacks run (`cvars`), the greyed-out anti-aliasing row in the game's Advanced Graphics page (`menu_page`, changed in memory only), and the anti-aliasing mode logic (`aa_mode`: DLSS and DLAA need SMAA 1TX or 2TX underneath, since that is where the engine's motion vectors are resolved). |
| `hooks/d3d11_hooks`, `hooks/present` | D3D11 device and context hooks (MinHook). `CD3D9Renderer::RT_EndFrame` marks the end of each frame in gameplay; `RT_PresentFast` is the present the engine uses on the title and loading screens. The DXGI `Present` and `ResizeBuffers` hooks are fallbacks and release views before a resize. |
| `renderer/taa_dlss` | At the engine's temporal resolve (PostAA), builds full-screen motion vectors from the reprojection matrix and object velocity plus a depth copy, and evaluates DLSS or DLAA (`upscaler/dlss`, NGX). With the game's own AA on screen, the call can be skipped (`[performance] skip_hidden_dlaa`) unless frame generation needs it. |
| DLSS sub-rect rendering (`mip_bias`, `screen_size_fix`, `subrect_fixes`, `dxbc_patch`, `caustics_fix`, `canary`, `state_backup`) | For DLSS upscaling the engine renders the scene into a smaller rectangle of its full-size buffers (`SetViewportDownscale`). These fix the passes that assume full size: texture LOD bias, constant buffers and exact shader replacements for fog, lights, fur, water and caustics, edge clamps for passes that read outside the rectangle, and a D3D11 state save/restore that leaves the engine's driver state alone. |
| `renderer/velocity_format`, `renderer/velocity_mask`, `renderer/shadow_noise`, `renderer/ui_depth` | Image quality: 16-bit object velocity, camera motion on occluders, temporal shadow-filter noise that DLSS can integrate, and depth alignment for the inventory portrait. |
| `renderer/hudless` | Copies the image just before the first interface draw (HUD-less), replays each interface draw into a separate UI layer, and closes it so `final = ui + (1 - ui.a) * hudless`. Also measures interface coverage and draw counts, which pause frame generation on menus and loading screens. |
| `hooks/hdr_output`, `renderer/hdr` | Native HDR10. The game keeps drawing its 8-bit image into a stand-in back buffer; the highlights its tone mapper cuts off are recomputed from the same inputs, go through DLSS, and are added when the frame is shown. |
| `renderer/frame_limiter`, `renderer/gpu_timing` | The frame rate limit (waits on the render thread before the frame is presented, counting generated frames) and per-segment GPU timestamps for the diagnostics page. |
| `renderer/frame_queue` | Without generated frames and with Reflex on, keeps the game from queueing frames ahead of the graphics card (D3D11 fences), for less input delay. |
| `encore/backend`, `encore/backend_settings`, `encore/encore_config` | The adapter that makes the runtime a hidden backend. Settings go through `rtx-encore.jsonc`, edited in place (one value at a time; comments, order and BOM kept; a backup `rtx-encore.jsonc.nativefg-backup` is written once). The runtime reloads its frame generation controls live and the rest at its next start. State is read from `rtx-encore-logs/rtx-encore-status.json`. |
| `encore/encore_uir` | Interop where the runtime has no interface, active only on its exact 2.5.0 build (PE timestamp, image size and code bytes checked): HUD-less and UI alpha inputs on its DX11 present route, an in-place detour of Streamline's `slDLSSGSetOptions` inside `sl.dlss_g.dll` (UI recomposition, pause), its menu state, and skipping its start-up banner. |
| `ui/overlay`, `ui/controls`, `ui/input` | The in-game menu (Dear ImGui). `controls` is the one place settings change: it saves them and applies them live where possible. `input` frees the mouse while the menu is open and holds back the game's cursor calls. The menu is laid out in the pixels of the presented image; if the window's client size differs (Windows scaling), mouse positions are scaled to match. |
| `ui/direct_input` | Keeps key presses from the game while the menu is open: the game reads the keyboard through DirectInput. |
| `core/thread_freeze` | Prevents a rare freeze at start: hooking code (the runtime's and this mod's) suspends all threads, and now holds the heap lock while it does, so no suspended thread can block it. In memory only. |
| `game/blur_switch` | Lets the mod switch the game's own motion blur off while DLSS draws its own, without touching the player's setting. |

## Frame flow (gameplay)

1. **Scene:** the game renders the scene, into a smaller rectangle when DLSS upscales.
2. **Temporal resolve:** motion vectors and depth are built and DLSS or DLAA is evaluated. The runtime reads its
   frame generation inputs from that call.
3. **Interface:** at the first interface draw the HUD-less copy is taken; interface draws run normally and are
   replayed into the UI layer.
4. **`RT_EndFrame`:** the UI layer is closed, the HUD-less image and UI alpha go into a shared three-slot ring with
   fences, the menu is drawn if open, and the frame limiter waits.
5. **Present:** The runtime's present route hands depth, motion, HUD-less and UI alpha to DLSS-G, which generates the
   extra frames and recomposes the HUD.
6. **Menus:** with no 3D scene, or when the interface covers most of the screen with many draws, frame generation
   pauses and resumes after a few normal frames.

## The frame generation runtime as a hidden backend

The runtime loads before KCD Smooth Frames and reads most of its settings at start, so KCD Smooth Frames keeps the ones it needs
in `rtx-encore.jsonc` and checks them at every start; a change takes effect from the next start. Its menu module stays
attached (on the DX11 route it provides the multiplier request) but has no key, its overlay and shortcuts are off,
and its own upscaling is off so KCD Smooth Frames is the only DLSS/AA provider. Its 7-second start-up banner is
skipped by turning one conditional jump into an unconditional one in memory, after a byte check; the file on disk is
not modified. `[ui] replace_encore_menu=0` gives the runtime its menu, key and shortcuts back.

## Safety

- The game's files and `version.dll` are never modified. Only `rtx-encore.jsonc` is edited (backup kept) and
  `kcd_clarity.ini` / `kcd_clarity.log` are written.
- Engine hooks check their code bytes or patterns first; anything that doesn't match is skipped and logged.
- With any runtime build other than 2.5.0, the runtime interop turns itself off.
- NVIDIA driver settings are read only.
- `[general] mode=0` turns off the DLSS/DLAA pass and the HUD-less capture, leaving the game's own rendering.

## Diagnostics

`kcd_clarity.log` (next to the game's executable) records hook installation, what was skipped and why, what DLSS-G
receives (`ngx probe:` lines), frame generation pauses and resumes, backend status, and a per-frame CPU
breakdown every 1200 frames (`perf:`). The menu's **Advanced > Diagnostics** page shows GPU timing and backend state
live. F10 saves the HUD-less image and the UI layers of the current frame as BMP files.

## Setup (`installer/`)

`KCD-Smooth-Frames-Setup.exe` is a small Win32 program (no scripts). `dinput8.dll` is embedded as a resource and
checked against its SHA-256 at run time. It downloads the frame generation runtime and NVIDIA Streamline from their
official GitHub releases with WinHTTP, checks each zip and each extracted file against pinned SHA-256 values
(BCrypt), and writes files through a temporary file and an atomic rename. Replaced files go to
`Bin\Win64\.kcd-encore\tx\<time>\`, recorded in `.kcd-encore\manifest.json` (the same format as
`tools/Install-KCDSmoothFrames.ps1`, so either tool can update or remove the other's install). Another mod's
`dinput8.dll` or `version.dll` is only replaced after the user agrees; an older copy of this mod is updated in
place. Command line for testing: `--status | --install | --uninstall | --rollback [--game <dir>] [--log <file>]`.
