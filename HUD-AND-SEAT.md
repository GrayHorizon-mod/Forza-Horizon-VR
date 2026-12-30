# HUD layouts & seat position

## HUD elements

GrayHorizon splits the game's flat HUD into individual floating panels in the cockpit (minimap, speedometer, FH6 radar, race info / lap times, pop-ups, etc.):

- **Individual toggles:** Turning an element off removes it from both the cockpit and the main view.
- **Quick speedometer toggle:** Use the **Speedometer** row in the menu (or the panels hotkey) to hide or show the speedometer for your current session.
- **Disable floating panels:** Set `hud_panels=3` in the `.ini` to turn the panel system off completely and leave the game's standard flat HUD.
- **Default look:** A fresh install starts with the speedometer enabled and no background behind any panel. Customize backgrounds and opacity in **Adjust HUD**.

---

## First-time HUD calibration

Default HUD capture areas are pre-aligned for standard HUD Safe Frame settings (**FH3:** H 7 / V 20 · **FH4:** H 8 / V 37 · **FH5 & FH6:** H 5 / V 9). Because headset lenses and field-of-view shapes vary, you may need a quick calibration if a gauge is clipped or panels overlap:

1. Press `F12` (or your bound menu button) and select **Adjust HUD**.
2. Use **Element** (Left/Right) to select the panel that needs fixing (for example, a speedometer missing its outer edge).
3. Select **Capture area** → **Move it**, then use the arrow keys / D-pad to frame the gauge cleanly.
4. Exit the menu. Capture areas are saved globally and apply to all cars.

---

## Arranging the HUD

Press `F12` (or your bound button) to open the menu, highlight **Adjust HUD** on the left sidebar, and press `Enter` or `Right`.

<img src="media/menu-adjust-hud.png" alt="Adjust HUD menu showing categories on the left (Cockpit, Adjust HUD, View, Graphics, System) and controls on the right (Element, On / off, Move it, Distance, Size, Opacity, Background, Capture area, Save as the default for all cars)" width="520">

| Row | Action |
|-----|--------|
| **Element** | Left / Right to choose a HUD panel (e.g., `map`, `speedo`, `radar`, `race info`) |
| **On / off** | Toggle the selected panel on or off |
| **Move it** | Press Enter, then use Arrows / D-pad to move in 1 cm steps (Enter or Back when done) |
| **Distance** | `< nearer / farther >` |
| **Size** | `< smaller / larger >` |
| **Opacity** | 0–100% transparency *(always-on panels only)* |
| **Background** | Add a black backdrop behind the panel from 0–100% *(always-on panels only)* |
| **Capture area** | Open submenu to move or resize the on-screen region captured for this panel |
| **Save as the default for all cars** | Overwrite the global default layout with your current layout |

- **Saving & repeating:** Pressing **Back** saves the layout for the current car (shown at the top left under the version badge) and returns to the category list. Hold any direction to repeat.
- **Always-on panels:** Opacity and Background apply only to persistent elements (map, speedometer, drive mode box, and FH6 radar).
- **Direct keyboard shortcuts (while Adjust HUD is open):**
  - `Tab` / `Ctrl+Tab`: Next element / Toggle on or off
  - `Arrows` (`Shift` = 1 mm) / `PgUp` & `PgDn`: Move panel / Farther & nearer
  - `+` / `-` and `Ctrl` + `+` / `-`: Size / Opacity
  - `Ctrl+PgUp` / `Ctrl+PgDn`: Background opacity
  - `Alt+Arrows` (`Shift` = 10 px) / `Ctrl+Arrows`: Move / Resize capture area

---

## Per-car HUD layouts

Because cockpit dash heights vary (for example, a tall truck vs. a low sports car), GrayHorizon tracks layouts per vehicle automatically:

- **Automatic detection:** The mod identifies vehicles by their internal game name (such as `aud_rs4_06`)—no manual profile setup needed.
- **Per-car overrides:** The first time you edit a HUD layout inside a car, that car receives its own copy of the default layout and auto-saves changes when you exit the menu.
- **Updating defaults:** **Save as the default for all cars** updates the baseline layout for future cars without overwriting vehicles that already have custom layouts. Capture areas are always saved globally.

### Config files & resetting
Layout files live alongside your `.ini` (in the game folder on Steam, `Documents\GrayHorizon\FH5` or `FH6` on Game Pass, or `LocalState` on FH3):
- `gh3vr_panels.ini` / `gh4vr_panels.ini` / `gh5vr_panels.ini` / `gh6vr_panels.ini` — global default layout and capture areas
- `gh3vr_car_hud.ini` / `gh4vr_car_hud.ini` / `gh5vr_car_hud.ini` / `gh6vr_car_hud.ini` — per-car layout sections (e.g., `[aud_rs4_06]`)

To revert the current car to the default layout, use **System → Reset this car's HUD layout** in the headset menu (or delete its `[car_name]` section from `gh*vr_car_hud.ini`). To restore the mod's original built-in layout, use **Reset to defaults** in `GrayHorizon Settings.exe` (**Options** tab) with **HUD layouts** checked.

---

## Seat position

- **Adjusting:** Use the seat rows in **Cockpit** (`Seat forward / back`, `Seat up / down`) or the seat hotkeys (`Ctrl+Up` / `Ctrl+Down` and `Ctrl+PgUp` / `Ctrl+PgDn`) to shift your eye point in 1 cm steps (hold to repeat).
- **Per-car saving:** Positions save automatically per car under `[seats]` in your `.ini`. Unedited cars use the default position (13 cm forward of the game's native cockpit camera). Use **System → Reset seat position** in the headset menu (or delete the car's line under `[seats]`) to reset it.

