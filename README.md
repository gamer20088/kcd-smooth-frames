# KCD Smooth Frames

**DLSS, DLAA, frame generation and HDR for Kingdom Come: Deliverance**, the first game (2018).

### [Download the latest version](../../releases/latest)

The game came out without any of these. This mod adds them, with a menu you open in game with the **Delete** key.
It changes how the game is drawn, not how it plays, and it doesn't edit the game's own files.

| Graphics | Display |
| --- | --- |
| ![Graphics page: anti-aliasing method and render quality](docs/images/menu-graphics.png) | ![Display page: HDR switch, image and menu brightness](docs/images/menu-display.png) |

*The in-game menu, with example settings.*

## What it does

| Feature | What you get |
| --- | --- |
| **DLSS** | More FPS. The game renders at a lower resolution and DLSS rebuilds the full image. |
| **DLAA** | The best image. Full resolution, with cleaner and steadier edges than the game's own anti-aliasing. |
| **Frame generation** | Smoother motion. Adds generated frames between the real ones (2x to 6x, or automatic toward a target FPS). |
| **HDR** | Brighter sun, sky, fire and reflections on an HDR display, with separate brightness for the world and the menus. |
| **Extras** | FPS limit, FPS counter, NVIDIA Reflex, and far shadows that cost less FPS. |
| **Game fixes** | Nearby grass and water ripples move with every frame instead of about 30 times a second. |

Frame generation uses the game's real motion data, keeps the HUD sharp, and pauses by itself on the map, in the
inventory, in menus and on loading screens.

Every feature is optional. Prefer the game's own anti-aliasing? Pick **Game AA**.

## What you need

- Kingdom Come: Deliverance **version 1.9.8** from Steam or Epic Games. On Steam, the bottom left of the main menu
  should say `1.9.8-404-504czj4`. The Epic Games version needs the
  [test build](../../releases/tag/v2.5.5-test1) for now; the latest normal release is for Steam only.
- An NVIDIA RTX graphics card with a recent driver. Frame generation isn't limited to the 40 and 50 series: it's tested on an RTX 3080 Ti. The 20 series should work too, but I haven't tested it.
- Hardware-accelerated GPU scheduling switched on in Windows (for frame generation)
- For HDR: an HDR display

## Install

1. Close the game.
2. Download **`KCD-Smooth-Frames-Setup.exe`** from the [latest release](../../releases/latest) and run it.
3. Click **Install**. If the game isn't found by itself, click **Browse** and pick its folder.
4. Start the game and press **Delete** to open the menu. Changes apply right away and save by themselves.

**Windows says "Windows protected your PC"?** The setup is new and not code-signed. Click **More info > Run anyway**.

**Update:** run the new setup and click **Update**. Your settings are kept.

**Uninstall:** run the setup and click **Uninstall**. It removes the mod and restores any files it replaced. Only your
settings file (`kcd_clarity.ini`) and logs stay behind; you can delete them.

<details>
<summary>What the setup downloads, and installing with a script</summary>

The mod itself is inside the setup. The setup downloads the frame generation runtime and NVIDIA's files from their
official releases and checks each one against a fixed SHA-256. It backs up anything it replaces and needs no admin
rights. Its source is in [`installer/`](installer/), and its own SHA-256 is in `SHA256SUMS.txt` on the release page.

`Install-KCDSmoothFrames.ps1` on the release page does the same from PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File .\Install-KCDSmoothFrames.ps1
```

</details>

## Which settings should I use?

- **Best image:** DLAA.
- **More FPS:** DLSS, starting with Quality.
- **Smoother motion:** add frame generation at 2x to either one.
- **Motion blur:** use the game's own option in its Advanced Graphics Settings. It works with DLSS and DLAA.

### Turning on HDR

1. Switch HDR on in Windows **before** starting the game (Win+Alt+B).
2. In game, open **Delete > Display** and switch on **HDR**.
3. Set **Image brightness** for the world and **Menu brightness** for the inventory, map, menus and HUD.

Turn off RTX HDR, Windows Auto HDR and other HDR mods for this game. Two at once look wrong.

## Problems?

- **Something is off or missing:** open **Delete > Advanced > Diagnostics**. It shows what is running.
- **"Engine functions not found":** your game isn't version 1.9.8. Update it.
- **"nvngx_dlssnr.dll not found":** normal. The mod doesn't use that file, so don't download it.
- **Another mod stopped working:** this one can't be combined with mods that use their own `dinput8.dll`, such as
  Ultimate ASI Loader or the full KCD1 Clarity.
- **Still stuck?** [Open an issue](../../issues/new/choose) and attach every `.log` file from `Bin\Win64` in the game
  folder.

**Tested on** an RTX 3080 Ti at 2560x1440. Frame generation is checked in play at 2x and 3x, not yet at 4x and above.

## More

- [Changelog](CHANGELOG.md): what changed in each version
- [How it works](docs/ARCHITECTURE.md): the technical side
- [Building](docs/BUILDING.md): compile it yourself, and what is in each folder
- [Third-party parts](THIRD_PARTY.md): versions and licenses

## Credits and licenses

- **[KCD1 Clarity](https://github.com/eonflux7/kcd1-clarity)** and its contributors: the base of this mod. MIT
  license, see [LICENSE](LICENSE).
- **[RTX Encore](https://github.com/SilyNoMeta/rtx-encore) 2.5.0** by SilyNoMeta: the frame generation runtime this mod
  drives. Not included; the installer downloads it from its official release.
- **Luma**: Carmag's Kingdom Come HDR fixes for [Luma Framework](https://github.com/Filoppi/Luma-Framework) (by Filoppi
  and contributors) were a helpful reference for how the game's HDR could work. The HDR in this mod is its own code; none
  of theirs is included.
- **[CPU Performance Patch](https://github.com/qahtni/kcd1-cpu-performance-patch)** by mrtaxerman (public domain): the
  method behind the cheaper far shadows.
- **[Native DLSS mod](https://github.com/qahtni/kcd1-dlss)** by mrtaxerman (public domain): the grass and water fixes, and
  the ideas behind the steadier hair, exact camera motion, motion blur with DLSS and finer bounced light.
- **[luisfelypehoffmanndev](https://github.com/luisfelypehoffmanndev)**: support for the Epic Games version.
- **[MFG-Unlocker](https://github.com/dashdogy/MFG-Unlocker)** by Michael Robles (MIT): the idea behind the lower input delay in
  v2.5.1. The code here is this mod's own.
- **NVIDIA**: DLSS, DLSS Frame Generation, Reflex and Streamline 2.14.16 (downloaded by the installer from NVIDIA's
  release), under NVIDIA's licenses.
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT), [MinHook](https://github.com/TsudaKageyu/minhook)
  (BSD 2-Clause), [miniz](https://github.com/richgel999/miniz) (MIT, in the setup).
- Menu fonts: [Cinzel](https://github.com/NDISCOVER/Cinzel) and
  [EB Garamond](https://github.com/octaviopardo/EBGaramond12), SIL Open Font License 1.1
  (texts in [third_party/fonts](third_party/fonts)).

This mod was called KCD NativeFG before v2.1.0. It is unofficial and not affiliated with Warhorse Studios, Deep Silver or
NVIDIA.

Kingdom Come: Deliverance © Warhorse Studios / Deep Silver. This repository contains none of the game's files.
