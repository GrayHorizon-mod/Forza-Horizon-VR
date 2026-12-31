# Installation

Official downloads are available **only** on the [Releases](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest) page. Download the zip matching your game:

* **Forza Horizon 6:** [GrayHorizon-FH6.zip](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH6.zip)
* **Forza Horizon 5:** [GrayHorizon-FH5.zip](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH5.zip)
* **Forza Horizon 4:** [GrayHorizon-FH4.zip](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH4.zip)
* **Forza Horizon 3:** [GrayHorizon-FH3.zip](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH3.zip) *(Uses a separate sandboxed launcher — see [Forza Horizon 3](#forza-horizon-3))*

---

## Automatic Install (FH4, FH5 & FH6)

For **Forza Horizon 4, 5, and 6** (Steam or Game Pass / Microsoft Store), `GrayHorizon Settings.exe` handles the file installation automatically:

1. Download the zip for your game.
2. Right-click the zip → **Extract All** into any folder (for example, on your Desktop or in `Downloads`).
3. Open `GrayHorizon Settings.exe` in the extracted folder and select your game install when prompted.
   * **Steam:** Copies the mod DLLs, Settings app, `.ini`, and upscaler DLLs directly into your game folder.
   * **Game Pass / Microsoft Store:** Windows will ask for administrator permission to copy the files into your game's `Content` folder and rename `xinput1_3.dll` to `xinput1_4.dll`.
4. Configure your in-game HUD and video settings (see [Quick start](README.md#quick-start)).
5. Launch the game with your VR headset connected and press `Ctrl+Space` to recenter (the mod also auto-recenters the first time you put the headset on).

> [!TIP]
> After auto-installing, you can launch `GrayHorizon Settings.exe` from the installed game folder (or your Start menu/shortcut) anytime—you no longer need the temporary extracted zip folder.

## Updating

You do not need to uninstall or re-extract a new zip manually when a new release comes out:

1. Open **GrayHorizon Settings.exe**.
2. If an update is available, an **Update** button appears directly over the current version number.
3. Click the button to download and apply the update in place—your saved HUD layouts, per-car seat positions, and settings are preserved.
---

## Steam (Manual Install)

If you prefer to copy the files yourself on Steam:

1. Download the zip for your game.
2. Right-click the game in Steam → **Manage** → **Browse local files**.
3. Copy **all files** from the zip into that folder (next to `ForzaHorizon4.exe`, `ForzaHorizon5.exe`, or `ForzaHorizon6.exe`):
   * `xinput1_3.dll` (the mod) and `openxr_loader.dll`
   * `GrayHorizon Settings.exe`
   * `gh4vr.ini` / `gh5vr.ini` / `gh6vr.ini`
   * **FH4 only:** The DLSS and FSR DLLs included in the zip
   * **FH5 only:** The FSR DLLs included in the zip
4. Set your in-game video and HUD settings (see [Quick start](README.md#quick-start)).
5. Start the game with your headset connected and switch to **cockpit view**.
6. Press `Ctrl+Space` to recenter.

> [!NOTE]
> **File Locations:** Settings, logs, HUD layouts, seat positions, and performance files stay directly in the game folder (`gh4vr*`, `gh5vr*`, or `gh6vr*`).

---

## Game Pass / Microsoft Store (Manual Install — FH5 & FH6 Only)

> [!IMPORTANT]
> **Forza Horizon 4** is no longer sold or on Game Pass, and its old Microsoft Store version **cannot be modded**—use the Steam version instead. If you have FH4 progress on the old Store/Game Pass version, the separate [FH4 Save Converter](https://github.com/GrayHorizon-mod/FH4-Save-Converter) can transfer your profile to Steam (or back) if you own both versions on the same Xbox account.

1. In the Xbox app, right-click the game → **Manage** → **Files** → **Browse** to open the install folder. The game executable lives inside the `Content` subfolder (example: `C:\XboxGames\Forza Horizon 6\Content`).
   * *Older installs may show an **Enable advanced management features** button — turn it on first if present.*
2. Copy **all files** from the zip into that `Content` folder (`xinput1_3.dll`, `openxr_loader.dll`, `GrayHorizon Settings.exe`, and the `.ini`).
3. Allow administrator permission when Windows prompts you.
4. **Rename `xinput1_3.dll` to `xinput1_4.dll`** in the `Content` folder (Game Pass versions load the mod under that name).
5. Set your in-game video and HUD settings (see [Quick start](README.md#quick-start)). *(Note: Game Pass stores its own video/HUD settings separately from any Steam copy).*
6. Launch from the Xbox app with your headset connected and switch to **cockpit view**.
7. Press `Ctrl+Space` to recenter.

### Game Pass Notes
* **Where settings are stored:** Windows prevents Store games from writing to their own install folder, so GrayHorizon keeps your active files in `Documents\GrayHorizon\FH5` or `Documents\GrayHorizon\FH6`. The `.ini` in the `Content` folder is only the initial starting copy—always edit the one in `Documents` or use `GrayHorizon Settings.exe` (which uses that folder automatically).
* **Monitor Auto HDR:** If the game window on your monitor looks brighter or darker than the headset, Windows may be applying Auto HDR to Store games. That only affects the desktop monitor; disable Auto HDR in Windows Display Settings if you want them to match.

---

## Forza Horizon 3

FH3 runs inside Windows' UWP app sandbox, which changes how it installs and launches:

* **SteamVR is required:** GrayHorizon selects SteamVR for FH3 regardless of your default OpenXR runtime. Without SteamVR installed, the game launches flat without VR.
* **Launch from GrayHorizon Settings:** Start FH3 using the **Start Forza Horizon 3** button in `GrayHorizon Settings.exe` (or the desktop shortcut it offers to create, or `GrayHorizon FH3.exe`). Launching from the Start menu or Xbox app does not load VR.
* **Telemetry included:** Full **FH3 Data Out** telemetry (for motion rigs, bass shakers, and dashboards) is bundled.
* **Intel Arc note:** The launcher does not load `FH3ArcFix` yet.

### Microsoft Store Install (Standard, in `C:\Program Files\WindowsApps`)
1. Unzip `GrayHorizon-FH3.zip` into a folder of your own (such as `Documents\GrayHorizon-FH3` or `D:\Games\GrayHorizon-FH3`)—**not** inside `Program Files`. Keep all extracted files together.
2. Open `GrayHorizon Settings.exe` and press **Start Forza Horizon 3** (bottom right).
3. Say **Yes** when asked to create a desktop shortcut so you can launch FH3 directly in the future (`GrayHorizon FH3.exe` also works—it opens Settings and launches the game the same way).
   * *Note: `GrayHorizon FH3.exe` grants FH3 permission to read your mod folder without administrator rights and injects the mod. Some antivirus programs flag custom game launchers—if yours blocks `GrayHorizon FH3.exe`, add an exclusion for this folder.*

### Unlocked / Loose Folder Copy of FH3
1. If your install has a developer mode option, turn it on.
2. Close FH3, rename the game's `GFSDK_Aftermath_Lib_UWP.x64.dll` to `gfsdk_orig.dll`, and copy all files from `GrayHorizon-FH3.zip` into the game folder. *(If `gfsdk_orig.dll` is already there, the mod is already installed—skip the rename so you don't overwrite the game's original DLL).*
3. Open `GrayHorizon Settings.exe` and press **Start Forza Horizon 3** (and accept the desktop shortcut prompt if desired).
   * *Note: If started from the Start menu or Xbox app on a loose copy, VR still works, but OpenXR Toolkit settings and FH3 Data Out will not work and a warning message will appear (`start_note=0` in `gh3vr.ini` turns this message off).*

### FH3 Details & Features
* **Where files are stored:** The sandbox only lets FH3 write to its own data folder: `%LOCALAPPDATA%\Packages\Microsoft.OpusPG_8wekyb3d8bbwe\LocalState` (paste that path into File Explorer's address bar). Your `gh3vr*` settings, logs, HUD layout, and seat positions live there, and `F3` screenshots go into its `Screenshots` subfolder. `GrayHorizon Settings.exe` finds this folder automatically.
* **DLSS:** NVIDIA stores its DLSS files in `C:\ProgramData\NVIDIA\NGX`, which the Windows sandbox cannot read:
  * *Standard Microsoft Store install:* DLSS will not start, even with folder permission (NVIDIA's driver rejects it with `0xbad00002` in the log). Use **FSR** or **TAA** there.
  * *Loose folder copy:* DLSS works once FH3 is granted read permission. Open **Command Prompt as administrator** and run this once (the uninstaller shows the command to revert it):
    ```cmd
    icacls "C:\ProgramData\NVIDIA\NGX" /grant "*S-1-15-2-1987231219-3494637732-3076478737-3503969843-3465841799-2831659819-1889736820:(OI)(CI)(RX)"
    ```
* **OpenXR Toolkit:** Works in FH3 when launched from GrayHorizon Settings or `GrayHorizon FH3.exe`. On a new install it starts disabled—tick **Allow OpenXR Toolkit** under **GrayHorizon Settings → Options** first. Due to sandbox limits, features requiring extra DLL access (such as eye tracking) are unavailable in FH3.
* **FH3 Data Out (Telemetry):** Because FH3 never received the native Data Out option of later games, `FH3DataOut.exe` (included beside GrayHorizon Settings) sends the exact same UDP telemetry packet from outside the game for SimHub, FlyPT Mover, DR Sim Manager, and similar tools.
  * On GrayHorizon Settings' **Data Out** tab, tick **Start FH3 Data Out with the game** and configure up to three `address:port` destinations (SimHub listens on `127.0.0.1:8888` by default). It launches minimized with FH3 and closes when the game exits. Standalone settings are stored in `FH3DataOut.ini` (see `FH3 Data Out.html` in the zip for more details).

---

## ReShade (Optional)

GrayHorizon can render [ReShade](https://reshade.me) effects (sharpening, color grading, LUTs, etc.) inside the headset across all four games on both Steam and Game Pass. GrayHorizon loads ReShade directly, so you do not need to run ReShade's own installer.

1. Close the game. In **GrayHorizon Settings → Options**, press **Set up ReShade...** next to **ReShade effects in VR**, and confirm.
2. Settings downloads ReShade and its default shaders, configures them for the game, and ticks **ReShade effects in VR** (`reshade=1`). This takes about a minute; the status line shows progress.
3. Start the game, press Home on your keyboard to open the ReShade overlay, and tick the effects you want with the mouse. The overlay appears in the headset as well as on your monitor, and the effects change live around it.

> [!TIP]
> Press Set up ReShade... once per game you want ReShade in. Pressing it again later updates ReShade to the newest version while preserving your presets and active effects. To turn ReShade off, untick ReShade effects in VR.

## How ReShade Works in GrayHorizon

- **What gets downloaded:** Settings downloads ReShade with full add-on support from reshade.me (required for VR sync; Settings verifies ReShade's digital signature and extracts only ReShade64.dll without running ReShade's installer) along with ReShade's two default shader packs from GitHub (Standard effects and SweetFX). ReShade is created by crosire, not GrayHorizon.
- **Where files go:** Inside the active mod folder where GrayHorizon's .ini lives (the game folder on Steam, Documents\GrayHorizon\FH5 or FH6 on Game Pass, or FH3's mod/data folders). The DLL is placed in a ReShade subfolder, shaders in reshade-shaders, and configs in ReShade.ini and ReShadePreset.ini. Nothing is written to C:\Program Files\WindowsApps.
- **FH3 behavior:** Always start FH3 from GrayHorizon Settings. With ReShade effects in VR ticked, Settings copies ReShade into the FH3 folder as d3d12.dll on launch, and renames it to d3d12.dll.off when unticked.
- **Automatic monitor-to-headset sync:** ReShade maintains separate effect states for the monitor and headset (ReShadeVR.ini). GrayHorizon automatically mirrors your preset, active effects, order, and settings from the monitor overlay to the headset. It disables ReShade's built-in Effect Runtime Sync add-on to prevent double-reloading frame rate drops (reshade_builtin_sync=1 in the .ini reverts to ReShade's built-in sync).
- **The overlay in the headset:** ReShade itself only draws its overlay on the monitor. While it is open and VR is running, GrayHorizon shows the monitor's picture, overlay and mouse pointer included, on a panel about a metre in front of the seat, a little below eye level. Only ReShade's own window is shown, not the game picture beside it, so more of the road stays in view; the panel follows when you resize ReShade's window (reshade_vr_crop=N shows a fixed N% of the width instead). Use it with the mouse just like on the monitor; the effects you change show live in the view around the panel. The panel's size follows **Menu size** in the headset menu, and it disappears when you close the overlay (reshade_vr_menu=0 keeps the overlay on the monitor only).
- **Zero-cost monitor preview while driving:** Running ReShade on the desktop monitor costs nearly as much GPU time as running it in the headset. While VR is active, GrayHorizon automatically turns off ReShade effects on the monitor whenever the Home overlay is closed, and turns them back on when you open the overlay to adjust settings (reshade_monitor=1 keeps monitor effects on at all times, including for desktop screenshots). This is handled by the GrayHorizon ReShade add-on.
- **No global OpenXR conflicts:** If you previously disabled ReShade's OpenXR layer in the Windows Registry because of issues in other VR games, leave it off—GrayHorizon activates the layer solely for Forza without double-loading, and works alongside OpenXR Toolkit and motion compensation.
- **Depth effects disabled by default:** ReShade's Generic Depth add-on checks every draw call (causing heavy FPS loss) and only aligns with one eye in VR, breaking depth effects like MXAO and Depth of Field. Color and sharpening shaders do not need it, so GrayHorizon disables it automatically (reshade_depth=1 re-enables it).
- **Performance & custom shaders:** Every shader runs at full headset resolution per eye—if you enable heavy effects, re-run Learning mode so resolution scaling accounts for the extra load. You can add extra shader packs by dropping them into reshade-shaders\Shaders and reshade-shaders\Textures.
- **Using an existing ReShade install:** If you already ran ReShade's own installer with full add-on support targeting OpenXR, simply tick ReShade effects in VR. GrayHorizon loads C:\ProgramData\ReShade\ReShade64.dll by default (override with reshade_dll). On Game Pass, use the button in GrayHorizon Settings instead of ReShade's installer.

## Updates

GrayHorizon Settings.exe checks the GitHub Releases page whenever it opens (this is the only component that connects to the internet, and you can disable the check in Settings). If a newer release is available, an Update button appears:
- Make sure the game is closed before updating.
- Every download is cryptographically signature-checked—if a file fails verification, it is discarded and nothing is modified.
- Only the mod binaries are replaced; your .ini config, HUD layouts, and seat positions are untouched.
- On Game Pass, Settings replaces xinput1_4.dll and prompts for administrator permission if needed. If GrayHorizon Settings.exe itself updates, it restarts automatically.
- Update activity is logged to gh?vr_update.log (located in Documents\GrayHorizon\FH5 or FH6 on Game Pass).
- You can check your installed version inside GrayHorizon Settings or on the Details tab of the mod DLL in File Explorer.

## Uninstalling

- **Steam:** Delete the copied DLLs, GrayHorizon Settings.exe, ReShade folders (if installed), and all gh?vr* files in the game folder.
- **Game Pass:** Delete the mod files in the game's Content folder, then delete the Documents\GrayHorizon\FH5 or FH6 folder.
- **Forza Horizon 3:** Close FH3 and GrayHorizon Settings, run Uninstall GrayHorizon FH3.cmd from your mod folder (it shows what it will remove, asks first, and deletes the desktop shortcut), then delete the mod folder.
  - **If you put the mod in FH3's own folder (loose-folder copy), do not delete that folder, even though the uninstaller's last message says to: it is the game.** Instead, delete the mod's `GFSDK_Aftermath_Lib_UWP.x64.dll`, rename `gfsdk_orig.dll` to `GFSDK_Aftermath_Lib_UWP.x64.dll`, then delete the mod's other files.
