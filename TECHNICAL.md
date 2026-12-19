# Technical details

This page covers the deeper options and how GrayHorizon works under the hood. Most people never need to touch these.

---

## Half rate and frame generation

* **Half rate (`half_rate=1`):** The game renders each eye every other headset frame, giving you roughly twice the GPU headroom. Use this when your PC cannot hold your headset's full refresh rate.
* **Frame generation (`frame_gen=1`, enabled by default at half rate):** GrayHorizon reprojects the last rendered image forward using scene depth so motion remains close to full rate on any graphics card. Name tags and world markers are shifted along with the cars they belong to. Thin objects (such as power lines) and certain lighting effects may flicker slightly; turning Frame generation off repeats each eye's last frame instead, which causes judder.

You can toggle both **Run at half frame rate** and **Frame generation** (shown when half rate is enabled) live inside the **`F12` menu → Graphics**.

---

## Picture trim

Picture trim crops unseen peripheral pixels at the edges of your view so the GPU does not waste time shading areas blocked by your headset's lenses:

1. Start at `0` (or follow the first-time **Welcome & setup guide** in the headset) and raise the top/bottom percentages until you can just see the black edge when glancing up or down, then back off one step.
2. Repeat for **Inner** (nose side) and **Outer** (temple side) percentages (`trim_inner` / `trim_outer` in the `.ini`) until you just see the black edge at the sides, then back off one step.
   * *Example:* On a Pimax Crystal Super, values around `25–26` top / `20–29` bottom and `15` inner / `20` outer work well in testing.

Adjust trims live under **`F12` menu → Graphics → Trim** (press **Apply** to commit changes). The **Render** readout on the **Status** tab of `GrayHorizon Settings.exe` shows the final active pixel dimensions after trims.

---

## SteamVR

GrayHorizon supports SteamVR as an OpenXR runtime and automatically handles two runtime-specific differences:

* **Picture format:** SteamVR accepts only the sRGB variant of the game's swapchain format. GrayHorizon selects it automatically when the plain format is unavailable; the rendered pixels are identical.
* **Plain views:** Because GrayHorizon renders each eye turned outward (canted mode) and SteamVR does not natively display canted views correctly (causing inner-edge stretching and stereo misalignment), GrayHorizon redraws each finished frame into SteamVR's expected projection before submitting it. Rendering, upscaling, and HUD layers remain untouched so canted mode and picture trim retain their GPU savings, with trimmed rows filled in black.
  * *Performance impact:* Frame rates remain nearly identical, with roughly 4–6% extra GPU load and a very slight softening from the redraw pass. Your session log reports whether this is active (`xr: plain views ON` or `off`).

### Runtime & SteamVR tips
* **Choosing your runtime:** If your headset has a native OpenXR runtime (such as Pimax OpenXR), use that for lowest overhead. Use SteamVR when it is the only runtime available for your headset. Select the runtime per game in **`GrayHorizon Settings.exe` → Options → VR runtime** without changing your Windows system default. (**FH3 always uses SteamVR**).
* **Resolution scaling:** Set SteamVR's global resolution slider to **100%** before comparing sizes or frame rates. If SteamVR drops to half refresh rate (Motion Smoothing), the game is missing frame time—lower **Size per eye** or **Render scale** in the **`F12` menu → Graphics**.
* **Meta Quest Link:** Running a Meta Quest over Meta Link on Meta's OpenXR runtime also requires plain views because Meta Link does not allow the application to specify custom canted fields of view (which otherwise causes severe double vision). GrayHorizon detects this automatically (`fovMutable 0`) and enables plain views. Virtual Desktop allows custom fields of view and does not need plain views.

---

## Forza Horizon 3

FH3 is a Microsoft Store app running inside Windows' UWP app sandbox (an AppContainer), which introduces three specific constraints:

* **Custom launcher (`GrayHorizon FH3.exe`):** Store apps cannot normally load unsigned DLLs from their install folder or write to it. `GrayHorizon FH3.exe` launches the game via Windows' package debug mechanism (using the technique demonstrated by `uwpinject`, credited in `THIRD_PARTY_NOTICES`), grants FH3 read permission strictly to the mod folder, injects the mod, and clears the debug state right after startup.
* **SteamVR only:** The UWP sandbox cannot communicate with most third-party OpenXR services, whereas SteamVR's runtime interface works inside the sandbox.
* **Files in `LocalState`:** Settings, logs, and HUD layouts live in FH3's sandboxed data directory (see [Forza Horizon 3](INSTALL.md#forza-horizon-3)).

---

## Known issues

* **Object & shadow draw distance:** Shadows and high-detail textures still stream in at the game's native distances, just as on a monitor.
* **Interior model cutouts on older cars:** Some older vehicle models omit rear bodywork (such as rear doors) that would never be visible from the fixed monitor camera; turning your head around in VR can reveal those gaps.
* **Game updates:** A Forza patch may leave the mod inactive until updated for that build; the game still launches normally on your monitor in the meantime.
* **FH3 Microsoft Store DLSS restriction:** NVIDIA's driver blocks DLSS initialization inside the UWP sandbox (`0xbad00002` in the log). Use **FSR** or **TAA** instead.
* **FH3 on Intel Arc:** `GrayHorizon FH3.exe` does not load `FH3ArcFix` yet.

---

## How it works

* **Injection:** In FH4, FH5, and FH6, `xinput1_3.dll` (renamed to `xinput1_4.dll` on Game Pass) acts as an XInput proxy DLL, forwarding all controller calls to the real Windows system DLL while loading GrayHorizon. In FH3, `GrayHorizon FH3.exe` loads `GFSDK_Aftermath_Lib_UWP.x64.dll` into the sandboxed process.
* **Non-destructive hooking:** On startup, GrayHorizon hooks the game's camera objects by assigning private copies of their virtual method tables (vtables)—the game's executable code and read-only data are never patched.
* **OpenXR rendering:** GrayHorizon hooks DXGI `Present` and runs an OpenXR session directly on the game's own D3D12 device, submitting each eye's rendered frame straight to your headset.

