# Changelog

## v2.5.6

**DLSS and DLAA now stay on in dialogues.**

- **Fixed DLSS and DLAA in dialogues.** The mod took a dialogue for the pause menu: DLAA switched off for the whole talk, and
  DLSS lost part of its anti-aliasing. Both now stay on.
- **Cleaner camera cuts.** When the camera jumps to another speaker, or you are moved to another place, DLSS starts fresh
  instead of fading the old picture into the new one. That was mostly visible in dark scenes.

Tested on Steam in fullscreen with DLAA and 2x frame generation, in a daytime dialogue in Rattay. DLSS Quality, dark dialogues,
HDR and the Epic Games version weren't tested again for this release. If something looks wrong, please report it with your
`kcd_clarity.log`. You can go back to
[v2.5.5](https://github.com/gamer20088/kcd-smooth-frames/releases/tag/v2.5.5) at any time.

## v2.5.5

**Epic Games support, and no more black stripes with DLSS.**

- **Fixed black stripes on water, hair and horse manes with DLSS**, seen at night near lamps and torches since v2.5.2.
  These surfaces also picked up the wrong lamps with DLSS in every earlier version; now they use the right ones. DLAA and
  Game AA never had this. Thanks to luisfelypehoffmanndev for the report and the tests.
- **The Epic Games version of the game now works**, thanks to
  [luisfelypehoffmanndev](https://github.com/luisfelypehoffmanndev), who found its addresses and tested DLSS and frame
  generation on it. The setup finds it by itself.

Tested on Steam in fullscreen with DLSS Quality and 2x frame generation, by day and at night by a fire, next to a horse.
I never got the stripes in my own game, so that fix is proven with a separate test program that shows the fault without
it and none with it. I don't have the Epic Games version, so this exact release hasn't been run there. HDR wasn't tested
again. If something looks wrong, please report it with your `kcd_clarity.log`. You can go back to
[v2.5.4](https://github.com/gamer20088/kcd-smooth-frames/releases/tag/v2.5.4) at any time (Steam only).

## v2.5.4

**No more restart after installing.**

- **Frame generation works from the first start.** On a new install, the menu could say "4x" while 2x was running, and
  told you to restart. It now starts at 2x, and any other choice applies right away.
- **The game's own Antialiasing setting is greyed out and locked while DLSS or DLAA is on**, because the mod does that
  job then. Pick **Game AA** in the Delete menu to use it again. If the game's page is open, close and reopen it to see the
  change.
- **The menu shows the running frame generation correctly during the intro.**

Everything in the Delete menu applies without a restart. The one thing to do before you start the game: for HDR, switch HDR
on in Windows first.

Tested in the main menu (and a slightly earlier build in the pause menu), windowed and with a 60 FPS limit,
including a first start with new settings. HDR and fullscreen weren't tested again. If something looks wrong, please
report it with your `kcd_clarity.log`. You can go back to [v2.5.3](https://github.com/gamer20088/kcd-smooth-frames/releases/tag/v2.5.3) at any time.

## v2.5.3

**Mostly fixes, and a little faster with DLSS.**

- **Fixed: the map showed through Henry in the inventory** when you opened the inventory from the map with DLSS on.
- **Fixed: sun rays vanished for a moment** when you turned back toward the sun with DLSS on.
- **Fixed: DLSS could stay at full resolution after one failed frame**, until you changed the setting. It now tries again
  by itself.
- **Fixed: short taps were sometimes missed** on Delete and on the frame generation key.
- **Fixed: F10 saved large diagnostic pictures into the game folder**, even when another program was in front. It now
  takes Ctrl+Shift+F10 in the game. If you have old `kcd_*.bmp` files in `Bin\Win64`, you can delete them.
- **The FPS limit now also works in the intro and on loading screens.**
- **A damaged settings file is handled better.** The mod uses safe values, and Delete opens the menu if the saved key is unusable.
- **Setup:** Uninstall now also removes a mod that was copied in by hand, and a full disk no longer leaves a broken file.
- **A little less processor work with DLSS.** In a test on an RTX 3080 Ti at 1440p with DLSS Quality it saved about 0.2 ms
  per frame, out of about 7.7 ms. DLAA's speed stays the same.

Tested in play in one place (Rattay castle), windowed and with a 60 FPS limit. This version wasn't tested with HDR, in
fullscreen, at night, in rain or indoors. If something looks wrong, please report it with your `kcd_clarity.log`. You can go
back to [v2.5.2](https://github.com/gamer20088/kcd-smooth-frames/releases/tag/v2.5.2) at any time.

## v2.5.2

**A bit faster with DLSS.**

- **Less wasted work below full resolution.** The game always calculated its main lighting for the whole screen, even
  when DLSS drew a smaller picture. It now covers only the picture DLSS uses.
- **Cheaper edge repair.** The mod mends the picture's edge for the game's effects when DLSS is on. It now mends only as
  much as each effect needs, and all at once.

In a test on an RTX 3080 Ti at 1440p with DLSS Quality, these two steps took about 0.8 ms less per frame, out of about
9.4 ms. Your gain depends on your card and the scene. DLAA was never affected, so its speed stays the same.

Tested in play in one place (Rattay castle) at all four DLSS levels. HDR wasn't tested again; its code hasn't changed.

## v2.5.1

**Fixes, less input delay and a shorter menu.**

- **Fixed: the game could freeze while starting.** It was rare and depended on timing. If your game sometimes got stuck
  on a black screen at launch, please try this version.
- **Fixed: keys reached the game while the mod's menu was open.** Esc opened the game's pause menu behind it. The game no
  longer gets your key presses while the menu is open, and Esc now closes the menu.
- **Fixed: the menu came back tiny** after minimising the game with the menu open.
- **Less input delay:** without frame generation (with Reflex on), and with the FPS limit. In a test on an RTX 3080 Ti a
  60 FPS limit showed each frame about 4 ms sooner, just as evenly.
- **Shorter menu.** The mod now decides whatever has one sensible answer, so those switches are gone.
  - Motion blur follows the game's own option, with DLSS and DLAA.
  - The cheaper far shadows from v2.4.0 are always on. To turn them off, start the game once, then set
    `far_shadows=0` under `[performance]` in `kcd_clarity.ini`.

Tested in play on an RTX 3080 Ti, windowed and fullscreen, with DLSS and DLAA. HDR wasn't tested again for this version;
its code hasn't changed.

The idea for the shorter delay comes from [MFG-Unlocker](https://github.com/dashdogy/MFG-Unlocker) by Michael Robles.

## v2.5.0

**A better picture in motion, above all with DLSS.**

- **Motion blur with DLSS.** Below full resolution DLSS had no motion blur, because the game's own blur breaks there.
  The mod now draws it on the finished picture. It follows the game's Motion Blur option; the switch is **Delete >
  Graphics > Motion blur**. DLAA still uses the game's own.
- **Smoother grass and water ripples.** The game moves nearby grass and water ripples only about 30 times a second.
  They now move with every frame.
- **Steadier hair and beards** with DLSS and DLAA. Strands now move with the head instead of trailing behind it.
- **More exact camera motion.** The game's own camera data isn't exact far from the map's corner, so close things
  could appear to move while the camera stood still.
- **Finer bounced light with DLSS** (switch on the Graphics page, on by default). DLSS also shrinks the light that
  bounces into shaded places, which can make it blocky at low render quality. In a test at DLSS Quality it cost about
  1% FPS.

Tested in play on an RTX 3080 Ti in Rattay with DLSS and DLAA. Hair in conversations, water ripples and the new blur
with HDR still need more play, so please report anything odd.

The grass and water fixes, and the ideas for the rest, come from mrtaxerman's public domain [Native DLSS
mod](https://github.com/qahtni/kcd1-dlss). Thank you!

## v2.4.0

**A little more FPS.**

- New switch: **Delete > Graphics > Lighter far shadows** (off by default). Shadows more than about 27 m away are
  redrawn less often. In a test in Rattay's castle on an RTX 3080 Ti it gave about 2 to 8% more FPS, depending on the
  view. The catch: shadows of things moving far away can move in small steps. Based on the public domain
  [CPU Performance Patch](https://github.com/qahtni/kcd1-cpu-performance-patch) by mrtaxerman.
- Less processor work in DLSS mode, with the same image.

## v2.3.4

**Fixes DLSS and frame generation never starting for some players.**

- DLSS, DLAA and frame generation stayed off ("Paused (menu)" while walking around) when the game's own anti-aliasing
  was set to anything but SMAA 2TX. The mod now switches the game to SMAA 2TX by itself while DLSS or DLAA is on.
- With **Game AA** picked, frame generation no longer stays paused when the game uses another mode than SMAA 2TX.

## v2.3.3

**Cleaner first start and setup. The mod itself works the same as v2.3.2.**

- The frame generation runtime's own menu is now hidden from the very first start, not only after the first restart.
- The setup deletes its downloads (about 470 MB) when it is done, also ones left by older versions.
- Updating downloads nothing when the runtime files are already installed.
- Uninstall also removes the mod when its `dinput8.dll` had been replaced by hand.

## v2.3.2

**One DLSS model for everyone again.**

- Removed the DLSS model setting added in v2.3.1. The New model (M) cost far too much speed: on an RTX 3080 Ti at
  2560x1440 with DLAA, 5.7 ms per frame against 0.5 ms for model E.
- DLSS and DLAA always use model E. If you had picked New, updating switches you back by itself.

## v2.3.1

**A choice of DLSS model for newer cards.**

- New setting **Delete > Graphics > DLSS model**, for both DLSS and DLAA. It switches live:
  - **Standard** (model E): light, and still the default for everyone.
  - **New** (model M): NVIDIA's newer kind of model, meant for RTX 40 and 50 cards. Not yet tested on those cards;
    feedback is welcome.
- New is slow on RTX 20 and 30 cards, and the menu says so. On an RTX 3080 Ti at 2560x1440 it took 5.7 ms per frame with
  DLAA, against 0.5 ms for Standard.

## v2.3.0

**Native HDR, and a simpler choice of anti-aliasing.**

- **Native HDR10** (off by default): the sun, sky, fire and reflections keep the brightness the game normally cuts off,
  up to your display's own peak. Everything else keeps the game's look. Works with DLSS, DLAA and frame generation.
  Switch HDR on in Windows before starting the game, then Delete > Display > HDR; the switch works live.
- **Image brightness** and **Menu brightness** sliders for HDR: menus, inventory, map and HUD can be dimmer than the world.
- Anti-aliasing is now one choice of three: **DLSS**, **DLAA** or **Game AA**. The game's own setting is shown greyed out
  while DLSS or DLAA is on, and changing it no longer switches DLSS off. If you had picked a game mode in this menu
  before, set it in the game's options now.
- DLSS always uses **model E**, which looks best in this game. The model list is gone; other choices are replaced.
- Fixed: garbled letters in the Delete menu while scrolling, and in the FPS counter, with frame generation on.
- A little less CPU work per frame in busy scenes.
- Turn off RTX HDR, Windows Auto HDR and other HDR mods for this game: two at once look wrong.

## v2.2.0

**New look and a simpler menu.**

- The Delete menu is restyled to fit the game: engraved titles, parchment text, gold frame, a soft fade when it opens.
- Only settings that are a real choice are left. Fixes that everyone should have on (stable pause-menu backgrounds,
  HUD protection, shadow noise fixes, pausing in menus and similar) are on by default and no longer have a switch.
- V-Sync is now the game's own setting (or your NVIDIA driver's). If you had set a V-Sync override in this mod's old
  menu, it is cleared once: set V-Sync in the game's options instead.
- The CNN model (E) no longer shows as "Default" in the menu before a save is loaded.
- Rendering and frame generation are unchanged. Your other settings carry over.

## v2.1.0

- **New name: KCD Smooth Frames** (was KCD NativeFG). Menu title, launch hint ("Press Delete for KCD Smooth Frames")
  and log updated; settings and files keep their names, so your settings carry over.
- **New setup program:** `KCD-Smooth-Frames-Setup.exe` replaces the PowerShell script as the way to install. The mod
  is inside it; it downloads only the frame generation runtime and NVIDIA's files (official releases, pinned
  SHA-256), backs up what it replaces, and has Install / Update / Uninstall buttons. It recognises and updates any
  earlier version, however it was installed. The script stays available as `tools/Install-KCDSmoothFrames.ps1`.
- Version shown in the menu is now the release version (was 0.2.0).
- Rendering, frame generation and settings unchanged from v2.0.0.

## v2.0.2

- The zip now includes `Install-NativeFG.ps1`: one download, one thing to run; everything else is downloaded
  automatically. Installer default is v2.0.2.
- README: multiplier changes apply right away (the restart note was wrong).
- `dinput8.dll` unchanged from v2.0.0.

## v2.0.1

- Simpler README, release readme and installer wording. The installer is now `Install-NativeFG.ps1` and installs
  v2.0.1 by default.
- The mod itself (`dinput8.dll`) is unchanged from v2.0.0.

## v2.0.0

**Own in-game menu; the frame generation runtime now runs hidden in the background.**

- **In-game menu on Delete**, in four tabs (Graphics, Frame Generation, Display, Advanced). Settings save
  automatically; settings that need a restart are marked. A "Press Delete for KCD NativeFG" hint shows for a few
  seconds at launch. The menu works from the title screen on.
- **Frame generation controlled from the menu:** Fixed 2x to 6x (5x and 6x experimental), or Dynamic with a target
  frame rate. The runtime's own menu, overlay, shortcuts and start-up banner are hidden. Fixes 3x and above running
  at 2x.
- **DLSS upscaling and DLAA.** Anti-aliasing can be the game's own modes, DLAA, or DLSS at Quality, Balanced,
  Performance or Ultra Performance, with a DLSS model choice. DLAA is now the default image (`[general] output=1`).
- **Image:** stable pause-menu backgrounds, the game's motion blur kept under DLAA, sharper textures, sky motion
  vectors fixed, inventory portrait alignment under DLSS.
- **Performance:** no DLSS work while its image isn't shown, cheaper edge clamp, shadow-noise options.
- **Display:** frame rate limiter, NVIDIA Reflex, V-Sync override, FPS counter, read-only view of the NVIDIA driver
  profile.
- **Display scaling:** correct resolution and working menu mouse at Windows display scales above 100 %.
- **Diagnostics:** GPU timing per frame segment, backend status, a log line for every feature that is off and why.
- Removed two obsolete settings (`fg_multiplier`, `arch_spoof`).
- Installer: the release no longer ships a `kcd_clarity.ini`; the mod writes defaults on first start, and
  `-Action Update` keeps yours.

## v1.2.0 (2026-11-25)

- Multipliers above 2x selectable (an in-place options detour inside `sl.dlss_g.dll`). 3x verified in gameplay.
- Menu detection: fewer random frame generation pauses in busy scenes.
- The frame generation overlay stays solid while it is open.

## v1.1.0-experimental (2026-11-25)

- `fg_multiplier` experiment for higher multipliers. Did not work; superseded by v1.2.0.

## v1.0.0 (2026-11-25)

- Game motion vectors and depth for frame generation, HUD recomposition (HUD-less + UI alpha), menu pausing.
  Verified at 2x.
