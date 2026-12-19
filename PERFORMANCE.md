# Performance

GrayHorizon renders left and right eyes as alternating game frames, so the game must run at **twice** your headset's refresh rate (for example, 144 FPS for a 72 Hz headset). In the performance tools, **Pairs per second** is the number that matters—it should match your headset's refresh rate.

---

## Reading the performance numbers

Both `GrayHorizon Settings.exe` (**Status** tab) and the in-headset menu (**System → Performance display**, or `F6`) display live performance metrics and tuning advice. The mod also writes a summary file (`gh3vr_stats.txt` / `gh4vr_stats.txt` / `gh5vr_stats.txt` / `gh6vr_stats.txt`) every 30 seconds of VR driving.

* **Mid-90% GPU load is the ceiling:** Because eyes alternate per frame, the GPU runs out of frame time well before hitting 100%.
* **Below full rate with GPU ≥ ~90% (GPU limited):** Lower **Size per eye**, drop **Render scale**, increase **Trim**, or lower heavy in-game graphics settings.
* **Below full rate with GPU < ~90% (CPU / engine limited):** Lowering resolution helps much less here. Reduce CPU-heavy settings like world car detail, reflections, or ray tracing instead.
* **City areas are heaviest:** Dense urban areas (especially Tokyo in FH6) are the most demanding spots in every game.

> [!IMPORTANT]
> **Keep Environment Geometry & Environment Texture high:** Keep these set to **Ultra** or **Extreme** if possible. Lowering them causes cones, barriers, and roadside objects to pop in late, which is much more distracting in VR than on a flat monitor—lower other settings first.

---

## Quick ways to gain performance

1. **Run Learning mode:** Let [Learning mode](SETTINGS.md#learning-mode) automatically find the optimal **Size per eye**, **Render scale**, and frame rate mode for your PC in ~10 minutes.
2. **Use DLSS or FSR:** Use **DLSS** (NVIDIA RTX) or **FSR** (any GPU) under **`F12` menu → Graphics**.
   * *Render scale vs. output size:* Try lowering **Render scale** (e.g., Quality ~67% or Balanced ~58%, or a custom value on the slider) first—it usually looks sharper than dropping **Size per eye**. However, upscalers spend fixed GPU time on the final output resolution, so once you hit a hard GPU bottleneck, lowering **Size per eye** saves more frame time.
3. **Increase picture trim:** In **`F12` menu → Graphics**, raise **Trim** top/bottom percentages until you just see the black edge when glancing up or down, then back off one step. Repeat for inner/outer edges. Trimming unseen peripheral pixels saves significant GPU work with zero visual loss.
4. **Enable foveated rendering:** Set **Foveated rendering** in **`F12` menu → Graphics** to reduce shading detail at the outer edges of your view.
5. **Switch to Half rate + Frame generation:** Enabling **Run at half frame rate** in **`F12` menu → Graphics** renders a fresh frame for each eye every other headset refresh—roughly doubling your GPU headroom—while built-in **Frame generation** (on by default) synthesizes the in-between frames from depth so motion stays fluid. See [Half rate and frame generation](TECHNICAL.md#half-rate-and-frame-generation).
6. **Watch heavy ReShade shaders:** Every enabled [ReShade](INSTALL.md#reshade-optional) effect runs on both eyes at full headset resolution. Lightweight sharpeners (`CAS`, `LumaSharpen`) cost almost nothing, while heavy shaders can noticeably lower FPS—re-run Learning mode if you add demanding effects.

---

## Recommended in-game graphics settings

When tuning Forza's built-in graphics menu for VR, keep ray tracing and lens effects off, keep environment detail high to avoid object pop-in, and scale reflections/shadows to match your GPU headroom:

### Forza Horizon 5 (Balanced VR baseline)
| Setting | Recommended |
|---------|-------------|
| **Anisotropic Filter** | High |
| **Shadow Quality** | Ultra |
| **Night Shadows** | On |
| **Environment Texture** | Ultra |
| **Environment Geometry** | Extreme |
| **SSAO** | High |
| **Reflection** | High |
| **World Car LOD** | Ultra |
| **Deformable Terrain** | Ultra |
| **SSR** | High |
| **Lens Effects** | Off |
| **Shader** | Ultra |
| **Particle Effects** | High |
| **Ray Tracing** | Off *(or High on top-tier GPUs)* |

### Forza Horizon 6 (Balanced VR baseline)
| Setting | Recommended |
|---------|-------------|
| **Car Level of Detail** | Ultra |
| **Environment Texture** | Extreme |
| **Environment Geometry** | Extreme |
| **Car Reflection** | Medium |
| **Screen Space Reflections** | Medium |
| **Raytraced Reflections** | Off |
| **Shadow** | Ultra |
| **Night Shadows** | Off |
| **Screen Space GI** | Medium |
| **Raytraced GI** | Off |
| **Shader** | High |
| **Deformable Terrain** | Medium |
| **Particle Effects** | Medium |
| **Volumetric Fog** | Medium |
| **Lens Effects** | Off |

> [!TIP]
> If you are on a mid-range GPU and still below target frame rate after running Learning mode, start by lowering **Shadow Quality**, **Screen Space Reflections**, **Volumetric Fog**, and **World Car LOD** one step while keeping **Environment Geometry** and **Environment Texture** as high as possible.

See [SETTINGS.md](SETTINGS.md) for advanced config options (such as `detail_fov` and `mip_bias`) and [TECHNICAL.md](TECHNICAL.md) for details on half rate, frame generation, and picture trim.
