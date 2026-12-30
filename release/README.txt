KCD Smooth Frames
=================

Adds DLSS, DLAA, frame generation and native HDR to Kingdom Come: Deliverance (the first
game, DirectX 11), with an in-game menu on the Delete key.

Unofficial. Not affiliated with Warhorse Studios, Deep Silver or NVIDIA.

Requirements
------------
- Kingdom Come: Deliverance version 1.9.8 (the main menu should say 1.9.8-404-504czj4).
- NVIDIA RTX graphics card, recent driver, Hardware-accelerated GPU scheduling on.

Install (recommended)
---------------------
Close the game and run KCD-Smooth-Frames-Setup.exe from this folder, then click Install.
The mod is inside the setup; it downloads only the frame generation runtime and NVIDIA's
files from their official releases, checks every file, backs up what it replaces and
installs. Start the game and press Delete.
If Windows says "Windows protected your PC" (the setup is new and not code-signed), click
More info > Run anyway.

Install (manual)
----------------
1. Close the game. Open the game folder (Steam: right-click the game > Manage > Browse local files).
2. Install the frame generation runtime and NVIDIA Streamline 2.14.16 files listed under
   Credits below, as that runtime's own instructions describe.
3. Copy dinput8.dll and rtx-encore.jsonc into Bin\Win64 (Epic Games:
   Bin\Win64MasterMasterEpicPGO), next to KingdomCome.exe. If you
   already have an rtx-encore.jsonc there, keep yours.
4. Start the game and press Delete for the menu.

Settings
--------
Everything is in the menu (Delete). It saves to Bin\Win64\kcd_clarity.ini.

HDR (optional): switch HDR on in Windows before starting the game, then Delete > Display > HDR.
Turn off RTX HDR and Windows Auto HDR for this game.

Conflicts
---------
Can't be combined with other mods that use a dinput8.dll (Ultimate ASI Loader, the full
KCD1 Clarity).

Uninstall
---------
Run KCD-Smooth-Frames-Setup.exe and click Uninstall, or delete dinput8.dll, kcd_clarity.ini and
kcd_clarity.log from Bin\Win64.

Credits and licenses
--------------------
KCD Smooth Frames (formerly KCD NativeFG) is MIT licensed and based on KCD1 Clarity
(eonflux7). Frame generation runtime: RTX Encore 2.5.0 by SilyNoMeta
(https://github.com/SilyNoMeta/rtx-encore), not included. NVIDIA DLSS, DLSS Frame Generation,
Reflex and Streamline under NVIDIA's licenses; no NVIDIA files are included. Built with the
NVIDIA DLSS SDK, Dear ImGui (MIT) and MinHook (BSD 2-Clause); the setup uses miniz (MIT).
Menu fonts: Cinzel and EB Garamond (SIL Open Font License 1.1).
Grass and water fixes by mrtaxerman (kcd1-dlss, public domain).
License texts are in the licenses folder.
Source and bug reports: https://github.com/gamer20088/kcd-smooth-frames
