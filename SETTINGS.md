# Game settings & config file options

## GrayHorizon Settings app

`GrayHorizon Settings.exe` is included in every zip. It shows your saved settings and live performance while the game runs, lets you configure controls and options without editing `.ini` files by hand, installs/updates the mod, and launches the game.

> [!NOTE]
> **Graphics, resolution & frame rate settings:** Picture size, upscaler (DLSS/FSR/TAA), render scale, trims, foveated rendering, and half-rate frame generation are adjusted live inside the headset via the **`F12` menu → Graphics** (and saved per headset).

### Tabs overview

* **Status:** When the game is closed, displays your active headset profile, saved per-eye resolution, render scale, Learning mode status, upscaler, frame rate mode, foveated rendering, and picture trims, plus a button to **Open the performance summary**. While the game is running, switches to a live frame rate, GPU, and CPU graph with tuning advice underneath.
* **Options:**
  * **VR runtime & Language:** Select your OpenXR runtime (system default or a specific installed runtime; FH3 always uses SteamVR) and choose the UI language (`Automatic (Windows language)` by default).
  * **Enable GrayHorizon:** Turn off to play normally on your monitor (no VR, hotkeys, or status window) without uninstalling.
  * **VR enabled on startup (`auto_start`):** When off, VR activates only when you press `F8`.
  * **Open this window when the game starts (`console`):** Automatically opens Settings when launching the game.
  * **Allow OpenXR Toolkit (`openxr_toolkit`):** Enables OpenXR Toolkit integration when installed (disabled by default).
  * **Look for updates on GitHub:** Checks GitHub Releases when Settings opens.
  * **ReShade effects in VR & Set up ReShade...:** Downloads, verifies, and configures ReShade for VR in one click (see [ReShade](INSTALL.md#reshade-optional)).
  * **Reset to defaults... & Restore a backup...:** Close the game first, tick the categories you want to reset (**Settings and hotkeys**, **HUD layouts**, **Seat positions**, or **Learned picture size**), and click **Reset to defaults...**. Your existing files are backed up automatically and can be restored anytime via **Restore a backup...**.
* **Menu:** Bind keyboard keys, gamepad buttons, or wheel controls for navigating the [in-headset menu](HUD-AND-SEAT.md#using-the-menu-on-a-wheel-or-a-controller).
* **Hotkeys:** Bind keyboard shortcuts or wheel/button-box buttons for VR actions (see [Hotkeys](#hotkeys)).
* **Drone:** Enable **Use wheel to control drone, Forzavista, and photo mode** so your pedals move forward/back, your wheel steers rotation, and mapped buttons control camera elevation, look, hiding the UI, resetting cosmetic damage, and Turbo/Stabilize/Quickshot. Buttons mapped here override other tabs while those modes are active.
* **Gamepad:** Map wheel or button-box inputs to an **emulated Xbox 360 controller** (`A`, `B`, `X`, `Y`, `LB`, `RB`, `LT`, `RT`, `View`, `Menu`, `LS`, `RS`) so you can navigate game menus and map screens from your rig. Bindings on the **Menu** or **Drone** tabs automatically take priority while those modes are active.
* **Data Out (FH3 only):** Enable **Start FH3 Data Out with the game**, set up to three `address:port` UDP telemetry destinations (such as `127.0.0.1:8888` for SimHub), set packet rate (`60` Hz default), and toggle **OpenXR-MotionCompensation** feeding, live window readout, or 1 ms precise packet timing (saved in `FH3DataOut.ini`; see [FH3 Data Out](INSTALL.md#forza-horizon-3)).
* **Tools:**
  * **Files & Folders:** One-click buttons to open your `.ini` settings file, session log, performance summary, settings/logs folder, game install folder, or screenshots folder.
  * **Safe mode:** Disables custom shaders and extra hooks to troubleshoot crashes.
  * **Troubleshooting buttons:** **Copy the live status**, **Save a picture of this window**, or **Make a support package...** (creates a single anonymized zip on your desktop with your settings, last 4 logs, performance summary, PC/VR specs, and recent crash info for GitHub bug reports).

Changes saved in `GrayHorizon Settings.exe` apply the next time the game starts.

---
## Updating

You do not need to uninstall or re-extract a new zip manually when a new release comes out:

1. Open **GrayHorizon Settings.exe**.
2. If an update is available, an **Update** button appears directly over the current version number.
3. Click the button to download and apply the update in place—your saved HUD layouts, per-car seat positions, and settings are preserved.

---

## Learning mode

**Experimental.** GrayHorizon automatically finds the best picture size, render scale, and frame rate mode for your PC in roughly 10 minutes of driving, keeping GPU load just below its limit so your headset hits consistent frame times.

1. **First-time welcome wizard:** The first time you put on a new headset (or swap lens modules), welcome pages in the headset walk you through **picture trims**, **upscaler** selection, and **foveated rendering**, with the final page starting Learning mode.
2. **Drive somewhere busy:** Drive in a demanding area with plenty of buildings and traffic (about 10 minutes total, no game restarts required):
   * **FH5 & FH6:** Resolution adjusts live while you drive.
   * **FH3 & FH4:** The headset prompts you to pause the game briefly between each size step.
   * *Note: Image sharpness or frame rate may temporarily dip while different sizes are measured.*
3. **Choose Smooth or Sharp:** When finished, pause the game to view the summary page and pick **Smooth** (full frame rate) or **Sharp** (half frame rate + frame generation). You can fine-tune the result anytime under **`F12` menu → Graphics**.

### Good to know
* **Pick your upscaler first:** Learning mode tests within your chosen upscaler (**DLSS** on NVIDIA RTX, **FSR** on any GPU, or built-in **TAA**).
* **In-game graphics settings:** Learning mode does not alter Forza's own graphics settings. If the result isn't as sharp or smooth as you want, adjust your in-game graphics quality and re-run Learning mode.
* **Re-running or stopping:** Restart Learning mode anytime from **`F12` menu → System → Learning mode** (or reset **Learned picture size** under **Options → Reset to defaults...**).

---

## Hotkeys

Hotkeys work while the game window has focus. In `GrayHorizon Settings.exe` (**Hotkeys** tab), click **`+ Add`** (or an existing binding chip) and press any key combination (with `Ctrl`, `Shift`, or `Alt`) or a wheel/gamepad button. Click **`X`** on a chip to remove it.

Inputs bound on the **Hotkeys** tab are blocked from reaching the game to prevent accidental in-game actions.

| Default | Setting name | Action |
|---------|--------------|--------|
| `F12` | `menu` | Open / close in-headset menu *(configured on the **Menu** tab)* |
| `F8` | `vr_toggle` | VR on / off |
| `Ctrl+Space` | `recenter` | Recenter view |
| `Ctrl+Up` / `Ctrl+Down` | `seat_forward` / `seat_back` | Seat forward / back 1 cm |
| `Ctrl+PgUp` / `Ctrl+PgDn` | `seat_up` / `seat_down` | Seat up / down 1 cm |
| `F11` | `panels` | HUD: speedometer on / off (for current session) |
| *(none)* | `hide_hud` | HUD: hide all / show again |
| `F5` | `fps` | Frame rate readout in the headset |
| `F6` | `performance` | Performance display in the headset |
| `F9` | `console` | Status window show / hide |
| `F3` | `screenshot` | Take a 3D screenshot (`Pictures\GrayHorizon`, or `LocalState\Screenshots` on FH3) |
| `F4` | `frame_capture` | Capture diagnostics (writes frame dump files for bug reports) |

### Wheel, joystick & button-box buttons
* Any hotkey, menu action, drone control, or emulated gamepad button can be bound to a wheel rim, joystick, or button box.
* Multiple keys and buttons can be bound to the same action (for example, keeping both `Ctrl+↑` and a rim button on **Seat forward 1 cm**).
* Seat adjustment buttons repeat continuously while held.
* Controllers plugged in after the game starts are detected within 10 seconds.
* FH4 natively reads only a wheel's first 32 buttons, though higher button numbers still work in GrayHorizon bindings.

---

## Advanced config file options (`.ini`)

Most users never need to edit the `.ini` file directly, as common settings are available in `GrayHorizon Settings.exe` or the `F12` headset menu. For advanced tweaking:

| Key | Meaning |
|-----|---------|
| `detail_fov` | `auto`, a number, or `0`. Controls how far the game draws detailed models. |
| `mip_bias` | `auto`, `off`, or a number. With DLSS or FSR, sharpens textures to match render scale. Try `off` if textures shimmer. |
| `plain_views` | `auto` (default) = enabled for SteamVR and Meta Link (`fovMutable 0` runtimes; see [SteamVR](TECHNICAL.md#steamvr)). `1` = always, `0` = never. |
| `srgb_swapchain` | `auto` or `1` = pass gamma-encoded frames as OpenXR expects. `0` = game's native format. Try switching if the headset picture looks washed out or too dark. |
| `hud_panels` | `0` (default) = floating HUD elements in the cockpit. `3` = disable panel system and keep the game's flat HUD. |
| `hud_layer` | With an upscaler: `1` renders the HUD in its own layer at full headset resolution so gauges and text stay crisp. |
| `ui_scene` | FH4: `1` (default) = 3D only while driving; menus that keep the cockpit camera active behind them (car selection, blueprints, map) display on the virtual flat screen. `0` = cockpit camera alone decides. |
| `flat_zoom` | Virtual flat screen size (`-5` to `5`, ~10% per step; `0` = 3 m wide). Also in **`F12` menu → View → Flat screen size**. |
| `half_rate` | `1` = render each eye every other headset frame for extra GPU headroom. `0` (default) = full rate. Also in **`F12` menu → Graphics**. |
| `frame_gen` | With `half_rate=1`: `1` (default) = built-in frame generation creates in-between frames; `0` = repeats last frame. Also in **`F12` menu → Graphics**. |
| `trim_inner` / `trim_outer` | Canted rendering trim percentages (`0` to `40`) for nose/temple edges, saved per headset under `[headset_...]`. Also in **`F12` menu → Graphics**. |
| `cine_fullheight` | FH4, FH5 and FH6: `1` (default) = no black bars at the top and bottom of the picture in cinematic scenes and the FH5 garage. `0` = keep the game's bars. |
| `wide_screen` | FH3 only: `1` = render at a widescreen (16:9) resolution, so the game lays out its menus and HUD as on a monitor. Your field of view in the headset stays the same, and so does the total number of pixels: the picture is sharper across and softer up and down. `0` (default) = the headset's own shape. Applies the next time the game starts. |
| `wait_thread` | `1` (default) = waits for the next headset frame slot on a dedicated thread one frame ahead to avoid dropped frames. `0` = wait on the game's render thread. |
| `reshade` / `reshade_dll` | `1` = enable ReShade in VR; `reshade_dll` overrides the default DLL path (`C:\ProgramData\ReShade\ReShade64.dll` for manual installs). |
| `reshade_monitor` | `0` (default) = turn off ReShade on the desktop monitor while VR is active and the `Home` overlay is closed (saves GPU performance). `1` = keep monitor effects on always. |
| `reshade_vr_menu` | `1` (default) = while the ReShade overlay is open in VR, show it (the monitor's picture, mouse pointer included) on a panel in the headset. `0` = overlay on the monitor only. |
| `reshade_vr_crop` | How much of the monitor's picture that panel shows, from the left. `auto` (default) = up to the edge of ReShade's window, found in the picture so it follows a resize (ReShade's saved layout, or the left half, if it can't be found). A number = that percent of the width, e.g. `100` = all of it. |
| `reshade_builtin_sync` | `0` (default) = GrayHorizon syncs monitor overlay changes to the headset. `1` = use ReShade's built-in *Effect Runtime Sync* add-on instead. |
| `reshade_depth` | `0` (default) = disable ReShade's *Generic Depth* add-on for better FPS in VR. `1` = re-enable depth buffer access. |

