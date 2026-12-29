# Building

You need Visual Studio 2022 (or its Build Tools) with the C++ x64 tools. CMake and Ninja come with it. The first build
downloads the libraries listed in [THIRD_PARTY.md](../THIRD_PARTY.md).

1. Run `build.cmd`. Output: `build\dinput8.dll`, the mod.
2. Run `installer\build.cmd`. Output: `installer\build\KCD-Smooth-Frames-Setup.exe`, with the mod inside.

## What is where

| Folder | Contents |
| --- | --- |
| `src/` | The mod. [ARCHITECTURE.md](ARCHITECTURE.md) describes each part. |
| `installer/` | The setup program. |
| `tools/` | The PowerShell version of the setup. |
| `release/` | The `README.txt` and the default frame generation settings (`rtx-encore.jsonc`) that go into the release zip. |
| `tests/` | Small standalone programs that check single parts without the game. `build.cmd` doesn't build them. |
| `third_party/fonts/` | The menu's fonts and their licenses. |
| `third_party/kcd1-dlss/` | The grass and water fixes by mrtaxerman (public domain). |
| `cmake/` | Checksums for the NVIDIA DLSS SDK download. |
| `docs/` | This page, the architecture and the pictures. |
