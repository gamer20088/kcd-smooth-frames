# KCD Smooth Frames

*Formerly KCD NativeFG.*

Adds **DLSS**, **DLAA**, **frame generation** and **native HDR** to **Kingdom Come: Deliverance** (the first game, DirectX 11), with
an in-game menu on the **Delete** key.

Unofficial. Not affiliated with Warhorse Studios, Deep Silver or NVIDIA.

## What it does

- **DLAA or DLSS** in place of the game's anti-aliasing: sharper, steadier image, or more FPS with DLSS
  (Quality, Balanced, Performance, Ultra Performance). It always uses DLSS model E, which looks best in this game.
  Prefer the game's own anti-aliasing? Pick **Game AA** and it stays in charge.
- **Frame generation** (2x to 6x, or Dynamic toward a target FPS) using the game's real motion data, so movement
  looks clean.
- **Native HDR** (optional): the sun, sky, fire and reflections keep the brightness the game normally cuts off, up to
  what your display can show. Separate brightness for the world and for menus.
- **No warped HUD:** the compass, icons and interaction text stay sharp while frames are generated.
- **Pauses by itself** on the map, inventory, menus and loading screens.
- **In-game menu** (Delete) styled to fit the game: graphics, frame generation, FPS limit, NVIDIA Reflex, FPS counter.
  Changes save automatically. V-Sync stays the game's own setting (or your NVIDIA driver's).
- Handles Windows display scaling (tested at 125 %).

## Requirements

- Kingdom Come: Deliverance, Steam version 1.9.x.
- An NVIDIA RTX graphics card with a recent driver, Hardware-accelerated GPU scheduling on.

## Install

1. Close the game.
2. Download **`KCD-Smooth-Frames-Setup.exe`** from the [latest release](../../releases/latest) and run it.
3. It finds the game through Steam (or click **Browse**), then click **Install**. The mod is inside the setup; it
   downloads only the frame generation runtime and NVIDIA's files from their official releases and checks each file
   against a pinned SHA-256. Anything it replaces is backed up. No admin rights needed.
4. Start the game, **restart it once** (the first start sets things up), then press **Delete**.

**Update:** run the new version's setup and click **Update** (your settings are kept).
**Uninstall:** run the setup and click **Uninstall**: the game folder goes back to exactly how it was.

Windows may show "Windows protected your PC" for the setup because it is new and not code-signed: click
**More info > Run anyway**. The setup is built from the source in [`installer/`](installer/), and its SHA-256 is in
`SHA256SUMS.txt` on the release page.

Prefer a script? `tools/Install-KCDSmoothFrames.ps1` does the same from PowerShell
(`powershell -ExecutionPolicy Bypass -File .\Install-KCDSmoothFrames.ps1`).

**Can't be combined with** other mods that use a `dinput8.dll` (Ultimate ASI Loader, the full KCD1 Clarity).

## HDR

1. Switch HDR on in Windows for the game's display **before** starting the game (Win+Alt+B).
2. In game: **Delete > Display > HDR**. The switch works live, so you can compare.
3. Set **Image brightness** (the world) and **Menu brightness** (inventory, map, menus, HUD) to taste.

Turn off RTX HDR, Windows Auto HDR and other HDR mods for this game: two at once look wrong. If HDR can't start, the game
runs as usual and the menu says why.

## Problems?

- Look in `Bin\Win64\kcd_clarity.log`, or **Advanced > Diagnostics** in the menu: it says what loaded and why
  something is off.
- Wrong resolution until you alt-tab, or the game's menus ignore the mouse: the log should say
  `dpi: set to system DPI-aware`.
- When reporting a bug, attach every `.log` file from `Bin\Win64` and its subfolders.

Known limits: tested on an RTX 3080 Ti at 2560x1440. 2x and 3x frame generation are verified in play, 4x and above
are not. Multiplier changes apply right away.

## Building

Visual Studio 2022 (or Build Tools) with C++ x64. Run `build.cmd` (output `build\dinput8.dll`), then
`installer\build.cmd` (output `installer\build\KCD-Smooth-Frames-Setup.exe`, with the DLL inside). How it works inside:
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Credits and licenses

- **[KCD1 Clarity](https://github.com/eonflux7/kcd1-clarity)** and its contributors: the base of this mod. MIT
  license, see [LICENSE](LICENSE).
- **[RTX Encore](https://github.com/SilyNoMeta/rtx-encore) 2.5.0** by SilyNoMeta: the frame generation runtime this mod
  drives. Not included; the installer downloads it from its official release.
- **NVIDIA**: DLSS, DLSS Frame Generation, Reflex and Streamline 2.14.16 (downloaded by the installer from NVIDIA's
  release), under NVIDIA's licenses.
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT), [MinHook](https://github.com/TsudaKageyu/minhook)
  (BSD 2-Clause), [miniz](https://github.com/richgel999/miniz) (MIT, in the setup).
- Menu fonts: [Cinzel](https://github.com/NDISCOVER/Cinzel) and
  [EB Garamond](https://github.com/octaviopardo/EBGaramond12), SIL Open Font License 1.1
  (texts in [third_party/fonts](third_party/fonts)).

Details: [THIRD_PARTY.md](THIRD_PARTY.md). Version history: [CHANGELOG.md](CHANGELOG.md).

Kingdom Come: Deliverance © Warhorse Studios / Deep Silver. This repository contains none of the game's files.
