// FH3 address map for the GrayHorizon port - Microsoft.OpusPG 1.0.125.3 (forza_x64_release_final.exe, SizeOfImage
// 0x7398A00). Found 2026-10-28 from a memory image of the running game (FH3VR/images, tools/rttimap.py,
// slotnames.py, smallslots.py): RTTI locators are only readable in memory, not in the exe on disk.
// Each entry names its FH4 1.478.564.0 counterpart (FH4VR/dll/camhook.cpp). "match" = same code shape seen in
// both images; "named" = the slot builds the CParams command of that name; "probable" = needs a check in the game.
#pragma once
#include <cstddef>
#include <cstdint>

namespace fh3 {

// --- render camera: TRefCountedObjectThreadSafe<CPresentationCameraDeferred> --------------------------------------
// two vtables: +0x0 (4 slots) and +0x10 (65 slots, the camera interface). FH4's slots sit 0x8 higher up to
// SetCameraInCockpit and 0x18 higher after it - the same order, a few methods fewer.
constexpr uintptr_t RVA_DEFERRED_VTABLE = 0x54CAA58;        // the +0x10 one (FH4 0x5B7D358)
constexpr size_t SLOT_INIT_PERSP = 0x060 / 8;               // named InitPerspectiveCamera          (FH4 0x068)
constexpr size_t SLOT_SET_FOV = 0x078 / 8;                  // named SetFOV                         (FH4 0x080)
constexpr size_t SLOT_SET_ASPECT = 0x090 / 8;               // named SetAspectRatio                 (FH4 0x098)
constexpr size_t SLOT_SET_IN_COCKPIT = 0x0E0 / 8;           // named SetCameraInCockpit             (FH4 0x0E8)
constexpr size_t SLOT_SET_VIEW = 0x150 / 8;                 // named SetViewTransform               (FH4 0x168)
constexpr size_t SLOT_SET_POS_LO = 0x158 / 8;               // named SetPositionLowPrecision        (FH4 0x170)
constexpr size_t SLOT_SET_POS_HI = 0x160 / 8;               // named SetPositionHighPrecision       (FH4 0x178)
constexpr size_t SLOT_SET_PROJ_T = 0x168 / 8;               // named SetProjectionTransform         (FH4 0x180)
constexpr size_t SLOT_SET_REVDEPTH_PROJ = 0x170 / 8;        // named SetReverseDepthProjectionTransform (FH4 0x188)
constexpr size_t SLOT_SET_ZCLIP = 0x1B0 / 8;                // named SetZClip                       (FH4 0x1C8)
constexpr uintptr_t RVA_EXPECT_INIT_PERSP = 0x243CCC0, RVA_EXPECT_SET_FOV = 0x245A0C0,
                    RVA_EXPECT_ASPECT = 0x2457AA0, RVA_EXPECT_IN_COCKPIT = 0x24582A0,
                    RVA_EXPECT_SET_VIEW = 0x2460AE0, RVA_EXPECT_POS_LO = 0x245CD20,
                    RVA_EXPECT_POS_HI = 0x245CC90, RVA_EXPECT_SET_PROJ_T = 0x245D470,
                    RVA_EXPECT_REVDEPTH = 0x245DD30, RVA_EXPECT_SET_ZCLIP = 0x2461300;

// --- gameplay camera: Camera::ForzaMultiCam (cull frustum source) ------------------------------------------------
constexpr uintptr_t RVA_MULTICAM_VTABLE = 0x511F108;        // 99 slots                             (FH4 0x5306AA0)
constexpr uintptr_t RVA_MULTICAM_VTABLE2 = 0x511F428;       // second base at +0x1A0 (FH4: at +0x250) (FH4 0x5306DF8)
constexpr size_t MC_FWD = 0x260, MC_UP = 0x270, MC_VIEW = 0x280, MC_FOV = 0x2C0;   // FH4 0x310/0x320/0x330/0x370
// MC_FWD / MC_UP: probable (same spacing below the view as FH4; slot 0x58 returns +0x260)
constexpr size_t MC_SLOT_GET_VIEW = 0x50 / 8;               // match: copies the 4x4 at +0x280      (FH4 0x60)
constexpr size_t MC_SLOT_GET_FOV = 0x78 / 8;                // match: return +0x2C0                 (FH4 0x98)
constexpr uintptr_t RVA_EXPECT_MC_GET_VIEW = 0x1D5EC60, RVA_EXPECT_MC_GET_FOV = 0x1D5DFC0;
// (the handoff's read-only snapshots: view +0x280 and projection +0x3A0 follow the look direction / camera mode)

// --- the view's scene camera block: SplitView ---------------------------------------------------------------------
constexpr uintptr_t RVA_SPLITVIEW_VTABLE = 0x5119898;       // 17 slots                             (FH4 0x52F88F0)
constexpr size_t SV_SLOT_SCENECAM = 0x70 / 8;               // match, instruction for instruction   (FH4 0x78)
constexpr uintptr_t RVA_EXPECT_SV_SCENECAM = 0x1D39180;     // copies [[this+0x100]+0x250] to out+0x90 (FH4 +0x160/+0x300)
constexpr uintptr_t RVA_FLARE_FOV_CALL = 0x1DE2324;        // slot 15's block fill: call [rax+0x78] (FOV getter) -> out+0x40, read by the lens flare

// --- car transform: TRefCountedObjectThreadSafeWithDeletionInfo<CCarPresentationDeferred> -------------------------
constexpr uintptr_t RVA_CARPRES_VT1 = 0x54CA490, RVA_CARPRES_VT2 = 0x54CA4A8;   // +0 / +0x10 (FH4 0x5B7CD58 / 0x5B7CD68)
constexpr size_t CAR_XFORM = 0x30;                          // probable: FH4's offset, not yet checked in FH3

// --- HUD: UIRenderer ----------------------------------------------------------------------------------------------
constexpr uintptr_t RVA_UIRENDERER_VTABLE = 0x5543980;      // 74 slots                             (FH4 0x5C7ED70)
constexpr size_t UI_SLOT_SET_PERSP = 0x60 / 8;              // probable: builds a projection via a helper and stores it
constexpr uintptr_t RVA_EXPECT_UI_SET_PERSP = 0x2897960;    // at +0x470 and +0x500 (FH4 builds it inline)

// --- weather particles: FXParticleManager ---------------------------------------------------------------------------
constexpr uintptr_t RVA_FXPM_VTABLE = 0x54BEBF0;            // 1 slot - how FH4 uses its FXPM vtable still to compare

// --- game paused: byte [[[exe+RVA_PAUSE_GLOBAL]+PAUSE_OBJ]+PAUSE_FLAG] ----------------------------------------------
// RuleSystem::GamePaused (vtable 0x52A9CD0) slot 0x20 = FH4's 0x2966250 instruction for instruction; its helper reads
// +0x50 where FH4's reads +0x98. Watched live 2026-10-28: 0 driving, 1 in the pause menu, map and photo mode.
constexpr uintptr_t RVA_PAUSE_GLOBAL = 0x5CB5BF0;           // (FH4 0x7F85460)
constexpr size_t PAUSE_OBJ = 0x50, PAUSE_FLAG = 0x28;       // (FH4 0x98 / 0x28)

// --- the UI scene on screen -----------------------------------------------------------------------------------------
// FH4 keeps the crash-report annotation UI_SCENE as text ("Hud", "PauseMenuTiled", "MapScene", ...). FH3's is a
// RetailCrashReportProviderHEX32 in .data (vtable ptr at 0x54D25D8, key "UI_SCENE" std::string at 0x54D25E0): the
// scene is a NUMBER, the dword at 0x54D2600. Watched live 2026-10-28 (scenewatch3.py) against the pause flag:
constexpr uintptr_t RVA_UI_SCENE_KEY = 0x54D25E0;           // "UI_SCENE" - check it before trusting the value
constexpr uintptr_t RVA_UI_SCENE_VALUE = 0x54D2600;
constexpr uint32_t SCENE_HUD = 0x79;                        // driving (the only scene GrayHorizon shows in 3D)
constexpr uint32_t SCENE_PAUSE_MENU = 0xBB;
constexpr uint32_t SCENE_MAP = 0xB8;                        // probable: opened straight from driving
constexpr uint32_t SCENE_PHOTO_MODE = 0xC0;                 // entered through the pause menu
constexpr uint32_t SCENE_PHOTO_VISTA = 0x9;                 // photo mode in the showroom: from Forzavista (0xA) and back (a player's log, 2026-12-20)
// (the ids are most likely an enum of this build; other builds may number them differently)

// --- still to find --------------------------------------------------------------------------------------------------
// The FH4-only extras: TAA/DLSS hook points live in dxhook.cpp and use D3D12 vtables, not exe addresses.

}  // namespace fh3