---

## Chase view

When using 3D chase cameras, hold the **right mouse button** and drag left or right to orbit the camera around the car.

---

## In-headset menu summary

Press `F12` (or your bound button) to open the menu in the lower portion of your view so the windshield stays in sight. The top-left badge displays your GrayHorizon version and the active car's internal ID (for example, `Car: vw_corrado_95`).

Use **Up / Down** to select a category on the left sidebar, **Enter or Right** to open its settings, and **Back** to return or close:

<img src="media/menu.png" alt="In-headset menu showing Cockpit, Adjust HUD, View, Graphics, and System categories" width="520">

### Cockpit
- **Recenter:** Selected by default when the menu opens—press Enter to recenter and close.
- **Seat forward / back & Seat up / down:** Adjust eye position in 1 cm steps (displayed in cm, saved per car).
- **Speedometer:** Toggle the speedometer panel on or off.  This is saved for the car you are currently driving.
- **Hide HUD:** Temporarily hide every HUD element until toggled back on (also bindable to a hotkey in Settings via `hide_hud`).
- **Exposure (saved per car):** Darken or brighten the picture in quarter-stop steps (`-3` to `+3`) saved per vehicle under `[car_exposure]` in the `.ini` *(shows `no car yet` until the game reports a vehicle)*.
- **Take a 3D screenshot (`F3`):** Saves a JPEG of your VR view, without the HUD, to `Pictures\GrayHorizon` (or `LocalState\Screenshots` on FH3). Captures both eyes side by side when **Screenshots of both eyes** is enabled in Settings, or captures the flat screen when taken inside a menu.

### Adjust HUD
Toggle, position, scale, and calibrate individual floating HUD panels and capture areas (see [Arranging the HUD](#arranging-the-hud)).

### View
- **View 3D screenshots:** Browse your saved 3D screenshots directly inside the headset.
- **Stable camera:** Removes cockpit head-bob and G-force lean (ideal for motion rigs).
- **Flat view & Flat screen size:** Toggle a virtual flat view of the whole game screen and adjust its apparent size (`-5` to `+5`).
- **Menu size:** Adjust the size of the in-headset GrayHorizon menu (`-5` to `+5`).
- **Exposure (global):** Adjust overall brightness across all cars in quarter-stop steps (`-3` to `+3`).

### Graphics
- **Size per eye, Upscaler, Scale preset & Render scale:** Adjust target per-eye resolution, choose your upscaler (**DLSS**, **FSR**, or built-in **TAA**) along with **DLSS preset** / anti-aliasing options, **Scale preset** (e.g., Quality), custom **Render scale** slider, and **Sharpness**.
- **Trim:** Adjust per-eye picture trim percentages (`Top / Bottom / Inner / Outer`), then press **Apply** to commit resolution/trim changes.
- **Foveated rendering:** Choose foveated rendering level (e.g., `quality`).
- **Run at half frame rate & Frame generation:** Toggle half-rate mode and enable built-in frame generation (available at half rate only).

### System
- **Displays:** Toggle the on-screen **Frame rate readout** or **Performance display**.
- **Setup:** Launch **Learning mode** anytime after changing trims or graphics settings, re-open the **Welcome & setup guide**, or **Restore settings from before the update**.
- **Reset:** **Reset seat position**, **Reset exposure (global + this car)**, or **Reset this car's HUD layout**.

### Default menu bindings

| Default | Setting name | Action |
|---------|--------------|--------|
| `F12` | `menu` | Open / close menu |
| `Up` / `Down`, D-pad | `menu_up` / `menu_down` | Select row |
| `Left` / `Right`, D-pad | `menu_left` / `menu_right` | Change value |
| `Enter`, `A` | `menu_enter` | Confirm / select |
| `Esc`, `B` | `menu_back` | Back / close |

*`XInput` bindings (such as `XInput:HatUp` or `XInput:B1`) work with any Xbox-compatible controller.*

**Input passthrough:** Only the **Open / close** button is permanently blocked from reaching the game. All other mapped keys, gamepad buttons, and wheel controls pass through to the game normally when the menu is closed, and are blocked from the game while the menu is open. *(Note: FH4 natively reads only a wheel's first 32 buttons, though higher button numbers still work as GrayHorizon hotkeys).*

---

## Using the menu on a wheel or a controller

You can control the entire VR menu without taking your hands off your wheel or controller:

1. Open `GrayHorizon Settings.exe` and go to the **Menu** tab.
2. On the **Open / close** row, click **`+ Add`** and press your chosen rim/controller button. *(Pick an unused button, as the game will never receive this input).*
3. On **Up**, click **`+ Add`** and press Up on your wheel's D-pad, then repeat for **Down**, **Left**, and **Right** (you will see pill chips appear alongside the keyboard arrows, such as `FANATEC:Hat ↑`).
4. Repeat for **Enter** and **Back** using your wheel's confirm and back buttons (they pass through to the game normally when the menu is closed, and are blocked from the game while the menu is open).
5. Changes are saved automatically and apply the next time you launch the game.

> [!TIP]
> **Editing or removing bindings:** Click an existing binding chip to rebind it, or click the **`X`** on any chip to remove it while keeping your other keyboard or controller bindings intact.

