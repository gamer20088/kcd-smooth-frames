# Third-party components

Not committed to this repository. CMake downloads them at configure time and checks their SHA-256
hashes (pinned in `CMakeLists.txt` and `cmake/dlss-sdk-*.sha256`).

| Component | Version | License | Source |
|---|---|---|---|
| MinHook | v1.3.3 | BSD 2-Clause | https://github.com/TsudaKageyu/minhook |
| Dear ImGui | v1.91.5 | MIT | https://github.com/ocornut/imgui |
| miniz (setup only) | 3.0.2 | MIT | https://github.com/richgel999/miniz |
| NVIDIA DLSS SDK (NGX) | v310.9.1 | NVIDIA RTX SDKs license (`LICENSE.txt` in the SDK) | https://github.com/NVIDIA/DLSS |

Committed here and built into dinput8.dll as resources (the menu's fonts; details in `third_party/fonts/README.md`):

| Component | License | Source |
|---|---|---|
| Cinzel (Bold, Latin subset) | SIL Open Font License 1.1 (`third_party/fonts/OFL-Cinzel.txt`) | https://github.com/NDISCOVER/Cinzel |
| EB Garamond (Medium, Bold, Latin subset) | SIL Open Font License 1.1 (`third_party/fonts/OFL-EBGaramond.txt`) | https://github.com/octaviopardo/EBGaramond12 |

The cheaper far shadows (`src/game/far_shadows.cpp`) follow the method and byte patterns of the
[CPU Performance Patch](https://github.com/qahtni/kcd1-cpu-performance-patch) by mrtaxerman (public domain, The Unlicense).

Committed here and compiled into dinput8.dll: the grass patch and the water ripple module of
[kcd1-dlss](https://github.com/qahtni/kcd1-dlss) by mrtaxerman, commit 0c8170b (public domain, The Unlicense,
`third_party/kcd1-dlss/LICENSE`). The hair velocity rules, the double-precision camera matrix, the blur after the upscaler,
the bounced light finding and the way into the game's options page follow the same project; the code for them is this project's own.

The frame queue limit (`src/renderer/frame_queue.cpp`) follows an idea from
[MFG-Unlocker](https://github.com/dashdogy/MFG-Unlocker) by Michael Robles (MIT); the code is this project's own.

Downloaded by the installer at install time, never included in this repository or its releases (official sources,
SHA-256 pinned in `installer/setup.cpp` and `tools/Install-KCDSmoothFrames.ps1`):

| Component | Version | Author / license | Source |
|---|---|---|---|
| RTX Encore (frame generation runtime, installed as `version.dll`) | 2.5.0 | SilyNoMeta; terms of its own repository | https://github.com/SilyNoMeta/rtx-encore |
| NVIDIA Streamline SDK runtime files (`sl.*`, `nvngx_dlss.dll`, `nvngx_dlssg.dll`) | 2.14.16 | NVIDIA, NVIDIA's license | https://github.com/NVIDIA-RTX/Streamline |

The DLSS SDK headers and `nvsdk_ngx_s.lib` are used at build time only. `nvngx_dlss.dll` is NVIDIA's runtime and is
covered by NVIDIA's license, not by this project's MIT license.

Kingdom Come: Deliverance and its files are © Warhorse Studios / Deep Silver. This repository contains none of the
game's code, assets or shaders. It references addresses and byte patterns in `WHGame.dll`.
