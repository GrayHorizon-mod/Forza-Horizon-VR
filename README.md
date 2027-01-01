# GrayHorizon: VR mods for Forza Horizon 3, 4, 5 and 6

# High CPU utilization in Forza Horizon 5 and 6 will be fixed with the next update. #

Not affiliated with Playground / Turn 10 / Xbox / Microsoft. Use at your own risk.

Four separate injectors (one per game) that share the same design and settings program, putting most of the game into stereo 3D with full OpenXR head tracking—cockpit, exterior cameras, and menus included.

GrayHorizon is free. If it provides enjoyment for you, [tips are welcome](https://ko-fi.com/GrayHorizon), though you are under no obligation to do so.

**Official downloads are only from the [Releases](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases) page.**  
**Latest download:** [FH3](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH3.zip) · [FH4](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH4.zip) · [FH5](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH5.zip) · [FH6](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/GrayHorizon-FH6.zip) (one zip per game)

<p align="center" width="100%">
<img src="media/fh3-hot-wheels.jpg" alt="FH3 Hot Wheels — minimap and speedometer in the cockpit, an event flag out in the world" width="24%">
<img src="media/fh4-night-race.jpg" alt="FH4 night race — laps, position and minimap placed" width="24%">
<img src="media/fh5-hot-wheels.jpg" alt="FH5 Hot Wheels — race info and minimap in the cockpit" width="24%">
<img src="media/fh6-tokyo.jpg" alt="FH6 Tokyo — minimap on the dash" width="24%">
</p>

## Features

- **Full 3D views & cameras:** Stereo 3D with OpenXR head tracking across cockpit, hood, bumper, chase cameras, drone mode (with wheel steering), photo mode, Forzavista, and cutscenes.
- **VR floating menus:** Menus float on a virtual screen in front of you.
- **Performance & scaling:** Built-in frame generation at half frame rate, stable cockpit camera (removes head-bob / G-force lean for motion rigs), canted per-eye rendering, optional foveated rendering, and picture trim.
- **Upscaling & anti-aliasing:** Supports DLSS (NVIDIA RTX), FSR (any GPU), or the mod's built-in TAA.
- **Learning mode:** Automatically finds the best picture size, render scale, and frame rate mode for your PC in around 10-15 minutes while you play.
- **Custom HUD & seating:** Floating per-car HUD panels (minimap, speedometer, race info, etc.) and auto-saved per-car seat/head positions.
- **3D screenshots & ReShade:** Capture 3D screenshots viewable inside your headset, plus optional [ReShade](INSTALL.md#reshade-optional) effects in VR installed with one click in Settings.
- **Toolkit & motion compensation:** Supports OpenXR Toolkit (enable under **Options** in Settings) and OpenXR motion compensation.
- **Easy control & telemetry:** Full F12 in-headset menu (or single-button wheel/controller navigation), one-click updates and a disable toggle in Settings, and full **FH3 Data Out** telemetry matching FH4/5/6.
- **Multi-lingual UI:** Settings app and in-headset F12 menu available in English, German, French, Spanish, Japanese, Chinese, and Russian.

## Quick start

1. Download the zip for your game from the links above or the [Releases](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest) page.
2. **Install:**
   - **FH4, FH5, and FH6 (Steam or Game Pass):** Right-click the zip → **Extract All**, open `GrayHorizon Settings.exe` in the extracted folder, and pick your game to auto-install (Game Pass prompts for administrator permission). Prefer to copy the files yourself? See [manual install](INSTALL.md#steam-manual-install).
   - **FH3 (Microsoft Store):** Unzip into a folder of your own (not `Program Files`), open `GrayHorizon Settings.exe`, and click **Start Forza Horizon 3**. Accept the desktop shortcut prompt if you want one-click launches later (`GrayHorizon FH3.exe` also works). Requires **SteamVR**; includes **FH3 Data Out**. See [Forza Horizon 3](INSTALL.md#forza-horizon-3).
3. **HUD & game defaults:** Keep HUD Safe Frame set to the default (**FH3:** H 7 / V 20 · **FH4:** H 8 / V 37 · **FH5 & FH6:** H 5 / V 9). In **FH6**, set Radar position to **Center right**.
4. Launch the game with your headset connected.
5. Press `Ctrl+Space` to recenter (it also recenters automatically the first time the headset reports you’re wearing it).
6. **First-time setup:** A welcome wizard appears in the headset offering to adjust picture trims, choose an upscaler and foveated rendering, and start Learning mode.
7. **Adjust HUD & seating:** Press `F12` to open the in-headset menu for seat/head position, HUD panels, and video options. Navigate with Arrow keys, `Enter`, and `Esc`, or [bind a single wheel/controller button](HUD-AND-SEAT.md#using-the-menu-on-a-wheel-or-a-controller).
8. Fine-tune HUD capture boxes if any gauge is clipped or two panels overlap.  See [HUD-AND-SEAT.md](HUD-AND-SEAT.md) for information and a menu summary.

### Update

When a new release is available, an update button appears over the current version in **GrayHorizon Settings.exe**—click it to update in place.

### Learning mode (experimental)

Learns the best picture size, render scale, and frame rate mode for your PC in a few short drives (~10 minutes) with no game restarts required:

- New headsets see welcome pages first (trims, upscaler, foveated rendering); the final page launches Learning mode.
- Drive somewhere busy. **FH5** and **FH6** adjust sizes while you drive; **FH3** and **FH4** ask you to pause for each change. Image quality or FPS may temporarily drop while sizes are tested.
- When finished, pause the game to choose **Smooth** (full rate) or **Sharp** (half rate + frame generation). Re-run anytime from the headset menu (**System → Learning mode**), such as after changing trims or graphics settings (see [Learning mode](SETTINGS.md#learning-mode)).

### Uninstall

- **FH4 / FH5 / FH6:** Delete the mod's files from the game folder (plus `Documents\GrayHorizon` on Game Pass).
- **FH3:** Run `Uninstall GrayHorizon FH3.cmd` (also removes the desktop shortcut), then delete its folder. If you put the mod in FH3's own folder, don't delete that folder: it is the game. See [INSTALL.md](INSTALL.md).

Full install steps, Game Pass notes, and the [FH4 Save Converter](https://github.com/GrayHorizon-mod/FH4-Save-Converter) are in [INSTALL.md](INSTALL.md).

## Compatibility

| Game | Tested version | Notes |
|------|----------------|-------|
| Forza Horizon 3 | Microsoft Store 1.0.125.x | Microsoft Store only; launch from GrayHorizon Settings or its desktop shortcut. SteamVR only (runs in Windows’ app sandbox). See [Forza Horizon 3](INSTALL.md#forza-horizon-3). |
| Forza Horizon 4 | Steam 1.478.564.0 | Steam only. Use [FH4 Save Converter](https://github.com/GrayHorizon-mod/FH4-Save-Converter) to move progress from the old Store/Game Pass version. |
| Forza Horizon 5 | Steam 1.688.109.0 / Store 3.688.109.0 and later | Steam and Game Pass / Microsoft Store |
| Forza Horizon 6 | Steam 6.461.691.0 / Store 3.461.691.0 and later | Steam and Game Pass / Microsoft Store |

Game updates can potentially break hooks; FH6 has been built to generally survive updates.

## Requirements

- A supported game version above (own the game; no game files are included).
- A PC VR headset with an OpenXR runtime (**SteamVR only** for FH3; see [SteamVR](TECHNICAL.md#steamvr)).
- NVIDIA RTX for DLSS. FSR and the mod's own TAA work on any GPU.

Online play is at your own risk because the mods hook camera and rendering.

## More

- [Full install (Steam & Game Pass)](INSTALL.md)
- [Game settings & config file options](SETTINGS.md)
- [HUD layouts, seat position, headset menu](HUD-AND-SEAT.md)
- [Performance notes & suggested settings](PERFORMANCE.md)
- [Technical details, SteamVR and known issues](TECHNICAL.md)
- [GrayHorizon on UnflatVR](https://unflatvr.com/game/pcvr/grayhorizon-grayhorizon-mod/)

## Reporting a problem

Open an [issue](https://github.com/GrayHorizon-mod/Forza-Horizon-VR/issues) or join the [Flat2VR Modding Discord](https://discord.com/invite/flat2vr) and visit the [GrayHorizon channel](https://discord.com/channels/747967102895390741/1561119008768663643).

1. **Test safe mode:** Toggle safe mode on GrayHorizon Settings' **Tools** page. If the issue disappears, re-enable extras one at a time to isolate it.
2. **Generate a support package:** In **GrayHorizon Settings → Tools**, click **Make a support package...** to save a single zip to your desktop containing your settings, the last four session logs, the performance summary, PC/VR runtime specs, and recent crash reports (with an option to include your latest headset screenshot). Your Windows username and PC name are scrubbed automatically, and nothing is uploaded. Create this right after the issue occurs and attach the zip to your issue.
3. **Describe what happened:** Note whether you were in the cockpit or a menu, whether it affected one eye or both, and which key or button you had just pressed.

## Source code

The source is in this repository: one folder per game (`FH3VR`, `FH4VR`, `FH5VR`, `FH6VR`) and `FHVRSettings` for GrayHorizon Settings. FH3 Data Out, included in the FH3 zip, has [its own repository](https://github.com/GrayHorizon-mod/Forza-Horizon-3-UDP-Data-Out). See [BUILDING.md](BUILDING.md) for how it fits together and how to build it, and [CONTRIBUTING.md](CONTRIBUTING.md) if you'd like to help. Bug reports and pull requests are welcome.

## License

GrayHorizon is free software under the [GNU General Public License v3.0](LICENSE). You are welcome to build on it, for other games too; a link back to this repository is appreciated. Releases before 1.7.1 were published under PolyForm Noncommercial 1.0.0.

**Linking exception.** As additional permission under section 7 of the GPL: if you modify this program, or any covered work, by linking or combining it with the NVIDIA DLSS SDK (NGX) or NVIDIA Streamline, or with the AMD FidelityFX SDK runtime libraries (or modified versions of those libraries), containing parts covered by the terms of their NVIDIA or AMD licenses, the licensors of this program grant you additional permission to convey the resulting work. Corresponding Source for a non-source form of such a combination shall not include the source code for the parts of those NVIDIA or AMD libraries used, as well as that of the covered work.

Third-party parts keep their own licenses: see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

