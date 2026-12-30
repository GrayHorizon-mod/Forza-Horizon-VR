// The GrayHorizon version of this mod: the only place it is set. It goes into xinput1_3.dll's version resource
// (version.rc), where GrayHorizon Settings reads it to compare with the update list on GitHub, and into the log and
// the status window. Raise it for every release that changes this game's files (make_update.py checks it).
#pragma once
#define GH_VERSION_MAJOR 1
#define GH_VERSION_MINOR 7
#define GH_VERSION_PATCH 1
#define GH_VERSION "1.7.1"   // 1.1: the in-headset menu; 1.1.1: stable camera car pick, menu button leak; 1.2: learning mode, FSR in FH5 / FH6, new Settings; 1.2.1: FH3, car by name, no Data Out (test builds were 1.2.0); 1.3.0: VR runtime per game, warp with plain views, canted Full, near_clip, FH4 water, FH6 reflections off, FH5/FH6 early start; 1.4.0: OpenXR Toolkit support (default on), side-by-side shots, Hide HUD, warp without an upscaler, game video settings, FH3 started from Settings + Data Out, FH6 SSR back; 1.5.0: depth_clamp, exposure per car, side trim, half rate + frame generation, wait/end thread, FH3 flares, ReShade (hidden); 1.6.0: chase view in VR, other cars measured from depth, FH3/FH4 exposure strobe fix, device checks (#27); 1.6.1 (FH5 only): the address resolver in charge on every exe, as in FH6 (Game Pass update 3.688.317.0, 2026-12-02); 1.7.0: feature release (see the release notes)
