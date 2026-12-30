# Building GrayHorizon from source

The source of GrayHorizon, the VR mods for Forza Horizon 3, 4, 5 and 6, and of GrayHorizon Settings.
Downloads, install steps and the player guide are in the [README](README.md).

## What is where

| Folder | Builds | Goes in the game folder as |
|---|---|---|
| `FH3VR/dll` | the FH3 mod | `GFSDK_Aftermath_Lib_UWP.x64.dll` |
| `FH3VR/launcher` | the FH3 launcher (starts the Store game with the mod) | `GrayHorizon FH3.exe` |
| `FH3VR/settings` | GrayHorizon Settings for FH3 | `GrayHorizon Settings.exe` |
| `FH4VR/dll` | the FH4 mod | `xinput1_3.dll` |
| `FH5VR/vr` | the FH5 mod | `xinput1_3.dll` (`xinput1_4.dll` for Game Pass) |
| `FH6VR/vr` | the FH6 mod | `xinput1_3.dll` (`xinput1_4.dll` for Game Pass) |
| `FHVRSettings` | GrayHorizon Settings for FH4, FH5 and FH6, and the translations (`lang`) | `GrayHorizon Settings.exe` |

Each mod is one DLL built from a few `.cpp` files that pull in shared `gh*.inc` parts (menu, warp, photos,
ReShade, joystick, crash log ...). The `.inc` files with the same name are kept in step by hand across the four
games, so a fix in one usually belongs in the others too.

The comments carry the history: what the game does, what was tried, what failed and why, with dates and
GitHub issue numbers. "GrayHorizon" in them is the author's own test drive or decision; "a player" is someone who reported it.

FH3 Data Out (`FH3DataOut.exe`, in the FH3 zip) has its own repository: https://github.com/GrayHorizon-mod/Forza-Horizon-3-UDP-Data-Out

## Building

Windows, Visual Studio 2022 Build Tools (C++ desktop workload). Each folder has a `build.bat` that finds the
Build Tools itself.

The DLSS and FSR SDKs are not in this repository. Put them in `FH4VR/third_party` (all four mods use that copy):

    git clone --branch v310.9.1 https://github.com/NVIDIA/DLSS.git FH4VR/third_party/dlss
    git clone --branch v2.3.0 https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK.git FH4VR/third_party/fsr

Then run `build.bat` in the folder you want. GrayHorizon Settings embeds the translations from
`FHVRSettings/lang`, so build it from that folder.

A build of your own is not signed with GrayHorizon's update key, and its Settings' updater still points at the
official releases. If you publish a version of your own, give it its own name and update source, so players can
tell it from GrayHorizon.

## License

Copyright (C) 2026 GrayHorizon

GrayHorizon is free software: you can redistribute it and/or modify it under the terms of the GNU General Public
License version 3 as published by the Free Software Foundation (see [`LICENSE`](LICENSE)). It is distributed in
the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
FITNESS FOR A PARTICULAR PURPOSE.

You are welcome to build on it, for other games too. A link back to this repository is appreciated.

**Linking exception.** As additional permission under section 7 of the GPL: if you modify this program, or any
covered work, by linking or combining it with the NVIDIA DLSS SDK (NGX) or NVIDIA Streamline, or with the AMD
FidelityFX SDK runtime libraries (or modified versions of those libraries), containing parts covered by the terms
of their NVIDIA or AMD licenses, the licensors of this program grant you additional permission to convey the
resulting work. Corresponding Source for a non-source form of such a combination shall not include the source code
for the parts of those NVIDIA or AMD libraries used, as well as that of the covered work.

Third-party parts keep their own licenses: see [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

Forza Horizon is © Microsoft / Playground Games. GrayHorizon contains no game code or assets and is not
affiliated with or endorsed by Microsoft, Playground Games, NVIDIA or AMD.
