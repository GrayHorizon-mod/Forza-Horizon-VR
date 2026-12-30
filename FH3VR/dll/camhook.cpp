// Camera hooks for FH4 v1.478.564.0.
//
// Hooks CPresentationCameraDeferred's virtual setters by giving each live object a
// private copy of its vtable (heap write only; game code and .rdata are untouched).
// In VR the game's cull frustum is widened to the headset view (see "cull camera" below);
// F9/F10 toggle that, F11 toggles per-eye frustums, F12 the stable cockpit camera.
#include <windows.h>
#include <tlhelp32.h>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "winmm.lib")
#include <mmsystem.h>
#include <share.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
void FxSizeFixStart();   // particle size-test fix (end of file)
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
// FH3: the CoreWindow's key events (RegisterAcceleratorKeys). ghjoy.inc's headers come here too, outside the
// anonymous namespace: it includes them inside it, which only works while no WinRT header has come before
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#include <intrin.h>
#include <psapi.h>
#include <roapi.h>
#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.ui.core.h>
#include <CoreWindow.h>   // ICoreWindowInterop (ReShade: the window handle it registered)
#pragma comment(lib, "runtimeobject.lib")

#include "xrshared.h"
#include "ghlang.h"   // translations: the headset menu and the toasts (2026-11-26)
#include "fh3map.h"   // FH3 1.0.125.3 addresses (FH4 values in the comments there)

bool InstallDxHooks();       // dxhook.cpp: dummies + device / command-list hooks
void DxEnableDred();         // dxhook.cpp: FH3 - D3D12 breadcrumbs, before the game makes its device
void DxSkyEarly();           // dxhook.cpp: the PSO hooks before the game's device (exposure pass)
bool DxDepthClamp();         // dxhook.cpp (ghdepthclamp.inc): graphics PSOs made without depth clip
void DxLoadReport(const char* scene);   // dxhook.cpp: PSOs made so far and the time in them (load timing, 2026-12-03)
void DxDredReport(const char* why);   // dxhook.cpp: what DRED saw (device removed) into the log
void DxRemoveDeviceTest();   // dxhook.cpp: crash_test=4
bool InstallDxHooksLate();   // dxhook.cpp: Present / ResizeBuffers / ExecuteCommandLists
void XrOnResize();           // xrhook.cpp: the game resized its swapchain (VR may auto-start)
void XrSetBootTarget(UINT w, UINT h);   // xrhook.cpp: the resolution auto-start waits for
void ReportDx();
void DxMarkUi(float aspect, float fovDeg);   // dxhook.cpp (frame capture)
bool TaaEnabled();                          // dxhook.cpp (temporal AA)
void TaaSet(bool on, float feedback);
void DlssSetSigns(float jit, float mv);
void DlssSetPreset(int preset, bool bench);
void TaaSetSharpness(float v);
void TaaSetNear(float v);
void TaaSetNearDist(float m);
float TaaSharpness();
void UpSetSharpness(float v);
float UpSharpness();
bool g_ssaoOn;   // the game's SSAO setting as this run starts (off already if per_eye=1 switched it off)
const char* TaaStatusText();
ULONGLONG LastPresentMs();
long long TotalPresents();

namespace {
void GhCpuSampleIn(int what);   // ghcpu.inc, included further down

// --- this build's map: FH3 1.0.125.3, from fh3map.h (FH3VR/PORT-NOTES.md) ----------------
constexpr DWORD kStableDelayMs = 3000;                     // a new car lock drives the camera after this (HookBody_SetView)
using fh3::RVA_DEFERRED_VTABLE;                            // TRefCountedObjectThreadSafe<CPresentationCameraDeferred>, +0x10
using fh3::SLOT_SET_IN_COCKPIT; using fh3::SLOT_SET_VIEW; using fh3::SLOT_SET_REVDEPTH_PROJ;
using fh3::RVA_EXPECT_IN_COCKPIT; using fh3::RVA_EXPECT_SET_VIEW; using fh3::RVA_EXPECT_REVDEPTH;
constexpr uintptr_t RVA_TEXT_END = 0x363D000;              // FH3's first .text (the second one, at 0x6407000, is the protection's)

uintptr_t g_base;
FILE* g_log;
std::mutex g_mx;

#include "ghlog.inc"   // LogV: events always, status every 30 s, detail with log_detail=1 (2026-12-16)

void Log(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    LogV(fmt, ap);
    va_end(ap);
}

using SetMatrixFn = void(__fastcall*)(void* self, const float* m);
using SetCockpitFn = void(__fastcall*)(void* self, uintptr_t arg);
using SetFloatFn = void(__fastcall*)(void* self, float v);
using SetPtrFn = void(__fastcall*)(void* self, const void* p);

SetMatrixFn o_SetView, o_SetProj;
SetCockpitFn o_SetInCockpit;
SetFloatFn o_SetFOV;
SetPtrFn o_SetPosHi, o_SetPosLo;

using fh3::SLOT_SET_FOV; using fh3::SLOT_SET_POS_LO; using fh3::SLOT_SET_POS_HI;
constexpr uintptr_t RVA_EXPECT_FOV = fh3::RVA_EXPECT_SET_FOV;
using fh3::RVA_EXPECT_POS_LO; using fh3::RVA_EXPECT_POS_HI;

// --- live tests, toggled by hotkeys (main camera, cockpit view only) ----------------
volatile bool g_testAfr, g_testPosOnly;
constexpr bool g_testFov = false, g_testOffset = false;   // retired (F9/F10 reassigned)
void QueueEyeTag(void* self, const EyeRender& e);
void* volatile g_mainCam;            // the object that receives SetCameraInCockpit
volatile float g_gameFovDeg;         // the FOV the game itself wants for the view (degrees): the gameplay camera's, before our wide one
DWORD g_gameTid;                     // thread that runs the main camera's SetView
volatile bool g_flatView;            // Ctrl+Shift+F10 (see the keyboard hook)
volatile bool g_inCockpit;
volatile bool g_inChase;     // the game's chase camera, in 3D with chase_view=3d: its own pose, no stable camera
bool g_chase3D;              // gh3vr.ini chase_view=3d (port of FH6, 2026-11-24)
float g_chaseFloor = 0.03f;  // gh3vr.ini chase_floor_margin: car box bottom above the measured road, chase view (m)
bool g_chaseApron = true;    // gh3vr.ini chase_shadow_apron: the warp moves the road round the car with it
volatile bool g_noWheelView;                // the driver view with no wheel or body (flat screen)
bool g_noWheel3D;                           // gh3vr.ini no_wheel_view=3d: that view stays in 3D
float g_eyeShift;                     // metres along camera right, decided per SetViewTransform
float g_right[3];                     // camera right axis in world, from the last view matrix
uint32_t g_afrFrame;
double g_rawHi[4];                    // last SetPositionHighPrecision payload, as 4 doubles
float g_frameRot[9];                  // the rotation this frame is rendered with (set with the view; other cars)
float g_rawLo[4];                     // last SetPositionLowPrecision payload
float g_lastView[16];                 // last main-camera view matrix (unmodified)
volatile float g_near = 0.1f, g_far = 50000.f;   // main camera z clip (SetZClip)
volatile float g_nearClip = 0.f;     // gh3vr.ini near_clip: default the game's own with depth_clamp, else 1 cm (HookBody_SetZClip)

bool Active(void* self) { return self == g_mainCam && ((g_inCockpit && !g_noWheelView) || g_inChase); }

// Feedback tones. Windows' Beep() can stick to the audio device that was the default when
// the game started (switching soundbar -> earbuds lost them), so play a short generated sine
// through the waveform API instead, which follows the current default device. Synchronous,
// like Beep(); only ever called from the hotkey thread.
void ToneNow(DWORD freq, DWORD ms)
{
    constexpr DWORD rate = 44100;
    DWORD n = rate * ms / 1000;
    if (!n || freq < 20) return;
    std::vector<uint8_t> wav(44 + n * 2);
    auto put32 = [&](size_t o, uint32_t v) { memcpy(&wav[o], &v, 4); };
    auto put16 = [&](size_t o, uint16_t v) { memcpy(&wav[o], &v, 2); };
    memcpy(&wav[0], "RIFF", 4); put32(4, uint32_t(36 + n * 2)); memcpy(&wav[8], "WAVEfmt ", 8);
    put32(16, 16); put16(20, 1); put16(22, 1); put32(24, rate); put32(28, rate * 2); put16(32, 2); put16(34, 16);
    memcpy(&wav[36], "data", 4); put32(40, n * 2);
    DWORD fade = rate / 200;                  // 5 ms in/out, no clicks
    for (DWORD i = 0; i < n; i++) {
        float env = 1.f;
        if (i < fade) env = float(i) / fade;
        else if (n - i < fade) env = float(n - i) / fade;
        int16_t v = int16_t(9000.f * env * sinf(6.2831853f * float(freq) * float(i) / float(rate)));
        put16(44 + size_t(i) * 2, uint16_t(v));
    }
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_SYNC | SND_NODEFAULT);
}

// The tones play on a thread of their own. Played where they were asked for (the hotkey thread, SND_SYNC), a held
// step key queued its steps behind its tones, and they kept coming long after the key was let go (FH3, 2026-10-28):
// now the hotkey thread never waits, and at most a few tones wait their turn (a two-tone signal still plays whole;
// beyond that they are dropped).
struct ToneReq { DWORD freq, ms; };
ToneReq g_toneQ[4];
volatile LONG g_toneHead, g_toneTail;
HANDLE g_toneEv;
DWORD WINAPI ToneThread(LPVOID)
{
    for (;;) {
        WaitForSingleObject(g_toneEv, INFINITE);
        while (g_toneTail != g_toneHead) {
            ToneReq r = g_toneQ[g_toneTail % 4];
            InterlockedIncrement(&g_toneTail);
            ToneNow(r.freq, r.ms);
        }
    }
}
void Tone(DWORD freq, DWORD ms)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID, PVOID*) -> BOOL {
        g_toneEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        CloseHandle(CreateThread(nullptr, 0, ToneThread, nullptr, 0, nullptr));
        return TRUE;
    }, nullptr, nullptr);
    if (g_toneHead - g_toneTail >= 3) return;   // a backlog: this one is dropped
    g_toneQ[g_toneHead % 4] = {freq, ms};
    InterlockedIncrement(&g_toneHead);
    SetEvent(g_toneEv);
}

// Game paused (map, pause menu, photo mode...): the same flag RuleSystem::GamePaused reads
// (exe+0x2966250: byte [[[exe+0x7F85460]+0x98]+0x28]); telemetry output stops on it too.
// The map keeps SetCameraInCockpit(1), so without this it rendered stereo with head
// tracking instead of the flat screen the menus get. Found 2026-09-23.
using fh3::RVA_PAUSE_GLOBAL; using fh3::PAUSE_OBJ; using fh3::PAUSE_FLAG;   // FH3: +0x50 where FH4 had +0x98
// --- the game's UI scene ---------------------------------------------------------------------------
// FH4 keeps a crash-report annotation "UI_SCENE" in its static data, like FH5 / FH6: the key as a std::string
// (8 characters, 8 zero bytes, size 8, capacity 15), the value string 0x28 after it. The value names the UI scene
// on screen: "Hud" while driving, "PauseMenuTiled", "MapScene", "CarSelectCareerGarage", ... (read live
// 2026-10-08). 3D only in "Hud": the game leaves the cockpit camera on behind some menus.
// FH3: the annotation is a RetailCrashReportProviderHEX32 at a fixed place in .data - its value is a NUMBER
// (fh3map.h RVA_UI_SCENE_VALUE, watched live 2026-10-28). ReadUiScene gives the known numbers FH4's names, so the
// logic below works as it is, and any other one as "Scene_0x<id>" (a menu; the log collects them).
uintptr_t g_uiSceneKey;        // address of the key's characters (0 = not found)
bool g_uiSceneOn = false;      // gh3vr.ini ui_scene (FH3: off by default - its scene ids differ from one session to the
                               // next (0x79 driving once, 0x70 / 0x9B / 0x102 the next run, 2026-10-28), so only the
                               // cockpit camera and the pause flag decide; scene changes are still logged)

bool SceneRead(const void* p, void* out, size_t n)
{
    __try {
        memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void FindUiScene()
{
    char key[9] = {};
    bool ok = SceneRead(reinterpret_cast<void*>(g_base + fh3::RVA_UI_SCENE_KEY), key, 8) && !strcmp(key, "UI_SCENE");
    g_uiSceneKey = ok ? g_base + fh3::RVA_UI_SCENE_KEY : 0;
    static int tries;
    if (g_uiSceneKey || tries++ == 0 || tries == 12)
        Log("UI scene annotation: %s%llx%s", g_uiSceneKey ? "exe+0x" : "not at exe+0x", (unsigned long long)fh3::RVA_UI_SCENE_KEY,
            g_uiSceneKey ? " (3D only in the driving scene, id 0x79)" : " - the cockpit camera alone decides");
}

// The game's current UI scene as text (FH4's names for the ids known so far). False if the annotation isn't there.
bool ReadUiScene(char* out, size_t cap)
{
    uint32_t id;
    if (!g_uiSceneKey || cap < 16 || !SceneRead(reinterpret_cast<void*>(g_base + fh3::RVA_UI_SCENE_VALUE), &id, sizeof(id))) return false;
    const char* name = id == fh3::SCENE_HUD ? "Hud" : id == fh3::SCENE_PAUSE_MENU ? "PauseMenuTiled"
                     : id == fh3::SCENE_MAP ? "MapScene" : id == fh3::SCENE_PHOTO_MODE ? "PhotoMode"
                     : id == fh3::SCENE_PHOTO_VISTA ? "PhotoModeVista" : nullptr;
    if (name) strcpy_s(out, cap, name);
    else sprintf_s(out, cap, "Scene_0x%X", id);
    return true;
}

// Is the UI scene one that belongs on the flat screen? Everything but the driving HUD - except a short
// "EmptyScene" straight after "Hud": the game passes through it for about a second now and then while driving
// (0.94 s at 19:40:37 and 19:46:31 on 2026-10-10, mid-race) and comes back to "Hud". 3D holds for kSceneHoldMs;
// a real menu moves on to its own scene (the pause menu after 0.25 - 0.5 s) or stays empty longer.
// While the cockpit camera is still the active one, such an "EmptyScene" stays 3D for as long as it lasts: some
// event jumps hide the HUD and take control for 2.7 s with the cockpit view running (FH6 12:38:39 and FH4 14:59:54,
// 2026-10-18/19 - the 1.5 s hold sent it to the flat screen). Menus and cinematic shots switch the camera away from
// the cockpit (SetCameraInCockpit 0).
// false when the scene cannot be read (sc is then "").
constexpr ULONGLONG kSceneHoldMs = 1500;
// Drone mode (2026-12-06, from FH5 - GrayHorizon: "it works amazingly well"): the game's drone camera in the headset like the
// chase view - the game's own camera pose with the head on top; the car stays parked. FH5 / FH6 name it CamCopter, its
// UI scene 'CopterHud'; FH3's names are not seen yet, so anything with "Copter" or "Drone" in it counts.
// gh3vr.ini drone_view=flat keeps it on the flat screen.
bool g_drone3D = true;
bool DroneName(const char* n) { return n && (strstr(n, "Copter") || strstr(n, "Drone") || strstr(n, "copter") || strstr(n, "drone")); }
// Cinematic view (2026-12-06, from FH4 - GrayHorizon: the beauty spot fly-by): the game's cinematic camera in the headset like
// the chase view, on the screens without a menu. Off by default: gh3vr.ini cinematic_view=3d turns it on. FH3's camera
// name is not seen yet: anything with "Cinematic" in it counts. g_cineCam: that camera is the active one.
bool g_cine3D;
volatile bool g_cineCam;
// Hood / bumper views (from FH4, 2026-12-08/09): CCamHood / CCamBumper* in the headset as the chase view (hood_view=3d),
// with the cockpit's stable camera - the eye pinned to the car at its filtered place in it.
bool g_hood3D;              // hood_view=3d
volatile bool g_hoodCam;    // that camera is the active one (ChaseCamActive)
volatile int g_hoodKind;    // 1 hood, 2 bumper (no car in view)
volatile bool g_followCam;  // the active camera is a CCamFollow* (the chase view proper): the stable camera there too
volatile bool g_stableSnap; // the camera changed: the stable camera takes its new place in the car at once
volatile bool g_vistaCam;   // Forzavista behind a 3D menu (ChaseCamActive): plain world motion (DxSetOutsideCam 3)
// FH3's scenes are numbers that change from one session to the next (Scene_0x67 ...), so FH4's 'EmptyScene' is learnt:
// the unnamed scene the game goes to straight from driving ('Hud' -> it; the pause menu, map and photo mode have names).
// GrayHorizon's log 2026-12-06: 'Hud' -> 'Scene_0x67', then CinematicGameCamera for 15 s, then back to 'Hud'. The menus that
// also run the cinematic camera behind them (the opening screens, the festival) are other scenes and stay flat.
char g_cineSceneName[24];          // the learnt scene ("" = not seen yet)
char g_cineCand[24];               // the scene entered straight from driving: learnt once the cinematic camera runs in it
volatile bool g_cineClsActive;     // a cinematic camera is the active one (ChaseCamActive)
volatile bool g_cineSceneOn;       // that scene is on screen now
// The scene before the one on screen, as the fastest reader saw it (2026-12-11): the worker reads every 200 ms and
// missed a 50 ms 'Scene_0x67' between 'Hud' and the menu 'Scene_0x21' - the menu was learnt as the screen without
// one, and showed the driving HUD. A small thread reads the scene every 5 ms (SceneWatchThread) and notes each change.
SRWLOCK g_scLock = SRWLOCK_INIT;
char g_scNow[64], g_scFrom[64];
void UiSceneNote(const char* sc)
{
    AcquireSRWLockExclusive(&g_scLock);
    if (strcmp(sc, g_scNow)) strcpy_s(g_scFrom, g_scNow), strcpy_s(g_scNow, sc);
    ReleaseSRWLockExclusive(&g_scLock);
}
bool ReadUiScene(char* out, size_t cap);
DWORD WINAPI SceneWatchThread(void*)
{
    for (;;) {
        char sc[64];
        if (ReadUiScene(sc, sizeof(sc))) UiSceneNote(sc);
        Sleep(5);
    }
}
bool UiSceneFromHud(const char* sc)   // sc entered straight from driving?
{
    AcquireSRWLockShared(&g_scLock);
    bool r = !strcmp(g_scNow, sc) && !strcmp(g_scFrom, "Hud");
    ReleaseSRWLockShared(&g_scLock);
    return r;
}
bool CineName(const char* n) { return n && strstr(n, "Cinematic") != nullptr; }
bool UiSceneIsMenu(char* sc, size_t cap)
{
    static volatile ULONGLONG emptySince;   // when "EmptyScene" followed "Hud"; 0 = not in such a gap
    static volatile bool wasHud;
    if (!ReadUiScene(sc, cap)) {
        if (cap) sc[0] = 0;
        return false;
    }
    if (g_drone3D && DroneName(sc)) return false;   // drone mode: 3D (g_drone3D)
    if (g_cine3D && g_cineCam && g_cineSceneOn) return false;   // cinematic view: 3D (the learnt scene, above)
    if (g_cine3D && g_cineCam && (!strcmp(sc, "EmptyScene") || !strcmp(sc, "EmptySceneWithContinue"))) return false;   // cinematic view: 3D
    if (!strcmp(sc, "Hud")) {
        static LONG nHeld;
        ULONGLONG since = emptySince;
        if (since && InterlockedIncrement(&nHeld) <= 20)
            Log("ui scene: 'EmptyScene' for %llu ms between two 'Hud' - 3D kept", GetTickCount64() - since);
        wasHud = true;
        emptySince = 0;
        return false;
    }
    if (!strcmp(sc, "EmptyScene")) {
        ULONGLONG now = GetTickCount64();
        if (wasHud) {
            wasHud = false;
            emptySince = now;
        }
        ULONGLONG since = emptySince;
        if (since && (now - since < kSceneHoldMs || g_inCockpit)) return false;
        emptySince = 0;
        return true;
    }
    wasHud = false;
    emptySince = 0;
    return true;
}

// A menu is on screen (the UI scene is known and is not the driving one).
bool GamePaused();
// live size (FH3, 2026-12-04): "in a menu, where a resize is safe" - the scene where it is read, else the pause flag
bool LiveInMenu();
bool UiSceneMenu()
{
    if (!g_uiSceneOn) return false;
    char sc[64];
    return UiSceneIsMenu(sc, sizeof(sc));
}

// FH3: its videos (the one between worlds, intros) play through Bink - BinkNextFrame for each frame (Hook_BinkNext).
// With ui_scene off (its scene ids change between sessions) nothing else told them apart: the cockpit camera kept
// running behind some, and the video was shown in VR (2026-10-28). A full-screen one (1280x720 or more) that showed a
// frame within the last 300 ms = a video on screen: flat.
volatile ULONGLONG g_binkMs;
bool BinkVideoNow() { return g_binkMs && GetTickCount64() - g_binkMs < 300; }

// A video is playing: FH4's video scenes have "FMV" in their names ("FMVLoading", "InitialDriveSeasonTransitionFMV").
// (xrhook's flat screen asks: UiSceneVideo, outside the namespace)
bool UiSceneVideoNow()
{
    char sc[64];
    return BinkVideoNow() || (g_uiSceneOn && ReadUiScene(sc, sizeof(sc)) && strstr(sc, "FMV") != nullptr);
}

// Always VR, 3D menus (port of FH4, 2026-12-09, GrayHorizon: "port the 3d menus to the rest of the games along with the 3d
// forzavista"): menus with the 3D world behind them stay 3D - the game's camera behind the menu with the head on top (as
// the chase view), the menu on a screen of its own (the HUD layer as a quad, menu_scale).
// FH3's scene ids change between sessions (ui_scene is off by default), so "a menu is up" is what FH3 has always gone by
// - the game paused - or a UI camera (UICam*, Forzavista) as the active one; with ui_scene=1 the scene as in FH4. Flat:
// the map and photo mode (when their ids read right), Bink videos, and everything while a resolution change runs
// (g_prBusy: the game is resized only on the flat screen).
bool g_menu3D;
float g_menuScale = 1.f;      // menu_scale: a 3D menu screen's size, x the flat screen's
volatile bool g_menuQuadNow;  // a menu in 3D: on its own screen
bool g_menuFullRate = false;  // menu_full_rate (default 0 since 2026-12-20: full rate at the half-rate size maxed the GPU in the
                              // menus, 97-98%, the old FH3 tearing, once the upscaler ran there). 1: 3D menus at full rate when
                              // half rate is on - the menus only since
                              // 2026-12-11 (GrayHorizon: full rate in drone / Forzavista overloaded the GPU, parts of frames missing
                              // or in the wrong eye; "try forcing full rate again on the menu only"): not the drone, not a UI
                              // camera (Forzavista, garage / car views). 0: the rate in use everywhere
volatile LONG g_uiMenu3DFit;
volatile bool g_menuIn3D;     // a menu is up and shown in 3D (UiSceneFlat, the last answer)
volatile bool g_resizeFlat;   // a resolution change is under way (PausedResizeThread): menus on the flat screen meanwhile
volatile bool g_menuCam;      // the active camera is a UI camera (UICam* / Forzavista; ChaseCamActive)
volatile bool g_cineMenu;     // the cinematic camera behind a menu (not the learnt fly-by scene): the main menu / festival
                              // screens (GrayHorizon 2026-12-09: flat in the menu - neither paused nor a UI camera)
volatile bool g_droneCam;     // the drone camera is the active one (ChaseCamActive): its HUD on the menu screen
volatile bool g_wpDroneCam;   // the same, whatever drone_view says (the wheel pad's drone mode)
extern bool g_wpOn;           // (ghwheelpad3.inc)
volatile bool g_overlayNow;   // a driving overlay (telemetry ...) is up: on the menu screen, the world as when driving
volatile bool g_hudSeen;      // the driving scene has read as 'Hud' this session (its id is the known one)
// Driving overlays (GrayHorizon 2026-12-09: "FH4-6 now display telemetry ... could we do that for FH3"): FH3's scene ids are
// numbers, but 'Hud' (0x79) read right every session of the day - so once it has been seen, another scene while the
// driving camera runs is an overlay (telemetry, prompts) and goes on the menu screen. Not the learnt fly-by scene; a new
// one only after 1.5 s (the short gaps between two 'Hud' are scenes too), then known for the session.
bool DrivingOverlay(const char* sc)
{
    static char cur[24], known[8][24];
    static int nKnown;
    static ULONGLONG since;
    if (!g_hudSeen || strncmp(sc, "Scene_0x", 8) || !strcmp(sc, g_cineSceneName) || !(g_inCockpit || g_inChase) ||
        g_menuCam || g_cineMenu || GamePaused()) {
        cur[0] = 0;
        return false;
    }
    ULONGLONG now = GetTickCount64();
    if (strcmp(sc, cur)) strcpy_s(cur, sc), since = now;
    for (int i = 0; i < nKnown; i++)
        if (!strcmp(known[i], sc)) return true;
    if (now - since < 1500) return false;
    if (nKnown < 8) strcpy_s(known[nKnown++], sc);
    Log("always VR: '%s' while driving is an overlay (telemetry ...) - on the menu screen from now on", sc);
    return true;
}
extern volatile LONG g_prBusy;
bool Menu3DUp(char* sc, size_t cap)   // a menu is up and may be shown in 3D
{
    sc[0] = 0;
    if (!g_menu3D || g_prBusy || BinkVideoNow()) return false;
    bool overlay = false;
    bool menu = g_uiSceneOn ? UiSceneIsMenu(sc, cap)
                            : (ReadUiScene(sc, cap), GamePaused() || g_menuCam || g_cineMenu || (overlay = DrivingOverlay(sc)));
    g_overlayNow = overlay;
    if (!menu || (g_uiSceneOn && !sc[0])) return false;
    // the driving scene read by its id ('Hud', when this session's id is the known one): not a menu, paused or not (GrayHorizon's
    // log 2026-12-09: paused for 6 s in 'Hud' - the driving HUD went onto the menu screen)
    if (!strcmp(sc, "Hud")) return false;
    return !(strstr(sc, "PhotoMode") || !strcmp(sc, "MapScene"));
}
// true: this frame belongs on the flat screen because of a menu / pause (the old rule, unless the menu is shown in 3D)
bool UiSceneFlat()
{
    char sc[64] = {};
    // (not during a resolution change, GrayHorizon 2026-12-10: the headset images are rebuilt - the pause on the flat screen)
    bool ok = Menu3DUp(sc, sizeof(sc)) && !g_resizeFlat;
    if (ok != g_menuIn3D) {
        static int n;
        if (n++ < 200) Log("always VR: %s ('%s'%s) %s", g_uiSceneOn ? "menu" : g_menuCam ? "UI camera" : g_cineMenu ? "cinematic menu"
                           : g_overlayNow ? "driving overlay" : "paused", sc,
                           g_uiSceneOn ? "" : ", scene not used", ok ? "in 3D (menu_view)" : "back to the flat screen rules");
    }
    g_menuIn3D = ok;
    // drone mode (as FH4, GrayHorizon 2026-12-09: "when it's in forzavista and drone mode too like the rest of them"): its HUD on
    // the menu's screen too, the HUD elements off
    bool drone = g_menu3D && g_drone3D && g_droneCam && !ok;
    g_menuQuadNow = ok || drone;
    // cinematic view (FH4 user 2026-12-16: the map and speedo backgrounds stayed in the fly-by): the HUD elements stay on,
    // without their backgrounds (as FH4, GrayHorizon 2026-12-29; 1.7.0 switched the elements off there)
    bool cine = g_cine3D && g_cineCam && (!strcmp(sc, "EmptyScene") || !strcmp(sc, "EmptySceneWithContinue") || (g_cineSceneOn && g_cineCam));
    XrSetScenePanelsOff(g_menuQuadNow);
    XrSetSceneNoBacking(cine);
    XrSetMenuQuad(g_menuQuadNow, g_menuScale);
    // 3D menu / drone: full rate (menu_full_rate) - not a driving overlay: the car moves on (FH6's popup mid-drive: a rate
    // switch there doubled the eyes)
    XrRequestFullPace(g_menuFullRate && ok && !g_overlayNow && !g_vistaCam);   // (menus only: drone / Forzavista keep the rate)
    XrSetPerfMenu((ok && !g_overlayNow) || drone);   // learning mode / perf: not driving (a driving overlay is)
    if (ok) return false;
    // still paused for a moment after the menu closes, the driving scene already up (GrayHorizon 2026-12-09: a flash of the flat
    // screen on every resume): with 3D menus, paused in 'Hud' stays 3D
    char hs[64];
    bool known = ReadUiScene(hs, sizeof(hs));
    // photo mode: always flat - the game blends several frames into its picture, and with the eyes taking turns that mixed
    // the two eyes into one (a player's showroom photo, 2026-12-20)
    if (known && strstr(hs, "PhotoMode")) return true;
    bool hud = g_menu3D && known && !strcmp(hs, "Hud");
    return (GamePaused() && !hud) || UiSceneMenu();
}

bool GamePaused()
{
    __try {
        auto g = *reinterpret_cast<uint8_t**>(g_base + RVA_PAUSE_GLOBAL);
        if (!g) return false;
        auto o = *reinterpret_cast<uint8_t**>(g + PAUSE_OBJ);
        return o && o[PAUSE_FLAG] != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// --- head pose -> FH4 camera ------------------------------------------------------------
EyeRender g_frameEye{-1};              // what the current main-camera frame renders for
float g_eyeDelta[3];                   // world-space eye offset for the position setters
float g_baseRot[9];                    // afr_warp: this frame's view rotation before the head pose
// Where the eye offset goes: 0 both, 1 High only, 2 Low only (F7 cycles). The world is
// placed from PositionHighPrecision; Low-only moved nothing positional (seat offset and body
// lean had no effect). Both is 1:1 in the HMD once recentering exists (verified 2026-09-23).
volatile int g_posMode = 0;
// mark_fix (default on, 2026-11-11, as in FH5 / FH6): tyre marks and the racing line are drawn displaced by (the position
// handed to the game - the game's own camera position), so with the eye handed on they followed the head. On: SetPosHi
// hands on the game's OWN double position and the render camera is moved to the eye on the render thread
// (QueueMarkMove): its double position and the view's translation. GrayHorizon, FH4 + FH3: "fixed perfectly".
volatile bool g_markFix = true;
float g_sentView[16];   // the view last handed to the game (game thread)
void QueueMarkMove(void* self, const double* raw, const double* eye);
bool MarkMoveReady(void* self);   // the render command queue is known and the camera has its render camera
using SetAspectFn = void(__fastcall*)(void* self, float aspect);
SetAspectFn o_SetAspect;
using fh3::SLOT_SET_ASPECT; using fh3::RVA_EXPECT_ASPECT;

// View `m` is world->eye, row vectors, D3D left-handed (x right, y up, z forward):
// rows 0-2 of the 3x3 are A = C^T, where C's rows are the camera's right/up/forward in
// world. The OpenXR pose is right-handed (-z forward); mirroring z converts it:
// position (x, y, -z), quaternion (-x, -y, z, w).
// With M the column-vector rotation of the head in camera space: new A' = A * M,
// eye world position = c0 + p_cam * C. Translation keeps the original eye (c0) because
// only the mirrors read it - they stay mono and unrotated in position.
void ApplyHeadPose(const float* m, const EyeRender& e, float* out, float* delta)
{
    float A[3][3], C[3][3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) A[r][c] = m[r * 4 + c];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) C[r][c] = A[c][r];

    float x = -e.qx, y = -e.qy, z = e.qz, w = e.qw;
    float M[3][3] = {
        {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
        {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
        {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)},
    };
    float An[3][3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) An[r][c] = A[r][0] * M[0][c] + A[r][1] * M[1][c] + A[r][2] * M[2][c];

    // original eye position c0 = -t * A^T
    float c0[3];
    for (int j = 0; j < 3; j++) c0[j] = -(m[12] * A[j][0] + m[13] * A[j][1] + m[14] * A[j][2]);

    float p[3] = {e.px, e.py, -e.pz};
    for (int j = 0; j < 3; j++) delta[j] = p[0] * C[0][j] + p[1] * C[1][j] + p[2] * C[2][j];

    memcpy(out, m, 16 * sizeof(float));
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) out[r * 4 + c] = An[r][c];
    for (int c = 0; c < 3; c++) out[12 + c] = -(c0[0] * An[0][c] + c0[1] * An[1][c] + c0[2] * An[2][c]);
}

// --- cull camera ----------------------------------------------------------------------
// FH4 culls with its gameplay camera, not the presentation camera we steer: the renderer's
// frustum planes (Presentation11::BaseRenderer) come from Camera::ForzaMultiCam's output
// block (car-forward view, cockpit vFOV 59 deg) and the SETTINGS resolution aspect. In VR
// that cuts off everything the head turns towards. Found 2026-09-23 by scanning for
// frustum planes; a write test on the block's FOV widened the planes.
// View: each VR frame we overwrite the block's view (+0x330, read through slot 0x60) with the
// head-rotated one; that reaches the cull frustum (F10).
// FOV: the game rewrites +0x370 every frame after our SetView and before culling reads it
// through the getter at vtable slot 0x98 (`return this->fov`), so a plain write loses the
// race (measured: planes stayed 59 deg). Instead the object gets a private vtable copy whose
// slot 0x98 returns the headset FOV while VR is rendering the cockpit (F9).
using fh3::RVA_MULTICAM_VTABLE;                           // Camera::ForzaMultiCam
using fh3::RVA_MULTICAM_VTABLE2;                          // its second base, at +MC_BASE2 (FH3 0x1A0, FH4 0x250)
constexpr size_t MC_BASE2 = 0x1A0;
using fh3::MC_FWD; using fh3::MC_UP; using fh3::MC_VIEW; using fh3::MC_FOV;
using fh3::MC_SLOT_GET_VIEW; using fh3::MC_SLOT_GET_FOV; using fh3::RVA_EXPECT_MC_GET_VIEW; using fh3::RVA_EXPECT_MC_GET_FOV;
constexpr float kCullFovPad = 1.10f;                      // tan margin on the headset FOV (1.05 still
                                                          // dropped objects at the top edge, 2026-10-01)
uintptr_t* volatile g_multiCam;
volatile bool g_cullFov = true, g_cullView = true;        // F9 / F10
volatile LONG g_cullWrites, g_fovGets, g_fovOverrides, g_mcRehooks;
volatile float g_wideFov;                                  // radians; 0 = not in VR cockpit
constexpr float kCullMarginRad = 3.f * 0.01745329f;        // 3 deg more, past the pad above (see WidenCullCamera)
volatile float g_sceneTanV;                                // the eye picture's own vertical half-FOV (tan), for the scene camera block
volatile float g_sceneFovOut, g_sceneAspectOut;            // what the block last carried (report)
std::vector<uintptr_t> g_mcVtcopy;                         // [COL][slot0]...
uintptr_t* g_mcNewvt;

using GetFovFn = float(__fastcall*)(void* self);
GetFovFn o_McGetFov;

// Sun flare (FIX 2026-11-13): FH3 drew a second sun star on the line through the picture centre. SplitView slot 15
// (exe+0x1d39140, the twin of the scene camera block below) fills a camera block whose FOV (radians, +0x40) comes from
// this getter at exe+0x1de2327, and the lens flare places itself with it: with our wide cull FOV its star sat at
// (eye / wide) x the sun's offset. That one caller gets the eye picture's own vertical FOV, which puts the star on the
// sun (GrayHorizon's shots 11-13: wide = two stars, game's 52 deg = star twice as far out, eye FOV = on the sun).
// Nothing else reads that block's FOV for culling - the other five callers keep the wide FOV.
uintptr_t g_flareFovRet;    // exe+0x1de2327 once its bytes are checked, else 0 (flare left as it was)
volatile LONG g_flareFovs, g_flareTries;
void FlareArm()   // the getter call in SplitView slot 15's block fill: "call [rax+0x78]; movss [rbx+0x40], xmm0"
{
    static const uint8_t kFlareCall[] = {0xFF, 0x50, 0x78, 0xF3, 0x0F, 0x11, 0x43, 0x40};
    const uint8_t* c = reinterpret_cast<const uint8_t*>(g_base + fh3::RVA_FLARE_FOV_CALL);
    __try {
        if (memcmp(c, kFlareCall, sizeof(kFlareCall)) == 0) g_flareFovRet = uintptr_t(c) + 3;
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    if (g_flareFovRet || ++g_flareTries == 1 || g_flareTries == 12)
        Log("sun flare fix: %s (exe+0x%llx)", g_flareFovRet ? "armed" : "code differs, left alone",
            (unsigned long long)fh3::RVA_FLARE_FOV_CALL);
}

__declspec(noinline) float __fastcall HookBody_McGetFov(void* self, void* ra)
{
    float fov = o_McGetFov(self);
    InterlockedIncrement(&g_fovGets);
    if (fov > 0.2f && fov < 3.f) g_gameFovDeg = fov * 57.29578f;   // the game's own FOV for this view (detail_fov=auto)
    float w = g_wideFov;
    if (g_cullFov && w > fov) {
        if (uintptr_t(ra) == g_flareFovRet && g_flareFovRet) {
            float t = g_sceneTanV;
            if (t > 0.2f && 2.f * atanf(t) < w) {
                InterlockedIncrement(&g_flareFovs);
                return 2.f * atanf(t);
            }
        }
        InterlockedIncrement(&g_fovOverrides);
        return w;
    }
    return fov;
}

float __fastcall Hook_McGetFov(void* self)
{
    static GhStackSlot slot = {"McGetFov", kGhStackNeed};
    if (GhStackLow(slot)) return o_McGetFov(self);
    return HookBody_McGetFov(self, _ReturnAddress());
}

bool BuildMultiCamVtable();   // defined after InText

// --- the view's scene camera block ----------------------------------------------------------------
// SplitView (vtable exe+0x52f88f0) slot 0x78 fills the block the world code works with: view matrix, FOV (degrees,
// +0x78), aspect (+0x7c), near, far. That one vertical FOV drives the cull frustum AND the distances far scenery
// comes in at. It arrives as the gameplay camera's stored FOV, i.e. our wide cull FOV - 142 deg in canted mode,
// because the block's aspect (the settings resolution's) is too narrow for the eye pictures sideways. Far
// buildings then came in several times later than on the flat screen (2026-10-08). The block gets the vertical
// FOV the eye picture needs and its width through the aspect instead.
using fh3::RVA_SPLITVIEW_VTABLE; using fh3::RVA_EXPECT_SV_SCENECAM;
using fh3::SV_SLOT_SCENECAM;                              // FH3 slot 0x70 = FH4's 0x78, the same code
using ViewSceneCamFn = void*(__fastcall*)(void* self, void* out, float fov);
ViewSceneCamFn o_ViewSceneCam;
std::vector<uintptr_t> g_svVtcopy;
uintptr_t* g_svNewvt;
// As for the UIRenderer (GitHub #7): on a PC with Windows' default ASLR the object the scan finds can be a copy on a
// thread stack, rebuilt all the time, and the per-object swap never runs the hook. The hook goes into the game's own
// vtable; the per-object swap is left for when that cannot be written.
volatile bool g_svPatched;

__declspec(noinline) void* __fastcall HookBody_ViewSceneCam(void* self, void* out, float fov)
{
    void* r = o_ViewSceneCam(self, out, fov);
    float w = g_wideFov;
    // FH3 keeps the block one float lower than FH4: exe+0x1de2410 writes FOV +0x74, aspect +0x78, near +0x7c, far +0x80.
    // (With FH4's +0x78 this edited nothing, and far scenery came in late: "scene camera: 1.7 deg, aspect 0.100", 2026-10-30.)
    float* f = reinterpret_cast<float*>(static_cast<uint8_t*>(out) + 0x74);
    // (every view comes here now: only the one carrying our wide cull FOV, not mirrors or cube maps)
    if (w > 0.f && g_cullFov && f[0] > 0.9f * w * 57.29578f) {
        float tanWide = tanf(0.5f * w), tanV = g_sceneTanV * kCullFovPad;
        if (tanV > 0.2f && tanV < tanWide && f[1] > 0.2f) {
            f[1] *= tanWide / tanV;
            f[0] = 2.f * atanf(tanV) * 57.29578f;
        }
        g_sceneFovOut = f[0];
        g_sceneAspectOut = f[1];
    }
    return r;
}

void* __fastcall Hook_ViewSceneCam(void* self, void* out, float fov)
{
    static GhStackSlot slot = {"ViewSceneCam", kGhStackNeed};
    if (GhStackLow(slot)) return o_ViewSceneCam(self, out, fov);
    return HookBody_ViewSceneCam(self, out, fov);
}

bool BuildSplitViewVtable();   // defined after InText

bool MultiCamAlive(uintptr_t* mc)
{
    __try {
        float fov = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(mc) + MC_FOV);
        return (mc[0] == g_base + RVA_MULTICAM_VTABLE || (g_mcNewvt && mc[0] == uintptr_t(g_mcNewvt)))
               && mc[MC_BASE2 / 8] == g_base + RVA_MULTICAM_VTABLE2 && fov > 0.2f && fov < 3.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void WidenCullCamera(const float* view, float tanU)
{
    // tanU = EyeRender::cullTan; 3 deg more on top (objects at the edge of the view still came and went with the pad
    // alone - players and GrayHorizon; a cull_margin setting tested 3 deg as the fix, 2026-10-23). The scene camera block takes
    // the extra width through its aspect, so the detail distances stay as they were.
    float half = atanf(tanU * kCullFovPad) + kCullMarginRad;
    g_wideFov = 2.f * (half < 1.48f ? half : 1.48f);
    uintptr_t* mc = g_multiCam;
    if (!mc || !MultiCamAlive(mc)) return;
    // The game rebuilds the object in place now and then (event start, 11-13: our vtable gone, the FOV getter no longer
    // called - no wide cull FOV, sun flare doubled again). The scan skips an object it already knows, so re-hook here.
    if (g_mcNewvt && mc[0] == g_base + RVA_MULTICAM_VTABLE
        && InterlockedCompareExchangePointer(reinterpret_cast<void**>(mc), g_mcNewvt, reinterpret_cast<void*>(g_base + RVA_MULTICAM_VTABLE))
               == reinterpret_cast<void*>(g_base + RVA_MULTICAM_VTABLE))
        InterlockedIncrement(&g_mcRehooks);
    if (!g_cullView) return;
    auto* b = reinterpret_cast<uint8_t*>(mc);
    // forward / up in world = columns 2 / 1 of the world->eye rotation
    float fwd[4] = {view[2], view[6], view[10], 0.f}, up[4] = {view[1], view[5], view[9], 0.f};
    memcpy(b + MC_FWD, fwd, sizeof(fwd));
    memcpy(b + MC_UP, up, sizeof(up));
    memcpy(b + MC_VIEW, view, 16 * sizeof(float));
    InterlockedIncrement(&g_cullWrites);
}

// --- stable cockpit camera (F12) -------------------------------------------------------
// FH4's cockpit camera simulates the driver's head: it bobs, leans with g-forces and jolts
// on impacts. In VR the real head (and a motion rig) already do that. With F12 on, the eye
// is re-derived from the player car's body transform: the game camera's pose relative to
// the car is low-passed over several seconds (keeps the seat position and any slow change,
// drops the wobble), then head tracking is applied on top as usual.
// Car transform: TRefCountedObjectThreadSafeWithDeletionInfo<CCarPresentationDeferred>
// (vtables below at +0 / +0x10), world matrix at +0x30 (rows right/up/forward, pos w=1).
// The player's is the one within 3 m of the cockpit eye (60 instances = every car).
using fh3::RVA_CARPRES_VT1; using fh3::RVA_CARPRES_VT2;
using fh3::CAR_XFORM;                                     // FH3: FH4's +0x30, not yet checked
constexpr float kStableTau = 6.f;          // seconds, eye position in the car
constexpr float kStableRotTau = 20.f;      // seconds, eye pitch (yaw and roll are pinned to the car)
uintptr_t* volatile g_playerCar;
// Map loads (expansions, Fortune Island, LEGO) recreate the camera, ForzaMultiCam and the
// car. Until the rescan finds them the headset shows unshifted frames ("double IPD"), so
// the worker rescans early when the main camera goes quiet or the car is lost.
volatile ULONGLONG g_lastMainViewMs;
volatile bool g_rescanReq;
volatile bool g_stableCam = true;           // F12 (default on: verified 2026-09-23)
bool g_lockValid;                           // this frame's eye comes from g_lockEye
double g_lockEye[3];
float g_offF[3], g_relF[3][3];              // filtered camera-in-car offset / rotation
bool g_filterInit;
uintptr_t* g_filterCar;
LARGE_INTEGER g_lastQpc;
#include "ghcampos.inc"   // the camera's place in each car, saved (2026-12-16)
volatile float g_wobPos, g_wobRot;          // max deviation removed since last report (m, deg)
volatile LONG g_lockFrames;

bool ReadCarXform(uintptr_t* car, float* out)
{
    __try {
        if (car[0] != g_base + RVA_CARPRES_VT1 || car[2] != g_base + RVA_CARPRES_VT2) return false;
        memcpy(out, reinterpret_cast<uint8_t*>(car) + CAR_XFORM, 16 * sizeof(float));
        return out[15] == 1.f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void Cross(const float* a, const float* b, float* o)
{
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

void Normalize(float* v)
{
    float n = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (n > 1e-6f) v[0] /= n, v[1] /= n, v[2] /= n;
}

// Car candidates from the object scan (worker) for the game thread to choose from. Several cars can be within
// 3 m of the eye, and one parked on top of the player's (a house spawn online) used to win just by coming later
// in memory, chosen again on every scan (2026-10-21). Now the game thread picks only when it has no car: one the
// eye sits in, the nearest; overlapping ones are watched until one keeps the eye in place (as in FH6).
constexpr int kCarCand = 16;
uintptr_t* g_carCandScan[kCarCand];         // worker: this scan's cars near the eye
int g_carCandScanN;
uintptr_t* g_carCand[kCarCand];             // worker -> game thread
volatile LONG g_carCandN;                   // > 0: g_carCand holds this many, not taken yet
constexpr int kAmbigMax = kCarCand;
constexpr float kAmbigDrop = 0.10f;         // m the eye may move in a watched car beyond the steadiest one before it is dropped
constexpr double kAmbigTravel = 30.0;       // m: still several after this much driving - they move as one, stop watching
struct AmbigCand { uintptr_t* car; float o0[3]; };
AmbigCand g_amb[kAmbigMax];
int g_ambN;                                 // >= 2: the lock is provisional, the stabilized pose waits (game thread)
double g_ambEye0[3];                        // world eye when the watch started
int g_stableDebugPick;                      // gh3vr.ini stable_debug_pick=1 (testing): lock the farthest car first, and
                                            // search again 15 s into every lock while parked

// The game eye c0 in the car's own axes (right / up / forward from its origin). false: not a car (any more).
bool EyeInCar(uintptr_t* car, const float* c0, float* o, float* Xout = nullptr)
{
    float X[16];
    if (!car || !ReadCarXform(car, X)) return false;
    for (int j = 0; j < 3; j++)
        o[j] = (c0[0] - X[12]) * X[j * 4] + (c0[1] - X[13]) * X[j * 4 + 1] + (c0[2] - X[14]) * X[j * 4 + 2];
    if (Xout) memcpy(Xout, X, sizeof(X));
    return true;
}

// Game thread: the watched cars. How far the eye moved inside each since the watch began is compared: the game's
// head motion moves the eye alike in every car parked with it, so only the one it really sits in stays the
// steadiest. One kAmbigDrop farther than the steadiest, or gone, is not the player's; the lock moves on if it was.
void AmbigStep(const float* c0)
{
    float d[kAmbigMax];
    float dMin = 1e9f;
    for (int i = 0; i < g_ambN; i++) {
        float o[3];
        d[i] = -1.f;   // gone
        if (!EyeInCar(g_amb[i].car, c0, o)) continue;
        float s = 0.f;
        for (int k = 0; k < 3; k++) s += (o[k] - g_amb[i].o0[k]) * (o[k] - g_amb[i].o0[k]);
        d[i] = sqrtf(s);
        if (d[i] < dMin) dMin = d[i];
    }
    bool lockAlive = false;
    for (int i = 0; i < g_ambN;) {
        if (d[i] < 0.f || d[i] > dMin + kAmbigDrop) {
            if (d[i] >= 0.f)
                Log("stable camera: %p is not the player's car - the eye moved %.2f m in it, %.2f m in the steadiest%s",
                    (void*)g_amb[i].car, d[i], dMin, g_amb[i].car == g_playerCar ? " (it was locked)" : "");
            else
                Log("stable camera: %p is gone%s", (void*)g_amb[i].car, g_amb[i].car == g_playerCar ? " (it was locked)" : "");
            --g_ambN;
            g_amb[i] = g_amb[g_ambN];
            d[i] = d[g_ambN];
            continue;
        }
        if (g_amb[i].car == g_playerCar) lockAlive = true;
        i++;
    }
    if (!lockAlive) {
        int best = -1;
        float bestD = 1e9f;
        for (int i = 0; i < g_ambN; i++)
            if (d[i] < bestD) bestD = d[i], best = i;
        if (best >= 0) {
            g_playerCar = g_amb[best].car;
            Log("stable camera: lock moved to %p (eye in car %.2f %.2f %.2f m)", (void*)g_playerCar, g_amb[best].o0[0],
                g_amb[best].o0[1], g_amb[best].o0[2]);
        } else {
            Log("stable camera: every watched car moved away from the eye - searching again");
            g_playerCar = nullptr;
            g_rescanReq = true;
        }
    }
    if (g_ambN == 1) {
        Log("stable camera: %p is the player's car - the others moved", (void*)g_amb[0].car);
        g_ambN = 0;
    } else if (g_ambN >= 2) {
        double t = 0;
        for (int k = 0; k < 3; k++) t += (c0[k] - g_ambEye0[k]) * (c0[k] - g_ambEye0[k]);
        if (sqrt(t) > kAmbigTravel) {
            Log("stable camera: %d cars still keep the eye in place after %.0f m - they move as one, keeping %p", g_ambN,
                kAmbigTravel, (void*)g_playerCar);
            g_ambN = 0;
        }
    }
}

// Game thread: the watch, and with no car the pick from the scan's candidates (the one the eye sits in, nearest;
// stable_debug_pick=1 the farthest). Two or more with the eye in them: all are watched (AmbigStep).
void CarPick(const float* c0)
{
    if (g_playerCar && g_ambN >= 2) AmbigStep(c0);
    LONG n = g_carCandN;
    if (n <= 0) return;
    if (g_playerCar) {   // a car already: the scan's list is not needed
        InterlockedExchange(&g_carCandN, 0);
        return;
    }
    AmbigCand ok[kAmbigMax];
    int nOk = 0, pick = -1;
    float pickLen = 0.f;
    for (LONG i = 0; i < n && i < kCarCand; i++) {
        float o[3];
        if (!EyeInCar(g_carCand[i], c0, o)) continue;
        float len = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
        // eye height above the car's origin: open-wheelers to trucks (FH6's measured range)
        if (len < 0.2f || len > 3.5f || o[1] < 0.2f || o[1] > 2.5f) continue;
        ok[nOk].car = g_carCand[i];
        memcpy(ok[nOk].o0, o, sizeof(o));
        bool better = pick < 0 || (g_stableDebugPick == 1 ? len > pickLen : len < pickLen);
        if (better) pick = nOk, pickLen = len;
        nOk++;
    }
    InterlockedExchange(&g_carCandN, 0);
    if (pick < 0) {
        g_rescanReq = true;
        return;
    }
    g_playerCar = ok[pick].car;
    Log("player car at %p (stable camera; eye in car %.2f %.2f %.2f m)%s", (void*)g_playerCar, ok[pick].o0[0], ok[pick].o0[1],
        ok[pick].o0[2], g_stableDebugPick == 1 && nOk > 1 ? " - the FARTHEST (stable_debug_pick=1)" : "");
    g_ambN = 0;
    if (nOk >= 2) {
        Log("stable camera: %d cars have the eye inside them (cars on top of each other?) - watching all of them until "
            "only one keeps the eye in place", nOk);
        for (int i = 0; i < nOk; i++) {
            Log("stable camera:   %p: eye in car %.2f %.2f %.2f m%s", (void*)ok[i].car, ok[i].o0[0], ok[i].o0[1], ok[i].o0[2],
                i == pick ? " (locked)" : "");
            g_amb[i] = ok[i];
        }
        g_ambN = nOk;
        for (int k = 0; k < 3; k++) g_ambEye0[k] = c0[k];
    }
}

// m: game view (world->eye). out: the same view with the eye pinned to the car. eye: world eye.
float g_carX[16];   // player car world matrix read by the last StabilizeView

// farCam (the chase view, from FH4 2026-12-09): the camera metres behind the car - the car comes from ChaseCarTrack, no
// 3 m / drift checks, and its place in the car snaps only past 3 m (the chase camera's own lag moves it more than 0.5 m)
bool StabilizeView(const float* m, float* out, double* eye, bool farCam = false)
{
    // game camera: C rows = camera axes in world (= transpose of the view rotation), eye c0
    float C[3][3], c0[3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) C[r][c] = m[c * 4 + r];
    for (int j = 0; j < 3; j++) c0[j] = -(m[12] * m[j * 4 + 0] + m[13] * m[j * 4 + 1] + m[14] * m[j * 4 + 2]);
    CarPick(c0);
    uintptr_t* car = g_playerCar;
    float X[16];
    if (!car || !ReadCarXform(car, X)) {
        if (car) Log("stable camera: car %p gone - searching again", (void*)car);
        g_playerCar = nullptr;
        g_ambN = 0;
        g_rescanReq = true;
        return false;
    }
    float R[3][3], pc[3] = {X[12], X[13], X[14]};
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) R[r][c] = X[r * 4 + c];
    memcpy(g_carX, X, sizeof(g_carX));
    // camera relative to car: eye = pc + o*R, C = Q*R
    float o[3], Q[3][3];
    for (int j = 0; j < 3; j++)
        o[j] = (c0[0] - pc[0]) * R[j][0] + (c0[1] - pc[1]) * R[j][1] + (c0[2] - pc[2]) * R[j][2];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Q[i][j] = C[i][0] * R[j][0] + C[i][1] * R[j][1] + C[i][2] * R[j][2];
    if (!farCam) {
        // the eye leaving the locked car: 3 m+ from it, or slowly - another car that drives off. Its place in the
        // car is low-passed over a few seconds, so the game's head motion and seat changes stay inside it. Only a
        // lasting move drops the car: at an FMV's end or a race start the game's camera is out of the car for a
        // frame or two, and a dropped car took ~4 s to find again - no stable pose, and the eye timing warp
        // skipped its pairs (left eye "stretching", 2026-10-21). One frame out is just not stabilized.
        static uintptr_t* driftCar;
        static float ref[3];
        static int driftFrames, farFrames;
        if (driftCar != car) driftCar = car, memcpy(ref, o, sizeof(ref)), driftFrames = farFrames = 0;
        bool beyond3m = fabsf(o[0]) > 3.f || fabsf(o[1]) > 3.f || fabsf(o[2]) > 3.f;
        float dr = 0.f;
        if (beyond3m) {
            farFrames++;
        } else {
            farFrames = 0;
            for (int k = 0; k < 3; k++) ref[k] += 0.002f * (o[k] - ref[k]), dr += (o[k] - ref[k]) * (o[k] - ref[k]);
            dr = sqrtf(dr);
            driftFrames = dr > 0.6f ? driftFrames + 1 : 0;
        }
        if (farFrames > 72 || driftFrames > 72) {
            Log("stable camera: the eye left car %p (%s) - searching again", (void*)car,
                farFrames > 72 ? "3 m+ from it" : "slowly, 0.6 m+ from its place in it");
            g_playerCar = nullptr;
            g_ambN = 0;
            driftCar = nullptr;
            g_rescanReq = true;
            return false;
        }
        if (beyond3m) {
            g_rescanReq = true;
            return false;
        }
    }
    if (g_stableDebugPick && g_ambN < 2) {   // testing: a fresh search 15 s into every lock, while parked
        static uintptr_t* testCar;
        static ULONGLONG testSince, sampleMs;
        static float sampleEye[3];
        static bool parked;
        ULONGLONG nowMs = GetTickCount64();
        if (testCar != car) testCar = car, testSince = nowMs;
        if (nowMs - sampleMs >= 1000) {   // moved less than 0.5 m in the last second
            float mv = 0.f;
            for (int k = 0; k < 3; k++) mv += (c0[k] - sampleEye[k]) * (c0[k] - sampleEye[k]);
            parked = mv < 0.25f;
            sampleMs = nowMs;
            memcpy(sampleEye, c0, sizeof(sampleEye));
        }
        if (nowMs - testSince >= 15000 && parked) {
            Log("stable camera: stable_debug_pick - searching again (test)");
            testCar = nullptr;
            g_playerCar = nullptr;
            g_rescanReq = true;
            return false;
        }
    }

    // Chase view, look-back (2026-12-12): the game's swing round the car (its yaw in car space) is taken out of the
    // camera before the filter and put back once below. Look-back turned the camera 180 deg in one frame: the filter
    // snapped to it and the swing turned it another 180 deg - the camera still faced forward.
    float chaseYaw = 0.f;
    if (farCam) {
        chaseYaw = atan2f(Q[2][0], Q[2][2]);
        float cy = cosf(chaseYaw), sy = sinf(chaseYaw);
        auto unturn = [&](float* v) { float x = v[0], z = v[2]; v[0] = x * cy - z * sy, v[2] = x * sy + z * cy; };
        unturn(o);
        for (int i = 0; i < 3; i++) unturn(Q[i]);
    }
    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    float dt = g_filterInit ? float(now.QuadPart - g_lastQpc.QuadPart) / float(f.QuadPart) : 0.f;
    g_lastQpc = now;
    float jump = sqrtf((o[0] - g_offF[0]) * (o[0] - g_offF[0]) + (o[1] - g_offF[1]) * (o[1] - g_offF[1])
                       + (o[2] - g_offF[2]) * (o[2] - g_offF[2]));
    if (!g_filterInit || g_filterCar != car || jump > (farCam ? 3.f : 0.5f) || dt > 0.5f || g_stableSnap) {
        // first frame, new car, camera variant switch or a long pause: snap
        g_stableSnap = false;
        CamPlaceSeed(o, Q, farCam);   // (at the car's saved place when it sits there - ghcampos.inc)
        g_filterInit = true;
        g_filterCar = car;
    } else {
        float ts = CamPlaceTauScale();   // (slower at a saved place)
        float a = 1.f - expf(-dt / (kStableTau * ts)), ar = 1.f - expf(-dt / (kStableRotTau * ts));
        for (int j = 0; j < 3; j++) g_offF[j] += a * (o[j] - g_offF[j]);
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) g_relF[i][j] += ar * (Q[i][j] - g_relF[i][j]);
    }
    {
        // The cockpit eye looks straight down the car: no yaw, no roll relative to the body.
        // The game turns its camera into long corners, which a low-pass alone lets through,
        // so only the per-car pitch is kept. Car space: 0 right, 1 up, 2 forward.
        float* fw = g_relF[2];
        float* up = g_relF[1];
        fw[0] = 0.f;
        up[0] = 0.f;
        Normalize(fw);
        float d = up[0] * fw[0] + up[1] * fw[1] + up[2] * fw[2];
        for (int k = 0; k < 3; k++) up[k] -= d * fw[k];
        Normalize(up);
        float rt[3];
        Cross(up, fw, rt);
        float sg = rt[0] * g_relF[0][0] + rt[1] * g_relF[0][1] + rt[2] * g_relF[0][2] < 0 ? -1.f : 1.f;
        for (int k = 0; k < 3; k++) g_relF[0][k] = sg * rt[k];
    }
    CamPlaceTrack(o, Q, dt);   // saves a place held 30 s, eases to a saved one (ghcampos.inc)
    // how much wobble this frame removes (for the log)
    float tr = 0.f;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) tr += Q[i][j] * g_relF[i][j];
    float ang = acosf(fminf(1.f, fmaxf(-1.f, (tr - 1.f) * 0.5f))) * 57.29578f;
    float dp = sqrtf((o[0] - g_offF[0]) * (o[0] - g_offF[0]) + (o[1] - g_offF[1]) * (o[1] - g_offF[1])
                     + (o[2] - g_offF[2]) * (o[2] - g_offF[2]));
    if (dp > g_wobPos) g_wobPos = dp;
    if (ang > g_wobRot) g_wobRot = ang;
    InterlockedIncrement(&g_lockFrames);

    // Chase view (farCam, FH4 GrayHorizon 2026-12-09: "slow down the yaw rate a little ... maybe just use the game's yaw value"):
    // the game's chase camera swings round the car with a lag in turns. Its yaw relative to the car turns the pinned
    // place and axes round the car's up axis - the game's swing, without its bumps, pitch or roll.
    float offU[3], relU[3][3];
    memcpy(offU, g_offF, sizeof(offU));
    memcpy(relU, g_relF, sizeof(relU));
    if (farCam) {
        float yaw = chaseYaw;   // (taken out above)   // the game camera's forward in car space (0 right, 1 up, 2 forward)
        float cy = cosf(yaw), sy = sinf(yaw);
        auto turn = [&](float* v) { float x = v[0], z = v[2]; v[0] = x * cy + z * sy, v[2] = -x * sy + z * cy; };
        turn(offU);
        for (int i = 0; i < 3; i++) turn(relU[i]);
    }
    // pinned camera: C' = Qf*R, eye' = pc + of*R
    float Cn[3][3];
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++) Cn[i][k] = relU[i][0] * R[0][k] + relU[i][1] * R[1][k] + relU[i][2] * R[2][k];
    for (int k = 0; k < 3; k++)
        eye[k] = double(pc[k]) + double(offU[0] * R[0][k] + offU[1] * R[1][k] + offU[2] * R[2][k]);
    memcpy(out, m, 16 * sizeof(float));
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) out[r * 4 + c] = Cn[c][r];
    for (int c = 0; c < 3; c++)
        out[12 + c] = -float(eye[0] * out[0 * 4 + c] + eye[1] * out[1 * 4 + c] + eye[2] * out[2 * 4 + c]);
    if (farCam) {
        // Rolled over or spinning (2026-12-12, GrayHorizon: "goes crazy if the car turns upside down", spin-outs snap round): the
        // pinned camera rolls with the car and swings with every spin. There the game's own chase camera (it stays upright
        // and trails the car) takes over, eased in over ~0.15 s; back to the pinned one ~1 s after the car settles.
        static float s_w, s_head, s_acc, s_rate;
        static bool s_have, s_on;
        static ULONGLONG s_wildAt;
        // the car's heading (its forward in world xz), its turn rate over 50 ms+ (one-frame readings after a hitch or two
        // calls close together gave false "spinning" - GrayHorizon's FH4 log 2026-12-12, two 1 s hand-overs on a straight)
        float head = atan2f(R[2][0], R[2][2]);
        if (!s_have || dt <= 0.f || dt >= 0.5f) s_head = head, s_acc = 0.f, s_rate = 0.f;
        else if ((s_acc += dt) >= 0.05f) {
            float dh = head - s_head;
            while (dh > 3.14159265f) dh -= 6.2831853f;
            while (dh < -3.14159265f) dh += 6.2831853f;
            s_rate = fabsf(dh) / s_acc;
            s_head = head, s_acc = 0.f;
        }
        s_have = true;
        float rate = s_rate;
        bool wild = R[1][1] < 0.6f || rate > 2.0f;   // the car's up 53+ deg off vertical, or turning 115+ deg/s
        ULONGLONG nowMs = GetTickCount64();
        if (wild) s_wildAt = nowMs;
        bool want = wild || (s_wildAt && nowMs - s_wildAt < 1000);
        if (want != s_on) {
            s_on = want;
            static int said;
            if (said++ < 40)
                Log("stable camera (chase): %s", want ? (R[1][1] < 0.6f ? "the car rolled - the game's own chase camera"
                                                                       : "the car is spinning - the game's own chase camera")
                                                      : "the car settled - the stable chase camera again");
        }
        float tgt = want ? 1.f : 0.f, tau = want ? 0.15f : 0.6f;
        if (dt > 0.f && dt < 0.5f) s_w += (tgt - s_w) * (1.f - expf(-dt / tau));
        else s_w = tgt;
        if (s_w > 0.001f) {
            float w = s_w > 0.999f ? 1.f : s_w, F[3][3];
            for (int i = 0; i < 3; i++)
                for (int k = 0; k < 3; k++) F[i][k] = out[k * 4 + i] + w * (C[i][k] - out[k * 4 + i]);
            auto dot3 = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
            auto nrm = [&](float* v) { float l = sqrtf(dot3(v, v)); if (l < 1e-4f) return false; for (int k = 0; k < 3; k++) v[k] /= l; return true; };
            bool ok = nrm(F[2]);
            float d = dot3(F[1], F[2]);
            for (int k = 0; k < 3; k++) F[1][k] -= d * F[2][k];
            ok = ok && nrm(F[1]);
            float d0 = dot3(F[0], F[2]), d1 = dot3(F[0], F[1]);
            for (int k = 0; k < 3; k++) F[0][k] -= d0 * F[2][k] + d1 * F[1][k];
            ok = ok && nrm(F[0]);
            if (!ok) memcpy(F, C, sizeof(F));
            for (int k = 0; k < 3; k++) eye[k] += double(w) * (double(c0[k]) - eye[k]);
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++) out[r * 4 + c] = F[c][r];
            for (int c = 0; c < 3; c++)
                out[12 + c] = -float(eye[0] * out[0 * 4 + c] + eye[1] * out[1 * 4 + c] + eye[2] * out[2 * 4 + c]);
        }
    }
    return true;
}

// --- flat-scene diagnostic (2026-12-04): what draws the wheelspin and post-race screens ---------------
// Per UI scene: every UI projection (aspect, fov) with its count, how many menu_fit took and how many
// renderer objects used it, and every camera's FOV / aspect while that camera was not in 3D. Logged when
// the scene changes ("scene diag").
struct SdUi { float a, b; LONG n, fit; void* self; bool many; };
struct SdCam { void* obj; float fovLo, fovHi, aspect; LONG nFov, nAsp; };
SRWLOCK g_sdLock = SRWLOCK_INIT;
SdUi g_sdUi[16];
int g_sdUiN;
SdCam g_sdCam[8];
int g_sdCamN;
LONG g_sdOver;

bool g_menuFitDiag;   // menu_fit, for the line (set where menu_fit is read)
void SdNoteUi(void* self, float a, float b, bool fit)
{
    AcquireSRWLockExclusive(&g_sdLock);
    int i = 0;
    while (i < g_sdUiN && !(fabsf(g_sdUi[i].a - a) < 0.002f && fabsf(g_sdUi[i].b - b) < 0.005f)) i++;
    if (i == g_sdUiN && i < 16) g_sdUi[g_sdUiN++] = {a, b, 0, 0, self, false};
    if (i < 16) {
        g_sdUi[i].n++;
        if (fit) g_sdUi[i].fit++;
        if (g_sdUi[i].self != self) g_sdUi[i].many = true;
    } else {
        g_sdOver++;
    }
    ReleaseSRWLockExclusive(&g_sdLock);
}

void SdNoteCam(void* obj, float fov, float aspect)
{
    AcquireSRWLockExclusive(&g_sdLock);
    int i = 0;
    while (i < g_sdCamN && g_sdCam[i].obj != obj) i++;
    if (i == g_sdCamN && i < 8) g_sdCam[g_sdCamN++] = {obj, 1e9f, -1e9f, 0.f, 0, 0};
    if (i < 8) {
        SdCam& c = g_sdCam[i];
        if (fov == fov) { c.fovLo = fminf(c.fovLo, fov); c.fovHi = fmaxf(c.fovHi, fov); c.nFov++; }
        if (aspect == aspect) { c.aspect = aspect; c.nAsp++; }
    } else {
        g_sdOver++;
    }
    ReleaseSRWLockExclusive(&g_sdLock);
}

void SdDump(const char* scene, ULONGLONG ms)
{
    char buf[1600];
    int n = 0;
    AcquireSRWLockExclusive(&g_sdLock);
    n += snprintf(buf + n, sizeof(buf) - n, "scene diag '%s' %.1f s, screen aspect %.3f, menu_fit %d | UI:", scene, ms / 1000.0,
                  XrScreenAspect(), g_menuFitDiag ? 1 : 0);
    for (int i = 0; i < g_sdUiN && n < int(sizeof(buf)) - 80; i++)
        n += snprintf(buf + n, sizeof(buf) - n, " [a %.3f fov %.2f x%ld fit %ld%s]", g_sdUi[i].a, g_sdUi[i].b, g_sdUi[i].n,
                      g_sdUi[i].fit, g_sdUi[i].many ? " multi" : "");
    n += snprintf(buf + n, sizeof(buf) - n, " | cams:");
    for (int i = 0; i < g_sdCamN && n < int(sizeof(buf)) - 100; i++) {
        const SdCam& c = g_sdCam[i];
        n += snprintf(buf + n, sizeof(buf) - n, " [%s%p fov %.1f-%.1f x%ld aspect %.3f x%ld]", c.obj == g_mainCam ? "main " : "", c.obj,
                      c.nFov ? c.fovLo : 0.f, c.nFov ? c.fovHi : 0.f, c.nFov, c.aspect, c.nAsp);
    }
    if (g_sdOver) n += snprintf(buf + n, sizeof(buf) - n, " (+%ld not listed)", g_sdOver);
    g_sdUiN = g_sdCamN = 0;
    g_sdOver = 0;
    ReleaseSRWLockExclusive(&g_sdLock);
    Log("%s", buf);
}

__declspec(noinline) void __fastcall HookBody_SetAspect(void* self, float aspect)
{
    if (Active(self) && g_frameEye.eye >= 0 && g_frameEye.tanU > 0)
        aspect = fmaxf(g_frameEye.tanL, g_frameEye.tanR) / fmaxf(g_frameEye.tanU, g_frameEye.tanD);
    else
        SdNoteCam(self, NAN, aspect);
    o_SetAspect(self, aspect);
}

void __fastcall Hook_SetAspect(void* self, float aspect)
{
    static GhStackSlot slot = {"SetAspect", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetAspect(self, aspect);
    return HookBody_SetAspect(self, aspect);
}

// Records the first calls on the main camera so the log shows the per-frame call order.
char g_order[64];
volatile LONG g_orderLen;
void Note(void* self, char c)
{
    if (self != g_mainCam) return;
    LONG i = InterlockedIncrement(&g_orderLen) - 1;
    if (i < LONG(sizeof(g_order) - 1)) g_order[i] = c;
}

struct CamStats {
    uint32_t view_calls = 0, proj_calls = 0, cockpit_calls = 0;
    float view[16] = {};
    float proj[16] = {};
    uintptr_t cockpit_arg = ~uintptr_t(0);
};
std::unordered_map<void*, CamStats> g_stats;   // guarded by g_mx

// Class of a make_shared / allocate_shared camera ("CCamDriver", "CCamHood", ...). FH4's control block is
// _Ref_count_obj; FH5 / FH6 use _Ref_count_obj2. "?" when it is not such an object.
void CamClassName(uintptr_t obj, char* out, size_t cap)
{
    snprintf(out, cap, "?");
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    uintptr_t lo = g_base, hi = g_base + nt->OptionalHeader.SizeOfImage, cvt = 0, colp = 0;
    uint32_t col[6] = {};
    char name[96] = {};
    if (!obj || !SceneRead(reinterpret_cast<void*>(obj - 0x10), &cvt, 8) || cvt < lo + 8 || cvt >= hi) return;
    if (!SceneRead(reinterpret_cast<void*>(cvt - 8), &colp, 8) || colp < lo || colp >= hi) return;
    if (!SceneRead(reinterpret_cast<void*>(colp), col, sizeof(col)) || col[0] != 1) return;
    uintptr_t td = g_base + col[3];
    if (td < lo || td + 0x10 + sizeof(name) >= hi || !SceneRead(reinterpret_cast<void*>(td + 0x10), name, sizeof(name) - 1)) return;
    const char* a = strstr(name, "_Ref_count_obj2@V");
    int skip = 17;
    if (!a) { a = strstr(name, "_Ref_count_obj@V"); skip = 16; }
    const char* e = a ? strchr(a + skip, '@') : nullptr;
    if (e && e > a + skip) snprintf(out, cap, "%.*s", int(e - (a + skip)), a + skip);
}

// FH3: its cameras are not make_shared objects (CamClassName never named one - no "camera view" line in any FH3 log), but
// FH3 keeps its RTTI names, so the object's own vtable names its class: ".?AVCCamFollowHigh@@" (2026-11-24).
void CamClassNameAny(uintptr_t obj, char* out, size_t cap)
{
    CamClassName(obj, out, cap);
    if (strcmp(out, "?")) return;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    uintptr_t lo = g_base, hi = g_base + nt->OptionalHeader.SizeOfImage, vt = 0, colp = 0;
    uint32_t col[6] = {};
    char name[64] = {};
    if (!obj || !SceneRead(reinterpret_cast<void*>(obj), &vt, 8) || vt < lo + 8 || vt >= hi) return;
    if (!SceneRead(reinterpret_cast<void*>(vt - 8), &colp, 8) || colp < lo || colp >= hi) return;
    if (!SceneRead(reinterpret_cast<void*>(colp), col, sizeof(col)) || col[0] != 1) return;
    uintptr_t td = g_base + col[3];
    if (td < lo || td + 0x10 + sizeof(name) >= hi || !SceneRead(reinterpret_cast<void*>(td + 0x10), name, sizeof(name) - 1)) return;
    if (strncmp(name, ".?AV", 4)) return;
    const char* e = strchr(name + 4, '@');
    if (e && e > name + 4) snprintf(out, cap, "%.*s", int(e - (name + 4)), name + 4);
}

// The active gameplay camera. FH4 log 2026-10-25: multicam+0x2d8 changes CCamDriver -> CCamHood ->
// CCamBumperHigh -> CCamFollowLow -> CCamFollowHigh. The view without the wheel is a second CCamDriver at
// that same slot (the +0x644 flag used by FH5 reads 0 here). The CCamDriver that SetCameraInCockpit(1)
// lands on is the one with the wheel; a different CCamDriver is the other view.
void NoteActiveCam(bool markCockpit)
{
    g_noWheelView = false;
    if (g_noWheel3D) return;
    uintptr_t* mc = g_multiCam;
    if (!mc || !MultiCamAlive(mc)) return;
    uintptr_t p = 0;
    if (!SceneRead(reinterpret_cast<uint8_t*>(mc) + 0x2D8, &p, 8) || p < 0x10000) return;
    char cls[48];
    CamClassName(p, cls, sizeof cls);
    static uintptr_t cockpitCam, sawMc, lastP;
    if (reinterpret_cast<uintptr_t>(mc) != sawMc) {
        sawMc = reinterpret_cast<uintptr_t>(mc);
        cockpitCam = 0;
        lastP = 0;
    }
    bool driver = !strcmp(cls, "CCamDriver");
    if (markCockpit && driver) cockpitCam = p;
    bool noWheel = driver && cockpitCam && p != cockpitCam;
    if (p != lastP) {
        lastP = p;
        // (FH3: this slot mostly holds a value that is no camera and changes up to every frame, 500,000 lines in one log)
        if (cls[0] != '?') Log("camera view: %s %p - %s", cls, (void*)p,
            !driver ? "not the cockpit camera: flat screen"
            : noWheel ? "the driver view without the wheel: flat screen (no_wheel_view=3d keeps it in 3D)"
                      : "cockpit: 3D");
    }
    g_noWheelView = noWheel;
}

// PROBE (2026-12-07, GrayHorizon: FH3's fly-bys have black bars top and bottom inside the 3D picture, like a big trim; FH4's
// have none): the letterbox is looked for. A camera object's floats that look like an aspect ratio (1.25..3.6) or a bar
// size (0.04..0.35) are logged, for the cinematic camera and, to compare, the cockpit / chase ones; and the multicam's
// floats that differ from the cockpit's (snapshot taken in the cockpit).
uint8_t g_mcSnap[0x1000];
bool g_mcSnapOk;
void CineProbeSnap(uintptr_t* mc)
{
    if (mc && SceneRead(mc, g_mcSnap, sizeof g_mcSnap)) g_mcSnapOk = true;
}
// Letterbox (TEST 2026-12-07): every FH3 CinematicGameCamera holds 2.000 at +0x168 (the probe, GrayHorizon's log 00:07-00:08;
// the cockpit camera has nothing there) - taken to be the cinema shape the game letterboxes the picture to: 2:1 in a
// 1.09 VR picture is a bar of 23% top and bottom. In the cinematic view (3D) it is set to the picture's own shape.
// gh3vr.ini cine_letterbox=1 keeps the game's bars.
bool g_cineBars;
void CineNoBars(uintptr_t obj)
{
    if (g_cineBars) return;
    float a = XrScreenAspect();
    if (!(a > 0.3f && a < 4.f)) return;
    __try {
        float* f = reinterpret_cast<float*>(obj + 0x168);
        if (*f > 1.2f && *f < 3.5f && *f != a) {
            static int n;
            if (n++ < 10) Log("cinematic view: letterbox %.3f at camera %p +0x168 -> %.3f (the picture's shape; cine_letterbox=1 keeps it)", *f, (void*)obj, a);
            *f = a;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
void CineProbe(uintptr_t obj, const char* cls, uintptr_t* mc)
{
    static int nCine, nOther;
    bool cine = CineName(cls);
    if (cine ? nCine++ >= 3 : (strcmp(cls, "CCamDriver") && strncmp(cls, "CCamFollow", 10)) || nOther++ >= 3) return;
    char line[600];
    int n = 0, len = 0;
    line[0] = 0;
    for (int off = 0x8; off < 0x800; off += 4) {
        float f;
        if (!SceneRead(reinterpret_cast<uint8_t*>(obj) + off, &f, 4)) break;
        if (!((f > 1.25f && f < 3.6f) || (f > 0.04f && f < 0.35f))) continue;
        len += snprintf(line + len, sizeof line - len, " +%x=%.3f", off, f);
        if (++n % 14 == 0 || len > 500) Log("probe letterbox: %s %p floats:%s", cls, (void*)obj, line), len = 0, line[0] = 0;
        if (n >= 70) break;
    }
    if (len) Log("probe letterbox: %s %p floats:%s", cls, (void*)obj, line);
    if (!cine || !g_mcSnapOk || !mc) return;
    static uint8_t now[0x1000];
    if (!SceneRead(mc, now, sizeof now)) return;
    n = 0, len = 0, line[0] = 0;
    for (int off = 0; off < 0x1000; off += 4) {
        float a, b;
        memcpy(&a, g_mcSnap + off, 4), memcpy(&b, now + off, 4);
        if (a == b || !(fabsf(a) < 100.f) || !(fabsf(b) < 100.f) || (off >= 0x200 && off < 0x2C0)) continue;
        len += snprintf(line + len, sizeof line - len, " +%x %.3f>%.3f", off, a, b);
        if (++n % 10 == 0 || len > 500) Log("probe letterbox: multicam vs cockpit:%s", line), len = 0, line[0] = 0;
        if (n >= 60) break;
    }
    if (len) Log("probe letterbox: multicam vs cockpit:%s", line);
}

// Chase view (chase_view=3d, port of FH6 2026-11-24): the active gameplay camera (multicam+0x2d8) is a CCamFollow*
// (CCamFollowLow / CCamFollowHigh) while the game is not in the cockpit. Read every main-camera frame.
bool ChaseCamActive()
{
    // FH3 (2026-11-24): which multicam slot holds the active camera is learnt. In the cockpit every slot (first 0x1000
    // bytes) that points at a CCamDriver is noted (an array of all cameras may hold one too); out of the cockpit, the
    // noted slot that now points at a CCamFollow* is the chase view. Before any cockpit frame +0x228 is read - the slot
    // every learning found (FH4's +0x2d8 there left a game that started in the chase view flat, 2026-11-26).
    if (!g_chase3D && !g_drone3D && !g_cine3D && !g_hood3D && !g_menu3D && !g_wpOn)   // (the wheel pad: its drone test below)
        return g_hoodCam = false, g_cineCam = false, g_vistaCam = false, g_wpDroneCam = false;
    uintptr_t* mc = g_multiCam;
    if (!mc || !MultiCamAlive(mc)) return g_cineCam = false;
    static uintptr_t* learntMc;
    static int slots[16], nSlots;
    static bool learnt;
    static ULONGLONG lastTry;
    if (mc != learntMc) learntMc = mc, nSlots = 0, learnt = false;
    if (g_inCockpit) {
        ULONGLONG now = GetTickCount64();
        if (!learnt && now - lastTry >= 1000) {
            lastTry = now;
            nSlots = 0;
            char line[512] = "";
            for (int off = 0; off < 0x1000 && nSlots < 16; off += 8) {
                uintptr_t p = 0;
                if (!SceneRead(reinterpret_cast<uint8_t*>(mc) + off, &p, 8) || p < 0x10000 || (p & 7)) continue;
                char cls[48];
                CamClassNameAny(p, cls, sizeof cls);
                if (strcmp(cls, "CCamDriver")) continue;
                slots[nSlots++] = off;
                size_t l = strlen(line);
                if (l < sizeof(line) - 12) snprintf(line + l, sizeof(line) - l, " +0x%x", off);
            }
            learnt = nSlots > 0;
            CineProbeSnap(mc);   // PROBE letterbox
            Log("chase view: multicam %p slots holding the cockpit camera (CCamDriver):%s", (void*)mc, learnt ? line : " none found");
        }
        g_menuCam = g_cineMenu = g_droneCam = g_cineClsActive = g_wpDroneCam = false;
        return g_hoodCam = false, g_cineCam = false, g_vistaCam = false;
    }
    int tryN = learnt ? nSlots : 1;
    g_vistaCam = false;
    g_menuCam = false;   // (g_cineMenu: kept from the last frame until the menu block reads the camera again)
    bool cineAny = false, droneAny = false;
    for (int i = 0; i < tryN; i++) {
        int off = learnt ? slots[i] : 0x228;   // before any cockpit frame: FH3's slot (always the one learnt)
        uintptr_t p = 0;
        if (!SceneRead(reinterpret_cast<uint8_t*>(mc) + off, &p, 8) || p < 0x10000) continue;
        static uintptr_t lastP[16];   // per noted slot: the object last seen there, and whether it is a chase camera
        static bool lastChase[16], lastCine[16], lastFollow[16], lastDrone[16], lastCineAny[16], lastDroneAny[16];
        static int lastHood[16];
        if (p != lastP[i]) {
            char cls[48];
            CamClassNameAny(p, cls, sizeof cls);
            lastP[i] = p;
            bool drone = g_drone3D && DroneName(cls);   // drone mode: as the chase view
            lastDrone[i] = drone;
            lastDroneAny[i] = DroneName(cls);
            lastCineAny[i] = CineName(cls);   // (the fly-by scene is learnt only with this camera on)
            lastCine[i] = g_cine3D && CineName(cls);    // cinematic view: as the chase view
            CineProbe(p, cls, mc);                      // PROBE letterbox
            bool hood = g_hood3D && (!strcmp(cls, "CCamHood") || !strncmp(cls, "CCamBumper", 10));   // hood_view=3d
            lastHood[i] = !hood ? 0 : !strncmp(cls, "CCamBumper", 10) ? 2 : 1;
            lastFollow[i] = strncmp(cls, "CCamFollow", 10) == 0;
            g_stableSnap = true;   // a new camera: the stable camera takes its new place at once
            lastChase[i] = drone || lastCine[i] || hood || (g_chase3D && lastFollow[i]);
            static int nLog;
            if (nLog++ < 60)
                Log("camera view: %s %p (multicam +0x%x) - %s", cls, (void*)p, off,
                    drone ? "drone: 3D (drone_view=flat keeps it flat)" : hood ? "hood / bumper view: 3D (hood_view=3d)" : lastCine[i] ? "cinematic: 3D on screens without a menu (cinematic_view=3d)" : lastChase[i] ? "chase view: 3D (chase_view=3d, the game's own camera)" : "not a chase camera");
        }
        cineAny |= lastCineAny[i];
        droneAny |= lastDroneAny[i];
        g_cineClsActive = cineAny;
        if (lastChase[i]) {
            if (lastCine[i] && !g_cineSceneOn) break;   // the cinematic camera behind a menu: flat
            // (CineNoBars: +0x168 is not the letterbox - the game writes 2.000 back every frame and the bars stayed, 2026-12-07)
            if (lastCine[i]) {   // PROBE (2026-12-07): the eye image, game frame and HUD layer 3 s into the first fly-by
                static ULONGLONG cineAt;
                static int shots;
                ULONGLONG t = GetTickCount64();
                if (!cineAt || t - cineAt > 60000) cineAt = t;
                if (false && shots < 2 && t - cineAt > 3000 + 4000ull * shots) {   // (done: the letterbox found, 2026-12-09)
                    shots++;
                    Log("probe letterbox: capturing the eye image / game frame / HUD layer (%d of 2)", shots);
                    XrRequestHudDump();
                }
            }
            g_hoodCam = lastHood[i] != 0, g_hoodKind = lastHood[i], g_followCam = lastFollow[i];
            g_cineMenu = false;   // (a chase / hood / drone camera, or the fly-by in its own scene: no menu behind it)
            g_droneCam = lastDrone[i];
            g_wpDroneCam = lastDroneAny[i];
            return (g_cineCam = lastCine[i]), true;
        }
    }
    g_hoodCam = false, g_hoodKind = 0, g_followCam = false;
    g_droneCam = false;
    g_wpDroneCam = droneAny;
    g_cineClsActive = cineAny;
    if (g_menu3D) {   // always VR: a UI camera (UICam*, Forzavista) is a menu; any camera behind a 3D menu as the chase view
        // Forzavista (from FH4, GrayHorizon 2026-12-09: "needs all depth smoothing, etc. disabled"): FH3's scene has no name, so
        // its camera is told by its class ("...Vista..."; every camera met out of the cockpit is logged once by name)
        uintptr_t p = 0;
        static uintptr_t lastP;
        static bool lastVista, lastUi, lastCineCls;
        if (SceneRead(reinterpret_cast<uint8_t*>(mc) + (learnt ? slots[0] : 0x228), &p, 8) && p >= 0x10000 && p != lastP) {
            char cls[48];
            CamClassNameAny(p, cls, sizeof cls);
            lastP = p;
            lastVista = strstr(cls, "Vista") || strstr(cls, "vista");
            lastUi = lastVista || !strncmp(cls, "UICam", 5);
            lastCineCls = CineName(cls);
            static int nLog;
            if (nLog++ < 60) Log("always VR: active camera %s%s", cls[0] ? cls : "(unnamed)",
                                 lastUi ? " - a UI camera (a menu, Forzavista / garage: plain world motion)" : "");
        }
        g_menuCam = lastUi;
        g_cineMenu = lastCineCls && !g_cineSceneOn;
        char sc[64];
        if (Menu3DUp(sc, sizeof(sc))) {
            // (FH3's Forzavista camera is UICamFree - no "Vista" in its name - as are the garage / car views: a parked car,
            // the camera moving round it. Every UI camera gets Forzavista's plain world, GrayHorizon 2026-12-09)
            g_vistaCam = lastUi;
            return g_cineCam = false, true;
        }
    }
    return g_cineCam = false;
}

// Chase view: the camera is metres behind the car and swings round it, so the stable camera's eye-in-the-car tests do
// not hold. A lock from the cockpit is kept and only re-read (dropped if it goes or is no longer near the camera).
// Without one the swap pass lists cars within 15 m of the camera and the one the camera is aimed at is taken: nearest
// the line of sight, 1.5..20 m ahead. c0: camera position, fwd: its forward axis (world). true: g_carX holds the car.
bool ChaseCarTrack(const float* c0, const float* fwd)
{
    uintptr_t* car = g_playerCar;
    float X[16];
    if (car) {
        if (ReadCarXform(car, X)) {
            float d2 = 0.f;
            for (int k = 0; k < 3; k++) d2 += (X[12 + k] - c0[k]) * (X[12 + k] - c0[k]);
            if (d2 < 25.f * 25.f) {
                memcpy(g_carX, X, sizeof(g_carX));
                return true;
            }
        }
        Log("chase view: lost the car %p - searching from the chase camera", (void*)car);
        g_playerCar = nullptr;
        g_ambN = 0;
        g_rescanReq = true;
        return false;
    }
    LONG n = g_carCandN;
    if (n <= 0) {
        g_rescanReq = true;
        return false;
    }
    uintptr_t* pick = nullptr;
    float best = 1e9f, pickAlong = 0.f;
    int nAhead = 0;
    for (LONG i = 0; i < n && i < kCarCand; i++) {
        if (!ReadCarXform(g_carCand[i], X)) continue;
        float d[3] = {X[12] - c0[0], X[13] - c0[1], X[14] - c0[2]};
        float along = fabsf(d[0] * fwd[0] + d[1] * fwd[1] + d[2] * fwd[2]);
        if (along < 1.5f || along > 20.f) continue;
        nAhead++;
        float p2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] - along * along;
        float perp = sqrtf(p2 > 0.f ? p2 : 0.f);
        if (perp < 2.5f && perp < best) best = perp, pick = g_carCand[i], pickAlong = along;
    }
    InterlockedExchange(&g_carCandN, 0);
    if (!pick) {
        static int nLog;
        if (nLog++ < 10) Log("chase view: none of %d car(s) ahead of the camera is on its line of sight - searching again", nAhead);
        g_rescanReq = true;
        return false;
    }
    g_playerCar = pick;
    g_ambN = 0;
    ReadCarXform(pick, g_carX);
    Log("chase view: car %p - %.1f m ahead of the camera, %.2f m off its line of sight (%d car(s) ahead)", (void*)pick,
        pickAlong, best, nAhead);
    return true;
}

// --- the car's media name: the car id ---------------------------------------------------------------------------
// FH3 has no Data Out (whose CarOrdinal the mods once keyed per-car settings with). The car's media name ("aud_rs4_06") is in the
// path of its ground shadow texture: car +0x18 (its CarPresentation) +0x3b8 DropShadow11 +0x70 TextureResource11 +0xd0
// "game:\media\cars\aud_rs4_06\textures\ao\ground_ao.swatchbin". Found 2026-10-29 by dumping the player car and
// everything 5 pointers around it (a probe, since removed): the only route that named the right car every time,
// also after a car was loaded again - other cars' media paths lie around it too (traffic, parked cars).
void ObjClassName(uintptr_t obj, char* out, size_t cap)
{
    out[0] = 0;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    uintptr_t lo = g_base, hi = g_base + nt->OptionalHeader.SizeOfImage, vt = 0, colp = 0;
    uint32_t col[6] = {};
    char name[64] = {};
    if (!SceneRead(reinterpret_cast<void*>(obj), &vt, 8) || vt < lo + 8 || vt >= hi) return;
    if (!SceneRead(reinterpret_cast<void*>(vt - 8), &colp, 8) || colp < lo || colp >= hi) return;
    if (!SceneRead(reinterpret_cast<void*>(colp), col, sizeof(col)) || col[0] != 1) return;
    uintptr_t td = g_base + col[3];
    if (td < lo || td + 0x10 + sizeof(name) >= hi || !SceneRead(reinterpret_cast<void*>(td + 0x10), name, sizeof(name) - 1)) return;
    snprintf(out, cap, "%s", name);
}

// out: the media name, lower case; false while the route is not there (yet)
bool CarMediaName(uintptr_t car, char* out, size_t cap)
{
    struct Hop { uint32_t off; const char* cls; };
    // (the first class reads ".?AV?$TRefCountedObjectThreadSafeWithDeletionInfo@VCarPresentat..." - cut at 63 characters)
    static const Hop kHops[3] = {{0x18, "@VCarPresentat"}, {0x3b8, "DropShadow11"}, {0x70, "TextureResource11"}};
    uintptr_t p = car;
    for (const Hop& h : kHops) {
        char cls[64];
        if (!SceneRead(reinterpret_cast<void*>(p + h.off), &p, 8) || p < 0x10000) return false;
        ObjClassName(p, cls, sizeof cls);
        if (!strstr(cls, h.cls)) return false;
    }
    char path[128] = {};
    uintptr_t s = 0;
    if (!SceneRead(reinterpret_cast<void*>(p + 0xd0), &s, 8) || s < 0x10000 || !SceneRead(reinterpret_cast<void*>(s), path, sizeof path - 1))
        return false;
    for (char& c : path) c = char(tolower(c));
    const char* a = strstr(path, "\\cars\\");
    if (!a) return false;
    a += 6;
    size_t n = 0;
    while (n + 1 < cap && (isalnum(uint8_t(a[n])) || a[n] == '_')) out[n] = a[n], n++;
    out[n] = 0;
    return n >= 4 && a[n] == '\\';
}

// Game thread: the player car's name, looked for again every second until found (the car may still be loading)
const char* PlayerCarName()
{
    static uintptr_t* car;
    static char name[48];
    static ULONGLONG nextMs;
    ULONGLONG now = GetTickCount64();
    if (g_playerCar != car) car = g_playerCar, name[0] = 0, nextMs = 0;
    if (car && !name[0] && now >= nextMs) {
        nextMs = now + 1000;
        if (CarMediaName(reinterpret_cast<uintptr_t>(car), name, sizeof name))
            Log("car: %s (media name - this car's seat and HUD layout are kept under it)", name);
    }
    return name;
}

__declspec(noinline) void __fastcall HookBody_SetView(void* self, const float* m)
{
    Note(self, 'V');
    if (self == g_mainCam) NoteActiveCam(false);
    {
        std::lock_guard<std::mutex> lk(g_mx);
        CamStats& s = g_stats[self];
        s.view_calls++;
        memcpy(s.view, m, sizeof(s.view));
    }
    // Every main-camera frame is registered with the XR side (stereo eye or mono), so the
    // queue stays 1:1 with Present.
    // (g_frameEye.eye must not read -1 while this runs: the UI list is recorded on another thread
    // at the same time and asks UiRedirectWanted() - in that gap its HUD was not redirected and
    // popped into the eye image for a frame, 2026-10-05)
    if (self == g_mainCam) {
        bool chase = ChaseCamActive();
        // the cinematic camera in 3D: the upscaler takes the finished frame and the tag layer (where FH3 draws its bars) is
        // wiped - behind a 3D menu too (GrayHorizon 2026-12-16: "a lot of places where those bars still show up" - race intros,
        // event and results screens: "cinematic menu" in the log, g_cineCam cleared there)
        g_dxCineFull = chase && (g_cineCam || g_cineMenu);
        g_inChase = chase;
        static uintptr_t* lastCar;   // dxhook measures the player vehicle and the road round it in the chase view
        // hood / bumper (FH4 2026-12-09: white spots all over the road and plants): the chase view's motion model - the car
        // box and the road apron round it moving with the car - is for a camera behind the car. On the hood the camera is
        // fixed to the car, as in the cockpit: dxhook gets the cockpit model; the bumper no car box at all (DxSetOutsideCam)
        // Forzavista (from FH4): the car parked, the camera moving round and into it - none of the chase view's car
        // handling fits: plain world motion, the game's exposure, no warp / upscaler / TAA (DxSetOutsideCam 3)
        bool vista = chase && g_vistaCam;
        {
            static bool lastVista;
            if (vista != lastVista) Log("forzavista: %s", vista ? "plain world motion (no car box, apron or car measuring)" : "off");
            lastVista = vista;
        }
        DxSetChase(chase && !g_hoodCam && !vista, g_playerCar != lastCar, g_chaseFloor, g_chaseApron);
        // the 3D pause menu (GrayHorizon 2026-12-09: "the image behind it jumps around a lot"): the game stands still and its
        // motion vectors are likely the last driving frame's - plain world as Forzavista, no warp / upscaler / TAA history
        // (2026-12-20: the upscaler runs there again - only TAA did, so DLSS / FSR had no anti-aliasing in menus; the car box
        // and the warp stay off)
        // (every FH3 3D menu - paused, UI camera, the cinematic camera behind the main menu: GrayHorizon 2026-12-09, jumpy there too)
        bool pausePlain = g_menuIn3D && !g_overlayNow;   // (a driving overlay: the world as when driving)
        {
            static bool lastPp;
            if (pausePlain != lastPp) Log("always VR: 3D menu %s", pausePlain ? "- plain world (no car box / warp)" : "over");
            lastPp = pausePlain;
        }
        // Forzavista: 4 - plain world motion (no car box) but the upscaler / TAA / warp on, as FH5 / FH6 (GrayHorizon 2026-12-10:
        // the white box's tearing was the other cars - SendOtherCars sends none here now); the other 3D menus stay plain (3)
        DxSetOutsideCam(vista ? 4 : pausePlain ? 3 : chase && g_hoodCam ? g_hoodKind : 0);
        lastCar = g_playerCar;
    }
    if (self == g_mainCam && g_xrEnabled)
        // (UiSceneFlat: paused / a menu, unless that menu is shown in 3D - menu_view)
        g_frameEye = XrBeginGameFrame(Active(self) && XrStereoReady() && !g_flatView && !UiSceneFlat() && !BinkVideoNow());
    else
        g_frameEye.eye = -1;
    g_eyeDelta[0] = g_eyeDelta[1] = g_eyeDelta[2] = 0.f;
    if (self == g_mainCam) {
        g_gameTid = GetCurrentThreadId();
        GhCpuSampleIn(0);   // which core the game thread is on (ghcpu.inc; 0 = GHCPU_GAME)
        g_lockValid = false;
        g_lastMainViewMs = GetTickCount64();
    }
    if (self == g_mainCam && !(Active(self) && g_frameEye.eye >= 0)) g_wideFov = 0.f;
    if (!Active(self)) {
        o_SetView(self, m);
        return;
    }
    // View is world->eye, row vectors: rotation rows 0-2 are transposed, so the camera's
    // right axis in world space is column 0.
    g_right[0] = m[0]; g_right[1] = m[4]; g_right[2] = m[8];
    memcpy(g_lastView, m, sizeof(g_lastView));
    if (g_frameEye.eye >= 0) {
        QueueEyeTag(self, g_frameEye);
        alignas(16) float v[16], st[16];
        const float* src = m;
        double lockEye[3];
        // A new lock drives the camera only once it has been held for kStableDelayMs, as in FH5 and FH6: taking over in
        // the first moments after VR starts, while the world still streams in, crashed FH6 and left FH5's ground textures
        // blurry for the rest of that world (GitHub issue #8). Nothing seen in FH4; added there too, 2026-10-24.
        static uintptr_t* lockCar;
        static ULONGLONG lockMs;
        ULONGLONG nowMs = GetTickCount64();
        if (g_playerCar != lockCar) lockCar = g_playerCar, lockMs = nowMs;
        bool lockSettled = g_playerCar && nowMs - lockMs >= kStableDelayMs;
        {
            static bool wasSettled;
            if (lockSettled && !wasSettled && g_stableCam) Log("stable camera: lock held %u ms - stabilized pose on", kStableDelayMs);
            wasSettled = lockSettled;
        }
        // Hood view (FH4 2026-12-09: the hood jumped - the game's hood camera rides a spring of its own on the car body): the
        // cockpit's stable camera, the eye pinned to the car at its filtered place in it.
        if (g_inChase && !g_hoodCam) {
            // chase view: the game's own pose as it is; the car only for TAA / DLSS / the warp
            float c0[3], fwd[3] = {m[2], m[6], m[10]};
            for (int j = 0; j < 3; j++) c0[j] = -(m[12] * m[j * 4 + 0] + m[13] * m[j * 4 + 1] + m[14] * m[j * 4 + 2]);
            if (ChaseCarTrack(c0, fwd)) {
                XrSetFrameCar(g_carX);
                {   // the chase view as the first camera (2026-11-26): the car's id - its saved exposure - by its media name only (the
                    // eye-in-the-car id means nothing metres behind it)
                    const char* nm = PlayerCarName();
                    if (nm[0]) XrSetCar(g_offF, nm);
                }
                // the stable camera in the chase view too (FH4, GrayHorizon 2026-12-09: "can we apply that to the chase and bumper
                // cams too?"): the camera pinned behind the car at its filtered place relative to it, the game's yaw kept
                if (g_followCam && g_stableCam && lockSettled && g_ambN < 2 && StabilizeView(m, st, lockEye, true)) {
                    memcpy(g_lockEye, lockEye, sizeof(lockEye));
                    src = st;
                    g_lockValid = true;
                }
            }
        } else if (StabilizeView(m, st, lockEye)) {
            {   // car id: the car's media name, else where the game puts the eye in this car (not from the hood / bumper)
                const char* nm = PlayerCarName();
                if (nm[0] || !g_inChase) XrSetCar(g_offF, nm);
            }
            XrSetFrameCar(g_carX);          // DLSS: the cockpit moves with the car, not the world
            // not while several cars are still watched (AmbigStep): the game's own camera follows the player's car
            // until the watch knows which one that is (FH6: a stabilized pose on another car dragged the view along)
            if (g_stableCam && lockSettled && g_ambN < 2) {
                memcpy(g_lockEye, lockEye, sizeof(lockEye));
                src = st;
                g_lockValid = true;
            }
        }
        ApplyHeadPose(src, g_frameEye, v, g_eyeDelta);
        {
            const float b[9] = {src[0], src[1], src[2], src[4], src[5], src[6], src[8], src[9], src[10]};
            memcpy(g_baseRot, b, sizeof(b));
        }
        WidenCullCamera(v, g_frameEye.cullTan);
        g_sceneTanV = fmaxf(g_frameEye.tanU, g_frameEye.tanD);
        {
            // for temporal AA: the rotation the frame is rendered with (row vectors)
            const float rot[9] = {v[0], v[1], v[2], v[4], v[5], v[6], v[8], v[9], v[10]};
            XrSetFrameRotation(rot, g_near);
            memcpy(g_frameRot, rot, sizeof(g_frameRot));
        }
        memcpy(g_sentView, v, sizeof(g_sentView));
        o_SetView(self, v);
        return;
    }
    // The main view takes its eye position from SetPosition{High,Low}Precision (called
    // after this, same frame); the view matrix translation only feeds the mirrors. So eye
    // shifts go to the position setters and the mirrors stay mono.
    float eye = 0.f;
    if (g_testAfr) eye += (g_afrFrame++ & 1) ? 0.032f : -0.032f;
    if (g_testPosOnly) eye += 0.25f;
    g_eyeShift = eye;
    float shift = g_testOffset ? 0.25f : 0.f;                // view-matrix-only test
    if (shift == 0.f) {
        o_SetView(self, m);
        return;
    }
    alignas(16) float v[16];
    memcpy(v, m, sizeof(v));
    v[12] -= shift;                      // move the eye +shift along its own x axis
    o_SetView(self, v);
}

void __fastcall Hook_SetView(void* self, const float* m)
{
    static GhStackSlot slot = {"SetView", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetView(self, m);
    return HookBody_SetView(self, m);
}

// flat_fov_fit (2026-12-04, with menu_fit): on the flat screens (wheelspin, post-race rewards, car reveals) the game's
// camera keeps its vertical FOV, so in the tall VR-shaped picture it showed only the middle of what a 16:9 screen shows
// (Hor-). The camera is widened: the same width as on a
// 16:9 screen, more above and below, tan(v'/2) = tan(v/2) * (16/9) / aspect. scene diag, PostRaceTombola: main camera
// fov 32.3, aspect 1.087 -> 50.7.
bool g_flatFovFit = true;          // gh4vr.ini flat_fov_fit (default 1)
volatile LONG g_flatFovFitted;     // 5 s report
volatile float g_flatFovIn, g_flatFovOut;
float FlatFitFov(void* self, float fov)
{
    if (self != g_mainCam || !g_flatFovFit || !g_xrEnabled || !(fov > 1.f && fov < 120.f)) return fov;
    float sa = XrScreenAspect();
    if (!(sa > 0.2f && sa < (16.f / 9.f) * 0.99f) || !UiSceneMenu() || g_menuIn3D) return fov;
    float t = tanf(0.5f * fov * 0.01745329f) * (16.f / 9.f) / sa;
    float out = 2.f * atanf(t) * 57.29578f;
    if (out > 150.f) out = 150.f;
    g_flatFovIn = fov;
    g_flatFovOut = out;
    InterlockedIncrement(&g_flatFovFitted);
    return out;
}

__declspec(noinline) void __fastcall HookBody_SetFOV(void* self, float fov)
{
    Note(self, 'F');
    if (Active(self) && g_testFov) fov += 20.f;
    if (Active(self) && g_frameEye.eye >= 0)
        fov = 2.f * atanf(fmaxf(g_frameEye.tanU, g_frameEye.tanD)) * 57.29578f;
    else {
        SdNoteCam(self, fov, NAN);
        fov = FlatFitFov(self, fov);
    }
    o_SetFOV(self, fov);
}

void __fastcall Hook_SetFOV(void* self, float fov)
{
    static GhStackSlot slot = {"SetFOV", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetFOV(self, fov);
    return HookBody_SetFOV(self, fov);
}

// --- other cars (motion vectors for the upscaler) --------------------------------------------------
// Every car is a CCarPresentationDeferred like the player's. The worker lists those within 400 m of the eye; each
// frame the nearest ones go into the frame record (xrhook), and dxhook gives their pixels their own movement.
constexpr int kOcList = 96;
uintptr_t g_ocList[kOcList];               // matrix addresses (worker writes, game thread reads; under g_ocLock)
int g_ocListN;
SRWLOCK g_ocLock = SRWLOCK_INIT;
volatile LONG g_ocTracked, g_ocSent;       // report

#define GH_OC_ALIGN 8
#include "ghocscan.inc"   // the other-cars scan (shared)
#define GH_CPU_IN3D (g_frameEye.eye >= 0 && !g_flatView)   // driving in 3D (ghcpu.inc notes only then)
#include "ghcpu.inc"      // which cores the busy threads run on (shared)

bool OcRead(const void* p, void* out, size_t n)
{
    __try {
        memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Game thread, each stereo frame: the nearest other cars go into the frame record.
void SendOtherCars(const double* camPos, const float* rot)
{
    uintptr_t list[kOcList];
    int n = 0;
    // Forzavista / a 3D menu over the showroom (FH4, GrayHorizon 2026-12-10: the white box's lines tore - the warp moved "other
    // car" regions by their own motion): no other cars - the whole picture as world. Driving overlays keep them.
    bool showroom = g_vistaCam || (g_menuIn3D && !g_overlayNow);
    if (!showroom && TryAcquireSRWLockShared(&g_ocLock)) {
        n = g_ocListN;
        memcpy(list, g_ocList, sizeof(uintptr_t) * n);
        ReleaseSRWLockShared(&g_ocLock);
    }
    unsigned long long id[kOtherCars];
    float m[kOtherCars][16];
    float dist[kOtherCars];
    int k = 0;
    static unsigned long long tagId[kTagCars];   // (game thread only) every listed car, for the warp's name tags
    static float tagPU[kTagCars][6];
    int nt = 0;
    const uintptr_t own = reinterpret_cast<uintptr_t>(static_cast<uintptr_t*>(g_playerCar)) + CAR_XFORM;
    const uintptr_t v0 = g_base + RVA_CARPRES_VT1, v1 = g_base + RVA_CARPRES_VT2;
    const bool haveOwnX = g_playerCar != nullptr;   // g_carX holds the player's car this frame
    for (int i = 0; i < n; i++) {
        uintptr_t a = list[i];
        if (a == own) continue;
        struct { uintptr_t vt0, pad0, vt1, pad1[3]; float X[16]; } o;
        if (!OcRead(reinterpret_cast<void*>(a - 0x30), &o, sizeof(o)) || o.vt0 != v0 || o.vt1 != v1) continue;
        const float* X = o.X;
        if (X[15] != 1.f || X[3] != 0.f || X[7] != 0.f || X[11] != 0.f) continue;
        float l0 = X[0] * X[0] + X[1] * X[1] + X[2] * X[2], l2 = X[8] * X[8] + X[9] * X[9] + X[10] * X[10];
        float d01 = X[0] * X[4] + X[1] * X[5] + X[2] * X[6];
        if (!(fabsf(l0 - 1.f) < 0.02f && fabsf(l2 - 1.f) < 0.02f && fabsf(d01) < 0.02f)) continue;
        double dx = X[12] - camPos[0], dy = X[13] - camPos[1], dz = X[14] - camPos[2];
        float dd = float(dx * dx + dy * dy + dz * dz);
        if (dd < 0.25f) continue;
        // (2026-11-25) a second car object at the player's own car (a copy of it, or a ghosted car parked inside it): sent
        // as another car, its pass moved the road under and just behind the player's car with it (the own-car box
        // starts above the road in the chase view) - never another car within 1.5 m of the player's car origin
        if (haveOwnX) {
            float ox = X[12] - g_carX[12], oy = X[13] - g_carX[13], oz = X[14] - g_carX[14];
            if (ox * ox + oy * oy + oz * oz < 2.25f) continue;
        }
        if (nt < kTagCars) {
            tagId[nt] = a;
            for (int c = 0; c < 3; c++) tagPU[nt][c] = X[12 + c], tagPU[nt][3 + c] = X[4 + c];
            nt++;
        }
        if (!(dd < 250.f * 250.f)) continue;
        // behind the camera (more than a car's length): only when slots are left over
        if (float(dx * rot[2] + dy * rot[5] + dz * rot[8]) < -4.f) dd += 1e6f;
        int at = k < kOtherCars ? k : -1;          // keep the nearest
        if (at < 0) {
            int worst = 0;
            for (int j = 1; j < kOtherCars; j++)
                if (dist[j] > dist[worst]) worst = j;
            if (dd < dist[worst]) at = worst;
        } else {
            k++;
        }
        if (at >= 0) {
            id[at] = a;
            dist[at] = dd;
            memcpy(m[at], X, sizeof(float) * 16);
        }
    }
    XrSetFrameCars(k, id, m);
    XrSetFrameTagCars(nt, tagId, tagPU);
    g_ocTracked = n;
    g_ocSent = k;
}

// Camera position is also sent separately (camera-relative rendering); keep it in step
// with the shifted view or lighting/culling drift from the image.
// Bumper view, bumps (from FH4, GrayHorizon 2026-12-09: "keep an average height of the last 1/10 a second or so"): the camera's
// height (world y) goes to a line fitted through its heights over the last 0.1 s, taken at this moment - bumps flatten,
// a steady climb or drop is followed without lag. At most 6 cm off the game's height; restarted after a gap or a jump.
float g_hoodDy;   // this frame's offset, for SetPosLo too
double HoodSmoothY(double y)
{
    static double ts[96], ys[96];
    static int n;
    static LARGE_INTEGER f0, freq;
    static double maxDy;
    static long frames;
    static ULONGLONG logAt;
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq), f0 = c;
    double t = double(c.QuadPart - f0.QuadPart) / double(freq.QuadPart);
    if (n && (t - ts[n - 1] > 0.2 || fabs(y - ys[n - 1]) > 1.0)) n = 0;   // a gap (menu, another view) or a jump
    if (n == 96) memmove(ts, ts + 1, sizeof(double) * 95), memmove(ys, ys + 1, sizeof(double) * 95), n = 95;
    ts[n] = t, ys[n] = y, n++;
    int k = 0;
    while (k < n - 1 && t - ts[k] > 0.1) k++;
    if (k) memmove(ts, ts + k, sizeof(double) * (n - k)), memmove(ys, ys + k, sizeof(double) * (n - k)), n -= k;
    double dy = 0;
    if (n >= 4) {
        double tm = 0, ym = 0;
        for (int i = 0; i < n; i++) tm += ts[i], ym += ys[i];
        tm /= n, ym /= n;
        double sty = 0, stt = 0;
        for (int i = 0; i < n; i++) sty += (ts[i] - tm) * (ys[i] - ym), stt += (ts[i] - tm) * (ts[i] - tm);
        double fit = ym + (stt > 1e-12 ? sty / stt * (t - tm) : 0.0);
        dy = fit - y;
        dy = dy > 0.06 ? 0.06 : dy < -0.06 ? -0.06 : dy;
    }
    maxDy = fabs(dy) > maxDy ? fabs(dy) : maxDy;
    frames++;
    ULONGLONG now = GetTickCount64();
    if (!logAt) logAt = now;
    if (now - logAt >= 5000) {
        Log("bumper view: bump smoothing - height held up to %.1f cm off the game's over %ld frames (5s)", maxDy * 100.0, frames);
        logAt = now, maxDy = 0, frames = 0;
    }
    return dy;
}

__declspec(noinline) void __fastcall HookBody_SetPosHi(void* self, const void* p)
{
    Note(self, 'H');
    if (self == g_mainCam) memcpy(g_rawHi, p, sizeof(g_rawHi));
    bool head = g_frameEye.eye >= 0;
    if (!Active(self) || (g_eyeShift == 0.f && !head)) {
        o_SetPosHi(self, p);
        return;
    }
    // payload = double[4] {x, y, z, w=1}
    alignas(16) double d[4];
    memcpy(d, p, sizeof(d));
    float kh = (g_posMode == 2) ? 0.f : 1.f;   // F7: 0 both, 1 High only, 2 Low only
    if (g_lockValid && head)
        for (int k = 0; k < 3; k++) d[k] = g_lockEye[k];
    g_hoodDy = 0.f;
    if (head && g_inChase && g_hoodCam && g_hoodKind == 2 && !g_lockValid) {   // bumper: the bumps smoothed (also the base)
        g_hoodDy = float(HoodSmoothY(d[1]));
        d[1] += g_hoodDy;
    }
    const double base[3] = {d[0], d[1], d[2]};   // afr_warp: before the head offset
    for (int k = 0; k < 3; k++) d[k] += double(g_eyeShift) * g_right[k] + double(g_eyeDelta[k] * kh);
    if (head) {
        XrSetFramePosition(d);
        XrSetFrameBase(g_baseRot, base);
        SendOtherCars(d, g_frameRot);
    }
    if (g_markFix && head && MarkMoveReady(self)) {
        o_SetPosHi(self, p);
        QueueMarkMove(self, static_cast<const double*>(p), d);
        return;
    }
    o_SetPosHi(self, d);
}

void __fastcall Hook_SetPosHi(void* self, const void* p)
{
    static GhStackSlot slot = {"SetPosHi", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetPosHi(self, p);
    return HookBody_SetPosHi(self, p);
}

__declspec(noinline) void __fastcall HookBody_SetPosLo(void* self, const void* p)
{
    Note(self, 'L');
    if (self == g_mainCam) memcpy(g_rawLo, p, sizeof(g_rawLo));
    bool head = g_frameEye.eye >= 0;
    if (!Active(self) || (g_eyeShift == 0.f && !head)) {
        o_SetPosLo(self, p);
        return;
    }
    alignas(16) float f[4];
    memcpy(f, p, sizeof(f));
    float kl = (g_posMode == 1) ? 0.f : 1.f;
    if (g_lockValid && head)
        for (int k = 0; k < 3; k++) f[k] = float(g_lockEye[k]);
    for (int k = 0; k < 3; k++) f[k] += g_eyeShift * g_right[k] + g_eyeDelta[k] * kl;
    if (head && g_inChase && g_hoodCam && g_hoodKind == 2) f[1] += g_hoodDy;   // (HoodSmoothY, from SetPosHi)
    o_SetPosLo(self, f);
}

void __fastcall Hook_SetPosLo(void* self, const void* p)
{
    static GhStackSlot slot = {"SetPosLo", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetPosLo(self, p);
    return HookBody_SetPosLo(self, p);
}

// --- per-eye off-center frustum (F11) ---------------------------------------------------
// Each AFR frame renders exactly its eye's asymmetric FOV instead of one symmetric frustum
// covering both eyes (~29% fewer pixels across). The camera stays a normal perspective
// camera (type 0, built by the per-frame InitPerspectiveCamera(int), slot 0x68) whose
// symmetric FOV/aspect contain the eye's frustum, so culling and everything that expects a
// perspective camera keep working; right after the init we queue the eye's off-center
// matrices with the game's own setters, which on the render side are plain copies:
//   SetProjectionTransform (slot 0x180)            -> +0x60, normal depth
//   SetReverseDepthProjectionTransform (slot 0x188) -> +0xA0, reverse depth (rendering)
// Tried first (2026-09-23): the engine's off-center mode, SetRect(l,t,r,b on the near plane,
// slot 0xA8) + InitPerspectiveObliqueCamera (slot 0x70, sets type 1). Its reverse-depth
// builder (exe+0x390D450) gets near/far swapped (sx = 2*far/(r-l), ~500000x zoom), and in
// type 1 every other car disappears. Near/far come from SetZClip (slot 0x1C8), called
// earlier in the same push.
using fh3::SLOT_INIT_PERSP; using fh3::SLOT_SET_PROJ_T; using fh3::SLOT_SET_ZCLIP;
using fh3::RVA_EXPECT_INIT_PERSP; using fh3::RVA_EXPECT_SET_PROJ_T; using fh3::RVA_EXPECT_SET_ZCLIP;
using InitCamFn = void(__fastcall*)(void* self, int arg);
using SetZClipFn = void(__fastcall*)(void* self, float n, float f);
InitCamFn o_InitPersp;
SetMatrixFn o_SetProjT;
SetZClipFn o_SetZClip;
volatile LONG g_obliqueFrames;

// near_clip (gh3vr.ini, metres, re-read every 5 s): the main camera's near plane in VR. FH4's 0.20 m sliced the car body
// off when the head came close to a pillar or the door; 0.01 m showed no flicker anywhere (GrayHorizon, 2026-11-07, ported
// here). Set where the game sets it, so everything that reads depth agrees. 0 = the game's own.
__declspec(noinline) void __fastcall HookBody_SetZClip(void* self, float n, float f)
{
    if (self == g_mainCam && g_xrEnabled && g_frameEye.eye >= 0) {
        float nc = g_nearClip;
        if (nc > 0.005f && nc < n) n = nc;
    }
    if (self == g_mainCam && n > 0.f && f > n) g_near = n, g_far = f;
    o_SetZClip(self, n, f);
}

void __fastcall Hook_SetZClip(void* self, float n, float f)
{
    static GhStackSlot slot = {"SetZClip", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetZClip(self, n, f);
    return HookBody_SetZClip(self, n, f);
}

// Temporal AA (dxhook.cpp): sub-pixel camera jitter, Halton(2,3), a sequence per eye.
float Halton(int i, int b)
{
    float f = 1.f, r = 0.f;
    for (; i > 0; i /= b) {
        f /= float(b);
        r += f * float(i % b);
    }
    return r;
}

__declspec(noinline) void __fastcall HookPost_InitPersp(void* self, int arg)
{
    // Per-eye mode always writes the eye's own matrices; with temporal AA on, the wide
    // (symmetric) view is written here too, so it can carry the jitter.
    bool dlss = DlssActive();
    bool taa = TaaEnabled() || dlss;      // both need the jitter
    if (!((g_perEye || taa) && Active(self) && g_frameEye.eye >= 0)) return;
    const EyeRender& e = g_frameEye;
    float n = g_near, f = g_far;
    float w = e.tanL + e.tanR, h = e.tanU + e.tanD;
    // row vectors, w_clip = z (view z forward); x/y are the off-center terms in row 2
    alignas(16) float P[16] = {};
    P[0] = 2.f / w;
    P[5] = 2.f / h;
    P[8] = (e.tanL - e.tanR) / w;
    P[9] = (e.tanD - e.tanU) / h;
    if (taa) {
        static int seq[2];
        int i = (seq[e.eye & 1]++ % (dlss ? 32 : 8)) + 1;   // DLSS wants more phases when upscaling
        unsigned rw, rh;
        XrRenderSize(&rw, &rh);
        if (rw && rh) {
            float jx = (Halton(i, 2) - 0.5f) * 2.f / float(rw), jy = (Halton(i, 3) - 0.5f) * 2.f / float(rh);
            P[8] += jx;
            P[9] += jy;
            XrSetFrameJitter(jx, jy);
        }
    }
    P[11] = 1.f;
    alignas(16) float N[16];
    memcpy(N, P, sizeof(P));
    N[10] = f / (f - n);                   // normal depth, same far as the game's own
    N[14] = -n * f / (f - n);
    P[14] = n;                             // reverse depth, infinite far (as the game's +0xA0)
    o_SetProjT(self, N);
    o_SetProj(self, P);
    InterlockedIncrement(&g_obliqueFrames);
}

void __fastcall Hook_InitPersp(void* self, int arg)
{
    o_InitPersp(self, arg);   // the driver with only this small frame under it
    static GhStackSlot slot = {"InitPersp", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_InitPersp(self, arg);
}

__declspec(noinline) void __fastcall HookBody_SetProj(void* self, const float* m)
{
    {
        std::lock_guard<std::mutex> lk(g_mx);
        CamStats& s = g_stats[self];
        s.proj_calls++;
        memcpy(s.proj, m, sizeof(s.proj));
    }
    o_SetProj(self, m);
}

void __fastcall Hook_SetProj(void* self, const float* m)
{
    static GhStackSlot slot = {"SetProj", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetProj(self, m);
    return HookBody_SetProj(self, m);
}

__declspec(noinline) void __fastcall HookBody_SetInCockpit(void* self, uintptr_t arg)
{
    bool changed;
    {
        std::lock_guard<std::mutex> lk(g_mx);
        CamStats& s = g_stats[self];
        s.cockpit_calls++;
        changed = s.cockpit_arg != arg;
        s.cockpit_arg = arg;
    }
    if (changed) Log("SetCameraInCockpit(this=%p, arg=0x%llx)", self, (unsigned long long)arg);
    g_mainCam = self;
    g_inCockpit = (arg & 0xFF) != 0;
    // The game calls this with arg 1 on every frame of either driver view. Remember the wheel camera only
    // when the argument changes to 1 (entering from a hood, chase, or cinematic camera).
    if (g_inCockpit) NoteActiveCam(changed);
    else g_noWheelView = false;
    o_SetInCockpit(self, arg);
}

void __fastcall Hook_SetInCockpit(void* self, uintptr_t arg)
{
    static GhStackSlot slot = {"SetInCockpit", kGhStackNeed};
    if (GhStackLow(slot)) return o_SetInCockpit(self, arg);
    return HookBody_SetInCockpit(self, arg);
}

// --- per-slot call counters ------------------------------------------------------------
// Each untyped slot gets a 13-byte stub: `lock inc dword [counter]; jmp [orig]`.
// It touches no argument registers, so it is safe for setters whose signature we don't know.
constexpr size_t MAX_SLOTS = 512;
struct alignas(32) Thunk {
    uint8_t code[16];
    volatile LONG count;
    uint32_t pad;
    uintptr_t orig;
};
Thunk* g_thunks;
size_t g_nslots;

void* MakeThunk(size_t slot, uintptr_t orig)
{
    Thunk& t = g_thunks[slot];
    t.orig = orig;
    uint8_t* c = t.code;
    auto rel = [](const void* next, const void* target) {
        return static_cast<int32_t>(reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(next));
    };
    c[0] = 0xF0; c[1] = 0xFF; c[2] = 0x05;                    // lock inc dword ptr [rip+disp32]
    int32_t d1 = rel(c + 7, (const void*)&t.count);
    memcpy(c + 3, &d1, 4);
    c[7] = 0xFF; c[8] = 0x25;                                   // jmp qword ptr [rip+disp32]
    int32_t d2 = rel(c + 13, &t.orig);
    memcpy(c + 9, &d2, 4);
    c[13] = 0xCC; c[14] = 0xCC; c[15] = 0xCC;
    return c;
}

// --- vtable copy ---------------------------------------------------------------------
std::vector<uintptr_t> g_vtcopy;   // [COL ptr][slot0][slot1]...
uintptr_t* g_newvt;                 // points at slot0 inside g_vtcopy

bool InText(uintptr_t p) { return p >= g_base + 0x1000 && p < g_base + RVA_TEXT_END; }

// --- render camera: the zoom factor behind the game's detail distances --------------------------
// (ported from the FH6 / FH5 mods, 2026-10-08) The scene set-up asks the render camera (CPresentationCamera, the
// object at deferred camera + 8) for its zoom relative to a 60 deg view, tan(ref / 2) / tan(fov / 2), and scales
// detail distances by it. At a headset's FOV that is a fraction of the monitor's: other cars went to their simple
// models several times closer. The camera gets a private vtable copy whose zoom method answers for detail_fov
// instead - a heap write only, like the deferred camera's. FH4 v1.478.564.0: slot 0x90, FOV in degrees at +0x1B4.
using RcZoomFn = float(__fastcall*)(void* self, float refDeg);
RcZoomFn o_RcZoom;
uintptr_t g_rcObj, g_rcVtOrig;
size_t g_rcFovOff;
std::vector<uintptr_t> g_rcVtCopy;
float g_detailFovDeg = -1.f;       // ini detail_fov: -1 = auto (the game's own FOV for the view), 0 = off, else degrees
volatile LONG g_rcZoomCalls, g_rcZoomAll;
volatile float g_rcZoomLast, g_rcZoomGame;

bool RcRead(uintptr_t at, void* out, size_t n)
{
    __try {
        memcpy(out, reinterpret_cast<const void*>(at), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// --- weather particles: the previous view (see tools/patch_snow_fix.py) ---------------------------
using fh3::RVA_FXPM_VTABLE;
// FH3 (2026-10-28, tools/fxpm3.py + the writer at exe+0x233F4D1): current view +0x650, previous view +0x750 (FH4 +0x910 /
// +0xA10). As in FH4 each view's previous one comes from a per-view map, copied to +0xC8A00 and from there to +0x750;
// FH3's is a std::map (red-black tree, +0xC8CC8 = its head node; node: left +0, parent +8, right +0x10, is-nil byte
// +0x19, view id +0x20, view +0x30), where FH4 has a hash map. (+0xAB0 / +0xAF0 also hold the main view, but are never
// read back - rewriting those did nothing.)
constexpr size_t FXPM_VIEW = 0x650, FXPM_PREV_VIEW = 0x750;
constexpr size_t FXPM_PREV_MAP = 0xC8CC8;
uintptr_t volatile g_fxPm;                 // the game's FXParticleManager (found by the object scan)
volatile LONG g_snowFix = 1;               // gh3vr.ini snow_fix
volatile LONG g_snowBusy, g_snowWrites, g_snowCuts, g_snowFrames;

// One entry of the manager's map (one view id): the views the game stored there, newest first.
struct SnowView {
    uintptr_t node;
    unsigned key;
    int have;
    float h[4][16];
    float wrote[16];
};

void SnowFix()
{
    uintptr_t pm = g_fxPm;
    LONG mode = g_snowFix;
    if (!pm || !mode || !(g_wideFov > 0.f) || InterlockedExchange(&g_snowBusy, 1)) return;
    __try {
        if (*reinterpret_cast<uintptr_t*>(pm) != g_base + RVA_FXPM_VTABLE) {
            g_fxPm = 0;
        } else {
            static SnowView sv[4];
            // the map's nodes (a few views: main, mirror ...), walked from the root with a small stack
            uintptr_t head = *reinterpret_cast<uintptr_t*>(pm + FXPM_PREV_MAP), nodes[16];
            int nn = 0, sp = 0;
            uintptr_t stack[16];
            if (head) stack[sp++] = *reinterpret_cast<uintptr_t*>(head + 8);   // the root
            while (sp && nn < 16) {
                uintptr_t n = stack[--sp];
                if (!n || n == head || *reinterpret_cast<uint8_t*>(n + 0x19)) continue;
                nodes[nn++] = n;
                if (sp < 15) stack[sp++] = *reinterpret_cast<uintptr_t*>(n);
                if (sp < 15) stack[sp++] = *reinterpret_cast<uintptr_t*>(n + 0x10);
            }
            for (int k = 0; k < nn; k++) {
                uintptr_t n = nodes[k];
                float* v = reinterpret_cast<float*>(n + 0x30);
                unsigned key = *reinterpret_cast<unsigned*>(n + 0x20);
                SnowView* s = nullptr;
                for (auto& x : sv)
                    if (x.node == n && x.key == key) s = &x;
                if (!s) {
                    for (auto& x : sv)
                        if (!s && !x.node) s = &x;
                    if (!s) s = &sv[key & 3];
                    memset(s, 0, sizeof(*s));
                    s->node = n;
                    s->key = key;
                }
                if (memcmp(v, s->wrote, sizeof(s->wrote)) && memcmp(v, s->h[0], sizeof(s->h[0]))) {
                    // the game stored this frame's view here
                    memmove(s->h[1], s->h[0], sizeof(s->h[0]) * 3);
                    memcpy(s->h[0], v, sizeof(s->h[0]));
                    if (s->have < 4) s->have++;
                    InterlockedIncrement(&g_snowFrames);
                }
                if (s->have < 3) continue;
                // a view drawn for the two eyes in turn: the last view points elsewhere, the one before it the same way
                const float (*h)[16] = s->h;
                float d01 = h[0][2] * h[1][2] + h[0][6] * h[1][6] + h[0][10] * h[1][10];
                float d02 = h[0][2] * h[2][2] + h[0][6] * h[2][6] + h[0][10] * h[2][10];
                if (!(d01 < 0.9995f && d02 > 0.995f && d02 > d01)) continue;
                // the coming frame is the other eye (h1's): what it had one frame ago
                float want[16];
                memcpy(want, h[1], sizeof(want));
                if (mode == 1 && s->have >= 4) {
                    float dotF = h[1][2] * h[3][2] + h[1][6] * h[3][6] + h[1][10] * h[3][10];
                    float dotR = h[1][0] * h[3][0] + h[1][4] * h[3][4] + h[1][8] * h[3][8];
                    if (dotF > 0.995f && dotR > 0.995f) {
                        for (int i = 0; i < 16; i++) want[i] = h[1][i] + 0.5f * (h[1][i] - h[3][i]);
                    } else {
                        InterlockedIncrement(&g_snowCuts);
                    }
                }
                if (memcmp(v, want, sizeof(want))) {
                    memcpy(v, want, sizeof(want));
                    memcpy(s->wrote, want, sizeof(s->wrote));
                    InterlockedIncrement(&g_snowWrites);
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_fxPm = 0;
    }
    InterlockedExchange(&g_snowBusy, 0);
}

__declspec(noinline) float __fastcall HookBody_RcZoom(void* self, float refDeg)
{
    float z = o_RcZoom(self, refDeg);
    SnowFix();
    InterlockedIncrement(&g_rcZoomAll);
    // (g_wideFov > 0 = VR cockpit view. Not g_frameEye.eye: in FH4 that is -1 at the time most of these calls come,
    // 2026-10-08: 1100 calls/s and none answered)
    if (g_detailFovDeg == 0.f || !g_xrEnabled || !(g_wideFov > 0.f)) return z;
    float own = *reinterpret_cast<float*>(static_cast<uint8_t*>(self) + g_rcFovOff);
    float want = g_detailFovDeg > 0.f ? g_detailFovDeg : g_gameFovDeg;
    if (!(own > 1.f && own < 179.f) || !(want >= 20.f) || want >= own) return z;
    float out = z * tanf(own * 0.0087266463f) / tanf(want * 0.0087266463f);
    g_rcZoomGame = z;
    g_rcZoomLast = out;
    InterlockedIncrement(&g_rcZoomCalls);
    return out;
}

float __fastcall Hook_RcZoom(void* self, float refDeg)
{
    static GhStackSlot slot = {"RcZoom", kGhStackNeed};
    if (GhStackLow(slot)) return o_RcZoom(self, refDeg);
    return HookBody_RcZoom(self, refDeg);
}

// float Zoom(this, float refDeg): reads a float at [rcx + disp32], scales xmm1 by a constant, calls the same
// function twice (tanf), divides, returns - all within 0x70 bytes.
bool RcLooksLikeZoom(uintptr_t fn, size_t* fovOff)
{
    unsigned char c[0x70];
    if (!InText(fn) || !RcRead(fn, c, sizeof(c))) return false;
    size_t end = 0, off = 0;
    for (size_t i = 0x10; i < sizeof(c) && !end; i++)
        if (c[i] == 0xC3) end = i;
    if (!end) return false;
    bool div = false, mulArg = false;
    uintptr_t calls[4];
    int nCalls = 0;
    for (size_t i = 0; i + 8 < end; i++) {
        if (c[i] == 0xF3) {
            size_t k = i + 1;
            if ((c[k] & 0xF0) == 0x40) k++;
            if (c[k] == 0x0F && c[k + 1] == 0x10 && (c[k + 2] & 0xC7) == 0x81 && !off) {   // movss xmmN, [rcx + disp32]
                DWORD d;
                memcpy(&d, c + k + 3, 4);
                if (d >= 0x80 && d < 0x800) off = d;
            }
            if (c[k] == 0x0F && c[k + 1] == 0x5E) div = true;                              // divss
            if (c[i + 1] == 0x0F && c[i + 2] == 0x59 && c[i + 3] == 0x0D) mulArg = true;     // mulss xmm1, [rip + ..]
        }
        if (c[i] == 0xE8 && nCalls < 4) {
            int rel;
            memcpy(&rel, c + i + 1, 4);
            uintptr_t t = fn + i + 5 + rel;
            if (InText(t)) calls[nCalls++] = t;
        }
    }
    bool twice = false;
    for (int a = 0; a < nCalls; a++)
        for (int b = a + 1; b < nCalls; b++)
            if (calls[a] == calls[b]) twice = true;
    if (!off || !div || !mulArg || !twice) return false;
    *fovOff = off;
    return true;
}

// The game's render command queue, read from one of the camera's own setters, SetFOV (2026-10-31, as in FH5 and FH6):
//   call allocator(proxy) / mov edx, size / call alloc / lea rcx, [command vtable] / ... / call queue
// where proxy = camera - 0x10 and the target (render camera) = [camera + 8].
uintptr_t g_cmdAllocator, g_cmdAlloc, g_cmdQueue, g_cmdVt;
unsigned g_cmdSize;

void FindCmdQueue(uintptr_t fn)
{
    unsigned char b[0x100];
    if (g_cmdQueue || !InText(fn) || !RcRead(fn, b, sizeof(b))) return;
    uintptr_t calls[3] = {};
    int nc = 0;
    uintptr_t lea = 0;
    unsigned size = 0;
    for (int i = 0; i + 7 <= int(sizeof(b)) && nc < 3; i++) {
        if (b[i] == 0xC3) break;
        int32_t rel;
        if (b[i] == 0xE8) {
            memcpy(&rel, b + i + 1, 4);
            calls[nc++] = fn + i + 5 + rel;
            i += 4;
        } else if (b[i] == 0xBA && nc == 1 && !size) {
            memcpy(&size, b + i + 1, 4);
            i += 4;
        } else if (b[i] == 0x48 && b[i + 1] == 0x8D && b[i + 2] == 0x0D && nc == 2 && !lea) {
            memcpy(&rel, b + i + 3, 4);
            lea = fn + i + 7 + rel;
            i += 6;
        }
    }
    uintptr_t dtor = 0;
    if (nc != 3 || !InText(calls[0]) || !InText(calls[1]) || !InText(calls[2]) || size != 0x10 || !lea ||
        !RcRead(lea, &dtor, 8) || !InText(dtor)) {
        Log("eye tag: the camera's SetFOV (exe+0x%llx) is not as expected (%d calls, size 0x%x) - the queue guard stays on its own",
            (unsigned long long)(fn - g_base), nc, size);
        return;
    }
    g_cmdAllocator = calls[0], g_cmdAlloc = calls[1], g_cmdVt = lea, g_cmdSize = size;
    g_cmdQueue = calls[2];
    Log("eye tag: render command queue found (allocator exe+0x%llx, alloc exe+0x%llx, queue exe+0x%llx, command exe+0x%llx size 0x%x)",
        (unsigned long long)(calls[0] - g_base), (unsigned long long)(calls[1] - g_base), (unsigned long long)(calls[2] - g_base),
        (unsigned long long)(lea - g_base), size);
}

void EyeTagHandler(void* cam, void* cmd)   // render thread, called by the game's queue
{
    auto* c = reinterpret_cast<uint8_t*>(cmd);
    XrRenderTag(*reinterpret_cast<unsigned*>(c + 8), *reinterpret_cast<int*>(c + 12));
}

// The eye tag guard's command (xrhook, g_rtTag): it does nothing but name its frame, as it comes off the game's queue.
void QueueEyeTag(void* self, const EyeRender& e)
{
    if (!g_cmdQueue) return;
    auto* s8 = reinterpret_cast<uint8_t*>(self);
    void* proxy = s8 - 0x10;
    void* target = *reinterpret_cast<void**>(s8 + 8);
    if (!target) return;
    void* alloc = reinterpret_cast<void*(__fastcall*)(void*)>(g_cmdAllocator)(proxy);
    auto* cmd = reinterpret_cast<uintptr_t*>(reinterpret_cast<void*(__fastcall*)(void*, unsigned)>(g_cmdAlloc)(alloc, g_cmdSize));
    if (!cmd) return;
    memset(cmd + 1, 0, g_cmdSize - 8);
    reinterpret_cast<unsigned*>(cmd + 1)[0] = e.frameNo;
    reinterpret_cast<int*>(cmd + 1)[1] = e.eye;
    cmd[0] = g_cmdVt;
    reinterpret_cast<void(__fastcall*)(void*, void*, void*, unsigned, void*, unsigned char)>(g_cmdQueue)(
        proxy, reinterpret_cast<void*>(&EyeTagHandler), target, g_cmdSize, cmd, 1);
}

// mark_fix: after the game's own position command, the render camera's copies of the game position become the eye's.
// The copies are found by value: three doubles in a row equal to the position handed on (+0x130 in FH4 and FH3), and a
// view whose rotation is the one handed on, its translation rebuilt for the eye (the position alone left the marks
// following the head).
struct MarkMove { double raw[3], eye[3]; float view[16]; };
MarkMove g_markRing[64];
volatile LONG g_markSeq;
void MarkMoveHandler(void* cam, void* cmd)   // render thread, called by the game's queue
{
    auto* c = reinterpret_cast<uint8_t*>(cam);
    const MarkMove& m = g_markRing[*reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(cmd) + 8) & 63];
    int nd = 0, nv = 0;
    size_t offD = 0, offV = 0;
    for (size_t off = 0; off + 24 <= 0x300; off += 8) {
        double* q = reinterpret_cast<double*>(c + off);
        if (q[0] == m.raw[0] && q[1] == m.raw[1] && q[2] == m.raw[2]) {
            q[0] = m.eye[0], q[1] = m.eye[1], q[2] = m.eye[2];
            if (!nd++) offD = off;
            off += 16;
        }
    }
    {
        for (size_t off = 0; off + 64 <= 0x300; off += 4) {
            float* v = reinterpret_cast<float*>(c + off);
            bool same = true;
            for (int r = 0; r < 3 && same; r++)
                for (int k = 0; k < 3; k++) same &= v[4 * r + k] == m.view[4 * r + k];
            if (!same || fabsf(m.view[0]) + fabsf(m.view[1]) + fabsf(m.view[2]) < 0.5f) continue;
            for (int j = 0; j < 3; j++) v[12 + j] = -float(m.eye[0] * v[j] + m.eye[1] * v[4 + j] + m.eye[2] * v[8 + j]);
            if (!nv++) offV = off;
            off += 60;
        }
    }
    // the first frames, and whenever what was found changes (a frame with nothing found is drawn from the game position)
    static int wasD = -1, wasV = -1;
    static LONG said;
    if ((nd != wasD || nv != wasV) && InterlockedIncrement(&said) <= 20) {
        wasD = nd, wasV = nv;
        Log("mark fix: render camera %p: %d position cop%s moved (first at +0x%zx), %d view%s (first at +0x%zx), move %+.3f %+.3f %+.3f", cam, nd,
            nd == 1 ? "y" : "ies", offD, nv, nv == 1 ? "" : "s", offV, m.eye[0] - m.raw[0], m.eye[1] - m.raw[1], m.eye[2] - m.raw[2]);
    }
}
bool MarkMoveReady(void* self)
{
    return g_cmdQueue && *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(self) + 8);
}
void QueueMarkMove(void* self, const double* raw, const double* eye)
{
    if (!g_cmdQueue) return;
    auto* s8 = reinterpret_cast<uint8_t*>(self);
    void* proxy = s8 - 0x10;
    void* target = *reinterpret_cast<void**>(s8 + 8);
    if (!target) return;
    int i = int(InterlockedIncrement(&g_markSeq)) & 63;
    for (int k = 0; k < 3; k++) g_markRing[i].raw[k] = raw[k], g_markRing[i].eye[k] = eye[k];
    memcpy(g_markRing[i].view, g_sentView, sizeof(g_sentView));
    void* alloc = reinterpret_cast<void*(__fastcall*)(void*)>(g_cmdAllocator)(proxy);
    auto* cmd = reinterpret_cast<uintptr_t*>(reinterpret_cast<void*(__fastcall*)(void*, unsigned)>(g_cmdAlloc)(alloc, g_cmdSize));
    if (!cmd) return;
    memset(cmd + 1, 0, g_cmdSize - 8);
    *reinterpret_cast<int*>(cmd + 1) = i;
    cmd[0] = g_cmdVt;
    reinterpret_cast<void(__fastcall*)(void*, void*, void*, unsigned, void*, unsigned char)>(g_cmdQueue)(
        proxy, reinterpret_cast<void*>(&MarkMoveHandler), target, g_cmdSize, cmd, 1);
}

void RenderCamHookCheck(uintptr_t pc)
{
    uintptr_t rc = 0, v = 0;
    if (!pc || !RcRead(pc + 8, &rc, 8) || rc < 0x10000 || !RcRead(rc, &v, 8)) return;
    if (!g_rcVtCopy.empty() && v == reinterpret_cast<uintptr_t>(&g_rcVtCopy[1])) return;   // already ours
    static uintptr_t tried;
    if (tried == rc) return;
    tried = rc;
    uintptr_t probe = 0;
    if (v < g_base || v >= g_base + 0x10000000 || !RcRead(v, &probe, 8) || !InText(probe)) {
        Log("render camera %p (deferred camera + 8): no vtable in the game image - detail_fov unavailable", (void*)rc);
        return;
    }
    auto* vt = reinterpret_cast<uintptr_t*>(v);
    size_t n = 0;
    while (n < 400 && InText(vt[n])) n++;
    size_t slot = 0, fovOff = 0, found = 0;
    for (size_t i = 0; i < n && i < 128; i++) {
        size_t o = 0;
        if (RcLooksLikeZoom(vt[i], &o)) {
            if (!found) slot = i, fovOff = o;
            found++;
        }
    }
    float fovNow = 0.f;
    if (found) RcRead(rc + fovOff, &fovNow, 4);
    if (found != 1 || !(fovNow > 5.f && fovNow < 179.f)) {
        Log("render camera %p: vtable exe+0x%llx (%zu slots): %zu zoom-like methods (first: slot 0x%zx, fov at +0x%zx = %.2f) - "
            "detail_fov unavailable", (void*)rc, (unsigned long long)(v - g_base), n, found, slot * 8, fovOff, fovNow);
        return;
    }
    g_rcVtCopy.assign(vt - 1, vt + n);
    g_rcVtOrig = v;
    g_rcFovOff = fovOff;
    o_RcZoom = reinterpret_cast<RcZoomFn>(vt[slot]);
    g_rcVtCopy[1 + slot] = reinterpret_cast<uintptr_t>(&Hook_RcZoom);
    g_rcObj = rc;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(rc), LONG64(reinterpret_cast<uintptr_t>(&g_rcVtCopy[1])));
    tried = 0;
    Log("render camera %p hooked (vtable exe+0x%llx, %zu slots; zoom method slot 0x%zx = exe+0x%llx, FOV at +0x%zx = %.2f deg): detail distances for %s",
        (void*)rc, (unsigned long long)(v - g_base), n, slot * 8, (unsigned long long)(reinterpret_cast<uintptr_t>(o_RcZoom) - g_base), fovOff, fovNow,
        g_detailFovDeg == 0.f ? "the headset's FOV (detail_fov=0)" : g_detailFovDeg > 0.f ? "detail_fov degrees" : "the game's own FOV (detail_fov=auto)");
}

// --- per-eye HUD (with F11) ---------------------------------------------------------------
// The UI (UIRenderer, one instance, vtable exe+0x5C7ED70) keeps a matrix stack: vslot 0x60
// (exe+0x3E0A390) builds the base perspective into +0x3A0 (current) and +0x430 (copy), vslot
// 0x20 multiplies element transforms onto it, 0x28 pops. Drivatar names and on-screen
// messages all go through it (a write test on its x offset made them flicker). A column
// operation on the base (x' = a*x + b*w) survives the later left-multiplies, so the HUD
// shift is applied once, right after vslot 0x60 builds it.
using fh3::RVA_UIRENDERER_VTABLE; using fh3::UI_SLOT_SET_PERSP; using fh3::RVA_EXPECT_UI_SET_PERSP;
// the two matrices vslot 0x60 leaves behind (base, and the top of the transform stack): FH4 +0x3A0 / +0x430,
// FH3 +0x470 / +0x500 - FH3's slot 0x60 stores its helper's result at both, the same 0x90 apart
constexpr size_t UI_MAT_BASE = 0x470, UI_MAT_TOP = 0x500;
using UiSetPerspFn = void(__fastcall*)(void* self, float a, float b, float c, float d);
UiSetPerspFn o_UiSetPersp;
std::vector<uintptr_t> g_uiVtcopy;
uintptr_t* g_uiNewvt;
uintptr_t* volatile g_uiRenderer;
// gh3vr.ini hud_vtable_patch (default 1): the hook goes into the game's own UIRenderer vtable, so every
// instance calls it wherever it lives. The per-object swap (0) only reached the real one where the heap
// and thread stacks sit low (bottom-up ASLR off, as on the PC this was made on); with Windows' default
// ASLR the scan found a copy on a thread stack that the game keeps rebuilding, and no HUD reached the
// headset (GitHub #7, 2026-10-21).
volatile bool g_uiPatched;
// F7 cycles which frame's eye the UI thread's builds use (the UI base projection is built
// ~5x per frame: 2 on the game thread, 3 on a UI worker thread):
//   0 off, 1 all use the game thread's current frame, 2 worker uses the oldest queued frame,
//   3 worker uses the opposite eye of the game thread's frame
// g_hudMode / g_hudShift live in xrhook.cpp (the HUD panels need them too). Shift 1.0 is the
// exact mapping for things far away: drivatar names and markers are part of this UI, and the
// earlier 1.12 (tuned by eye for the speedo, 2026-09-23) doubled distant names (2026-09-28).
// gh3vr.ini hud_shift. Old note: shift 1.12 was
// dialled in by eye on the Crystal (2026-09-23).
volatile bool g_hudFix = true;               // (unused toggle kept for the log line)
volatile LONG g_uiCalls, g_uiAdjusted, g_uiGameThread;

void AdjustUiMatrix(float* m, float a, float b)
{
    for (int r = 0; r < 4; r++) m[r * 4 + 0] = a * m[r * 4 + 0] + b * m[r * 4 + 3];
}

// vslot 0x60 args (from its code): aspect, vertical FOV in degrees, near, far. The same
// renderer also draws in-car digital displays (e.g. the 2018 Durango SRT cluster) into their
// own render targets; shifting those scrambles them (half the screen, left/right swapped).
// Only UI drawn for the game screen (aspect == settings aspect) gets the per-eye shift.
volatile float g_uiOtherAspect;           // last non-screen aspect seen (log)
volatile LONG g_uiSkipped;
// Menus in a picture narrower than 16:9 (canted per-eye: taller than wide, 0.75 - 0.80 untrimmed): FH4 lays its menus
// out on a 16:9 canvas fitted to the screen's height, so their sides were cut off (a Quest 3 player, 2026-10-23; a
// 20 / 20 trim made the picture wide enough but left black bands in the headset). The flat UI is shrunk to the picture's
// width instead: the whole menu, centred, with room above and below. Driving is left as it was.
// gh3vr.ini menu_fit (default 0 since the same day). 2026-12-04: the wide flat-screen camera (flat_fov_fit) alone made the
// wheelspins, super wheelspin and post-race screens whole - GrayHorizon: menu_fit is not needed at all.
constexpr float kMenuAspect = 16.f / 9.f;
volatile LONG g_uiMenuFit;
bool g_menuFit;


__declspec(noinline) void __fastcall HookPost_UiSetPersp(void* self, float a, float b, float c, float d)
{
    DxMarkUi(a, b);
    InterlockedIncrement(&g_uiCalls);
    float screenAspect = XrScreenAspect();
    // FH3 lays its whole UI out at 16:9, whatever the picture's shape (aspect 1.778 on an 11520x2160 or a canted
    // 4504x2632 picture, 2026-10-28): 16:9 counts as the screen's UI too (in-car displays use other shapes)
    if (screenAspect > 0.f && fabsf(a - screenAspect) > 0.01f * screenAspect && fabsf(a - 16.f / 9.f) > 0.01f * 16.f / 9.f) {
        g_uiOtherAspect = a;
        InterlockedIncrement(&g_uiSkipped);
        SdNoteUi(self, a, b, false);
        return;
    }
    if (g_menuFit && b < 1.f && screenAspect > 0.2f && screenAspect < kMenuAspect * 0.99f && UiSceneMenu() && !g_menuIn3D) {   // a menu in a picture narrower than 16:9
        float k = screenAspect / kMenuAspect;
        auto* mb = reinterpret_cast<uint8_t*>(self);
        for (size_t off : {UI_MAT_BASE, UI_MAT_TOP}) {
            float* m = reinterpret_cast<float*>(mb + off);
            for (int r = 0; r < 4; r++) m[r * 4 + 0] *= k, m[r * 4 + 1] *= k;   // x and y alike: the menu keeps its shape
        }
        InterlockedIncrement(&g_uiMenuFit);
        SdNoteUi(self, a, b, true);
        return;
    }
    SdNoteUi(self, a, b, false);
    // a menu in 3D (menu_view): it goes on a screen of its own (xrhook HudQuadRecord), the HUD layer as the picture - its
    // 16:9 canvas fitted to the layer's width (as menu_fit), so all of it is on that screen.
    if (b < 1.f && g_menuQuadNow && screenAspect > 0.2f && screenAspect < kMenuAspect) {
        float k = screenAspect / kMenuAspect;
        auto* mb = reinterpret_cast<uint8_t*>(self);
        for (size_t off : {UI_MAT_BASE, UI_MAT_TOP}) {
            float* m = reinterpret_cast<float*>(mb + off);
            for (int r = 0; r < 4; r++) m[r * 4 + 0] *= k, m[r * 4 + 1] *= k;
        }
        InterlockedIncrement(&g_uiMenu3DFit);
    }
    // hud_layer: the flat HUD (fov 0.5) goes into our own texture unshifted; the shift is applied
    // when that is laid over the eye image (xrhook). The world-space UI (fov 2.3) is shifted here.
    // FH3: markers and name tags mostly come with the game camera's own FOV (0.9, not 2.3), a world phase too: they were
    // left as they were and stood 1.75x too far from the middle of the picture (screenshots 2026-10-30)
    bool worldUi = g_perEye && g_canted && UiWorldPhase(b);
    if (b < 1.f && !worldUi && DxHudLayerLive() && UiRedirectWanted()) return;
    // canted: the world-space UI (markers, name tags) is placed by the game with this eye's own
    // camera and field of view - any shift would pull the two eyes' copies apart (FH5, 2026-10-05)
    // It does need scaling: the game works out where a marker goes with its gameplay camera, whose
    // FOV is the wide cull FOV at the settings aspect - drawn as it is, a marker sat at 0.70 of its
    // true angle from the eye's axis and slid over the scene as the head turned (capture
    // 2026-10-05 22:38: a far marker's two eye directions agree only at scale 0.70 = tanH /
    // (tanWide * aspect)).
    if (worldUi) {
        EyeRender ce = g_frameEye;
        float wide = g_wideFov;
        if (ce.eye < 0 || !g_cullFov || wide <= 0.f || ce.tanL <= 0.f || ce.tanU + ce.tanD <= 0.f) return;
        float tw = tanf(0.5f * b), ax = tw * screenAspect / (0.5f * (ce.tanL + ce.tanR)), ay = tw / (0.5f * (ce.tanU + ce.tanD));   // b: the FOV this phase came with
        float by = (ce.tanD - ce.tanU) / (ce.tanU + ce.tanD);   // trim_top / trim_bottom: an off-centre picture
        float bx = (ce.tanL - ce.tanR) / (ce.tanL + ce.tanR);   // trim_inner / trim_outer: off-centre sideways (0 untrimmed)
        auto* ub = reinterpret_cast<uint8_t*>(self);
        for (size_t off : {UI_MAT_BASE, UI_MAT_TOP}) {
            float* m = reinterpret_cast<float*>(ub + off);
            for (int r = 0; r < 4; r++) m[r * 4 + 0] = ax * m[r * 4 + 0] + bx * m[r * 4 + 3], m[r * 4 + 1] = ay * m[r * 4 + 1] + by * m[r * 4 + 3];
        }
        InterlockedIncrement(&g_uiAdjusted);
        return;
    }
    int mode = g_hudMode;
    EyeRender e = g_frameEye;
    bool perEyeShift = g_perEye && mode != 0;
    if (!perEyeShift && e.hudDepthB == 0.f) return;
    if (GetCurrentThreadId() == g_gameTid) {
        InterlockedIncrement(&g_uiGameThread);
    } else if (mode == 2) {
        if (!XrPeekRenderFrame(&e)) return;
    } else if (mode == 3) {
        e.hudB = -e.hudB;               // the other eye (the Crystal's eyes are mirror images)
    }
    if (perEyeShift) {
        e.hudB *= g_hudShift;
    } else {
        e.hudA = 1.f;
        e.hudB = 0.f;
    }
    e.hudB += e.hudDepthB;              // HUD depth (both modes)
    if (e.eye < 0 || (e.hudA == 1.f && e.hudB == 0.f)) return;
    auto* base = reinterpret_cast<uint8_t*>(self);
    AdjustUiMatrix(reinterpret_cast<float*>(base + UI_MAT_BASE), e.hudA, e.hudB);
    AdjustUiMatrix(reinterpret_cast<float*>(base + UI_MAT_TOP), e.hudA, e.hudB);
    InterlockedIncrement(&g_uiAdjusted);
}

void __fastcall Hook_UiSetPersp(void* self, float a, float b, float c, float d)
{
    o_UiSetPersp(self, a, b, c, d);   // the driver with only this small frame under it
    static GhStackSlot slot = {"UiSetPersp", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_UiSetPersp(self, a, b, c, d);
}

bool BuildUiVtable()
{
    auto* orig = reinterpret_cast<uintptr_t*>(g_base + RVA_UIRENDERER_VTABLE);
    size_t n = 0;
    while (n < 512 && InText(orig[n])) n++;
    if (n <= UI_SLOT_SET_PERSP || orig[UI_SLOT_SET_PERSP] - g_base != RVA_EXPECT_UI_SET_PERSP) {
        Log("UIRenderer vtable check failed (%zu slots) - HUD fix off", n);
        return false;
    }
    g_uiVtcopy.assign(orig - 1, orig + n);
    g_uiNewvt = g_uiVtcopy.data() + 1;
    o_UiSetPersp = reinterpret_cast<UiSetPerspFn>(orig[UI_SLOT_SET_PERSP]);
    g_uiNewvt[UI_SLOT_SET_PERSP] = reinterpret_cast<uintptr_t>(&Hook_UiSetPersp);
    Log("UIRenderer vtable copied: %zu slots", n);
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    if (GetPrivateProfileIntW(L"settings", L"hud_vtable_patch", 1, ini)) {
        uintptr_t* slot = orig + UI_SLOT_SET_PERSP;
        DWORD old;
        if (VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) {
            InterlockedExchangePointer(reinterpret_cast<void**>(slot), reinterpret_cast<void*>(&Hook_UiSetPersp));
            VirtualProtect(slot, sizeof(*slot), old, &old);
            g_uiPatched = true;
            Log("UIRenderer: HUD hook in the game's own vtable (every instance; hud_vtable_patch=0 = per object)");
        } else {
            Log("UIRenderer: the game's vtable is not writable (error %lu) - hooked per object", GetLastError());
        }
    }
    return true;
}

bool BuildSplitViewVtable()
{
    auto* orig = reinterpret_cast<uintptr_t*>(g_base + RVA_SPLITVIEW_VTABLE);
    size_t n = 0;
    while (n < 512 && InText(orig[n])) n++;
    if (n <= SV_SLOT_SCENECAM || orig[SV_SLOT_SCENECAM] - g_base != RVA_EXPECT_SV_SCENECAM) {
        Log("SplitView vtable check failed (%zu slots) - scene camera not hooked (far scenery comes in late in canted mode)", n);
        return false;
    }
    g_svVtcopy.assign(orig - 1, orig + n);
    g_svNewvt = g_svVtcopy.data() + 1;
    o_ViewSceneCam = reinterpret_cast<ViewSceneCamFn>(orig[SV_SLOT_SCENECAM]);
    g_svNewvt[SV_SLOT_SCENECAM] = reinterpret_cast<uintptr_t>(&Hook_ViewSceneCam);
    Log("SplitView vtable copied: %zu slots", n);
    uintptr_t* slot = orig + SV_SLOT_SCENECAM;
    DWORD old;
    if (VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) {
        InterlockedExchangePointer(reinterpret_cast<void**>(slot), reinterpret_cast<void*>(&Hook_ViewSceneCam));
        VirtualProtect(slot, sizeof(*slot), old, &old);
        g_svPatched = true;
        Log("SplitView: scene camera hook in the game's own vtable (every instance)");
    } else {
        Log("SplitView: the game's vtable is not writable (error %lu) - hooked per object", GetLastError());
    }
    return true;
}

bool BuildMultiCamVtable()
{
    auto* orig = reinterpret_cast<uintptr_t*>(g_base + RVA_MULTICAM_VTABLE);
    size_t n = 0;
    while (n < 512 && InText(orig[n])) n++;
    if (n <= MC_SLOT_GET_FOV || orig[MC_SLOT_GET_FOV] - g_base != RVA_EXPECT_MC_GET_FOV
        || orig[MC_SLOT_GET_VIEW] - g_base != RVA_EXPECT_MC_GET_VIEW) {
        Log("ForzaMultiCam vtable check failed (%zu slots) - FOV getter not hooked", n);
        return false;
    }
    g_mcVtcopy.assign(orig - 1, orig + n);
    g_mcNewvt = g_mcVtcopy.data() + 1;
    o_McGetFov = reinterpret_cast<GetFovFn>(orig[MC_SLOT_GET_FOV]);
    FlareArm();
    g_mcNewvt[MC_SLOT_GET_FOV] = reinterpret_cast<uintptr_t>(&Hook_McGetFov);
    Log("ForzaMultiCam vtable copied: %zu slots", n);
    return true;
}

bool BuildVtable()
{
    auto* orig = reinterpret_cast<uintptr_t*>(g_base + RVA_DEFERRED_VTABLE);
    size_t n = 0;
    while (n < 512 && InText(orig[n])) n++;
    if (n <= SLOT_SET_REVDEPTH_PROJ) {
        Log("vtable too short (%zu slots) - not hooking", n);
        return false;
    }
    struct { size_t slot; uintptr_t expect; const char* name; } checks[] = {
        {SLOT_SET_IN_COCKPIT, RVA_EXPECT_IN_COCKPIT, "SetCameraInCockpit"},
        {SLOT_SET_VIEW, RVA_EXPECT_SET_VIEW, "SetViewTransform"},
        {SLOT_SET_REVDEPTH_PROJ, RVA_EXPECT_REVDEPTH, "SetReverseDepthProjectionTransform"},
        {SLOT_SET_FOV, RVA_EXPECT_FOV, "SetFOV"},
        {SLOT_SET_POS_LO, RVA_EXPECT_POS_LO, "SetPositionLowPrecision"},
        {SLOT_SET_POS_HI, RVA_EXPECT_POS_HI, "SetPositionHighPrecision"},
        {SLOT_SET_ASPECT, RVA_EXPECT_ASPECT, "SetAspectRatio"},
        {SLOT_INIT_PERSP, RVA_EXPECT_INIT_PERSP, "InitPerspectiveCamera(int)"},
        {SLOT_SET_PROJ_T, RVA_EXPECT_SET_PROJ_T, "SetProjectionTransform"},
        {SLOT_SET_ZCLIP, RVA_EXPECT_SET_ZCLIP, "SetZClip"},
    };
    for (auto& c : checks) {
        uintptr_t got = orig[c.slot] - g_base;
        if (got != c.expect) {
            Log("slot %s = exe+0x%llx, expected exe+0x%llx - wrong build? not hooking",
                c.name, (unsigned long long)got, (unsigned long long)c.expect);
            return false;
        }
    }
    g_vtcopy.assign(orig - 1, orig + n);
    g_newvt = g_vtcopy.data() + 1;
    g_nslots = n;
    g_thunks = static_cast<Thunk*>(VirtualAlloc(nullptr, sizeof(Thunk) * MAX_SLOTS,
                                                MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_thunks) {
        Log("VirtualAlloc for thunks failed - not hooking");
        return false;
    }
    for (size_t s = 0; s < n; s++)
        g_newvt[s] = reinterpret_cast<uintptr_t>(MakeThunk(s, orig[s]));
    DWORD old;
    VirtualProtect(g_thunks, sizeof(Thunk) * MAX_SLOTS, PAGE_EXECUTE_READWRITE, &old);
    FlushInstructionCache(GetCurrentProcess(), g_thunks, sizeof(Thunk) * MAX_SLOTS);
    o_SetInCockpit = reinterpret_cast<SetCockpitFn>(orig[SLOT_SET_IN_COCKPIT]);
    o_SetView = reinterpret_cast<SetMatrixFn>(orig[SLOT_SET_VIEW]);
    o_SetProj = reinterpret_cast<SetMatrixFn>(orig[SLOT_SET_REVDEPTH_PROJ]);
    g_newvt[SLOT_SET_IN_COCKPIT] = reinterpret_cast<uintptr_t>(&Hook_SetInCockpit);
    g_newvt[SLOT_SET_VIEW] = reinterpret_cast<uintptr_t>(&Hook_SetView);
    g_newvt[SLOT_SET_REVDEPTH_PROJ] = reinterpret_cast<uintptr_t>(&Hook_SetProj);
    o_SetFOV = reinterpret_cast<SetFloatFn>(orig[SLOT_SET_FOV]);
    FindCmdQueue(orig[SLOT_SET_FOV]);
    o_SetPosLo = reinterpret_cast<SetPtrFn>(orig[SLOT_SET_POS_LO]);
    o_SetPosHi = reinterpret_cast<SetPtrFn>(orig[SLOT_SET_POS_HI]);
    g_newvt[SLOT_SET_FOV] = reinterpret_cast<uintptr_t>(&Hook_SetFOV);
    g_newvt[SLOT_SET_POS_LO] = reinterpret_cast<uintptr_t>(&Hook_SetPosLo);
    g_newvt[SLOT_SET_POS_HI] = reinterpret_cast<uintptr_t>(&Hook_SetPosHi);
    o_SetAspect = reinterpret_cast<SetAspectFn>(orig[SLOT_SET_ASPECT]);
    g_newvt[SLOT_SET_ASPECT] = reinterpret_cast<uintptr_t>(&Hook_SetAspect);
    o_InitPersp = reinterpret_cast<InitCamFn>(orig[SLOT_INIT_PERSP]);
    o_SetProjT = reinterpret_cast<SetMatrixFn>(orig[SLOT_SET_PROJ_T]);
    o_SetZClip = reinterpret_cast<SetZClipFn>(orig[SLOT_SET_ZCLIP]);
    g_newvt[SLOT_INIT_PERSP] = reinterpret_cast<uintptr_t>(&Hook_InitPersp);
    g_newvt[SLOT_SET_ZCLIP] = reinterpret_cast<uintptr_t>(&Hook_SetZClip);
    Log("vtable copied: %zu slots, build check passed", n);
    return true;
}

// Scan private RW memory for objects whose vptr is the original deferred-camera vtable
// (and remember the ForzaMultiCam object for the cull camera).
int SwapObjects()
{
    const uintptr_t want = g_base + RVA_DEFERRED_VTABLE;
    const uintptr_t wantMc = g_base + RVA_MULTICAM_VTABLE, wantMc2 = g_base + RVA_MULTICAM_VTABLE2;
    const uintptr_t wantCar = g_base + RVA_CARPRES_VT1, wantCar2 = g_base + RVA_CARPRES_VT2;
    const uintptr_t wantUi = g_base + RVA_UIRENDERER_VTABLE;
    const uintptr_t wantSv = g_base + RVA_SPLITVIEW_VTABLE;
    const uintptr_t wantFx = g_base + RVA_FXPM_VTABLE;
    int swapped = 0;
    g_carCandScanN = 0;
    MEMORY_BASIC_INFORMATION mbi;
    // Start above the low range: it holds thread stacks and per-frame scratch, where the
    // vtable pointer only appears in short-lived copies (seen re-appearing at 0x28BFE40).
    for (uintptr_t a = 0x10000000; a < 0x7FFFFFFF0000 && VirtualQuery((void*)a, &mbi, sizeof(mbi));
         a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (mbi.State != MEM_COMMIT || mbi.Type != MEM_PRIVATE || (mbi.Protect & 0xFF) != PAGE_READWRITE
            || (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)))
            continue;
        auto* p = static_cast<uintptr_t*>(mbi.BaseAddress);
        size_t count = mbi.RegionSize / sizeof(uintptr_t);
        __try {
            for (size_t i = 0; i < count; i++) {
                if (!g_svPatched && g_svNewvt && p[i] == wantSv) {
                    InterlockedExchangePointer(reinterpret_cast<void**>(&p[i]), g_svNewvt);
                    Log("SplitView at %p hooked (scene camera)", &p[i]);
                }
                if (g_uiPatched && p[i] == wantUi) {
                    g_uiRenderer = &p[i];   // (for the status line; the vtable patch already covers it)
                } else if (g_uiNewvt && p[i] == wantUi) {
                    InterlockedExchangePointer(reinterpret_cast<void**>(&p[i]), g_uiNewvt);
                    g_uiRenderer = &p[i];
                    Log("UIRenderer at %p hooked (per-eye HUD)", &p[i]);
                }
                if (p[i] == wantMc && i + MC_BASE2 / 8 < count && p[i + MC_BASE2 / 8] == wantMc2
                    && g_multiCam != &p[i]) {
                    g_multiCam = &p[i];
                    if (g_mcNewvt) InterlockedExchangePointer(reinterpret_cast<void**>(&p[i]), g_mcNewvt);
                    Log("ForzaMultiCam at %p (cull camera)%s", &p[i], g_mcNewvt ? ", FOV getter hooked" : "");
                }
                if (p[i] == wantFx && i + (FXPM_PREV_VIEW + 0x40) / 8 < count && g_fxPm != reinterpret_cast<uintptr_t>(&p[i])) {
                    // the particle manager: a view-like matrix at +0x910 (rows of unit length, w column 0 0 0 1)
                    const float* v = reinterpret_cast<const float*>(reinterpret_cast<uint8_t*>(&p[i]) + FXPM_VIEW);
                    float l0 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
                    if (fabsf(l0 - 1.f) < 0.01f && fabsf(v[3]) < 1e-3f && fabsf(v[7]) < 1e-3f && fabsf(v[11]) < 1e-3f && fabsf(v[15] - 1.f) < 1e-3f) {
                        g_fxPm = reinterpret_cast<uintptr_t>(&p[i]);
                        Log("FXParticleManager at %p (weather particles: previous view; particle size fix on)", &p[i]);
                        FxSizeFixStart();
                    }
                }
                if (p[i] == wantCar && i + 2 < count && p[i + 2] == wantCar2) {
                    // a car within 3 m of the cockpit eye (posHi raw): a candidate for the game thread (CarPick)
                    const float* x = reinterpret_cast<const float*>(reinterpret_cast<uint8_t*>(&p[i]) + CAR_XFORM);
                    double dx = x[12] - g_rawHi[0], dy = x[13] - g_rawHi[1], dz = x[14] - g_rawHi[2];
                    if (x[15] == 1.f && dx * dx + dy * dy + dz * dz < (g_inChase ? 225.0 : 9.0) && g_carCandScanN < kCarCand)
                        g_carCandScan[g_carCandScanN++] = &p[i];
                }
                if (p[i] == want) {
                    // interlocked so a concurrent virtual call sees either table, never a torn pointer
                    InterlockedExchangePointer(reinterpret_cast<void**>(&p[i]), g_newvt);
                    Log("hooked deferred camera object at %p", &p[i]);
                    swapped++;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            // region freed or changed under us - skip it
        }
    }
    // this scan's cars near the eye, for the game thread (only once it has taken the last list)
    if (g_carCandScanN && g_carCandN == 0) {
        memcpy(g_carCand, g_carCandScan, sizeof(uintptr_t*) * g_carCandScanN);
        if (!g_playerCar) Log("stable camera: %d car(s) near the eye", g_carCandScanN);
        InterlockedExchange(&g_carCandN, g_carCandScanN);
    }
    return swapped;
}

void Report()
{
    std::lock_guard<std::mutex> lk(g_mx);
    for (auto& [self, s] : g_stats) {
        float sy = s.proj[5];
        float vfov = sy > 0 ? 2.f * atanf(1.f / sy) * 57.29578f : 0.f;
        ReportF(
                "   cam %p: view %u/5s  proj %u/5s  vFOV %.2f  near %.3f  viewT=(%.2f, %.2f, %.2f)  fwdcol=(%.3f, %.3f, %.3f)  cockpit=%lld\r\n",
                self, s.view_calls, s.proj_calls, vfov, s.proj[14], s.view[12], s.view[13], s.view[14],
                s.view[2], s.view[6], s.view[10], (long long)s.cockpit_arg);
        s.view_calls = s.proj_calls = s.cockpit_calls = 0;
    }
    {
        ReportF( "   per-eye frustum %s: %ld off-center frames/5s, near %.3f far %.0f\r\n", g_perEye ? "ON" : "off",
                InterlockedExchange(&g_obliqueFrames, 0), g_near, g_far);
        ReportF( "   HUD: %ld off-screen UI projections skipped/5s (last aspect %.3f, screen %.3f), %ld menu projections fitted to 16:9\r\n",
                InterlockedExchange(&g_uiSkipped, 0), g_uiOtherAspect, XrScreenAspect(), InterlockedExchange(&g_uiMenuFit, 0));
        if (LONG ff = InterlockedExchange(&g_flatFovFitted, 0))
            ReportF( "   flat screen camera widened to the 16:9 view: %ld/5s (fov %.1f -> %.1f)\r\n", ff, g_flatFovIn, g_flatFovOut);
        ReportF( "   HUD fix mode %d shift %.2f: UI %p, %ld base projections/5s, %ld adjusted, %ld on game thread\r\n",
                g_hudMode, g_hudShift, (void*)g_uiRenderer, InterlockedExchange(&g_uiCalls, 0),
                InterlockedExchange(&g_uiAdjusted, 0), InterlockedExchange(&g_uiGameThread, 0));
        LONG lf = InterlockedExchange(&g_lockFrames, 0);
        ReportF( "   stable camera %s: car %p, %ld locked frames/5s, removed up to %.1f cm / %.1f deg\r\n",
                g_stableCam ? "ON" : "off", (void*)g_playerCar, lf, g_wobPos * 100.f, g_wobRot);
        g_wobPos = g_wobRot = 0.f;
        LONG w = InterlockedExchange(&g_cullWrites, 0);
        LONG gets = InterlockedExchange(&g_fovGets, 0), ovr = InterlockedExchange(&g_fovOverrides, 0);
        ReportF( "   cull FOV getter: %ld calls/5s, %ld overridden (wide %.1f deg); scene camera: %.1f deg, aspect %.3f\r\n", gets, ovr,
                g_wideFov * 57.29578f, g_sceneFovOut, g_sceneAspectOut);
        if (LONG rh = InterlockedExchange(&g_mcRehooks, 0)) ReportF( "   cull camera rebuilt by the game: re-hooked %ld time(s)\r\n", rh);
        if (!g_flareFovRet && g_flareTries < 12) FlareArm();   // the exe's code may still be encrypted at the first try
        ReportF( "   sun flare: %s, %ld eye-FOV hand-outs/5s\r\n", g_flareFovRet ? "fixed" : "NOT fixed (code differs)",
                InterlockedExchange(&g_flareFovs, 0));
        uintptr_t* mc = g_multiCam;
        float fov = (mc && MultiCamAlive(mc)) ? *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(mc) + MC_FOV) : 0.f;
        ReportF( "   cull camera: multicam %p, %ld writes/5s, fov now %.1f deg (fov %s, view %s)\r\n", (void*)mc,
                w, fov * 57.29578f, g_cullFov ? "on" : "off", g_cullView ? "on" : "off");
    }
    if (g_mainCam) {
        const float* v = g_lastView;
        // eye position in world from the view matrix: c = -t * A^T, A = rows 0-2 (3x3)
        float c[3];
        for (int j = 0; j < 3; j++)
            c[j] = -(v[12] * v[j * 4 + 0] + v[13] * v[j * 4 + 1] + v[14] * v[j * 4 + 2]);
        ReportF( "   main cam: eye-from-view=(%.3f, %.3f, %.3f)\r\n", c[0], c[1], c[2]);
        ReportF( "   posHi raw doubles: [%.3f, %.3f, %.3f, %.3f]\r\n", g_rawHi[0], g_rawHi[1], g_rawHi[2], g_rawHi[3]);
        ReportF( "   posLo raw floats : [%.3f, %.3f, %.3f, %.3f]\r\n", g_rawLo[0], g_rawLo[1], g_rawLo[2], g_rawLo[3]);
    }
    auto* orig = reinterpret_cast<uintptr_t*>(g_base + RVA_DEFERRED_VTABLE);
    for (size_t s = 0; s < g_nslots; s++) {
        LONG c = InterlockedExchange(&g_thunks[s].count, 0);
        if (c)
            ReportF( "   slot +0x%03zX exe+0x%07llX : %ld calls/5s\r\n", s * 8,
                    (unsigned long long)(orig[s] - g_base), c);
    }
    fflush(g_log);
}

// FH3: a key that comes from FH3's own window events (OnAcceleratorKey) can only come while that window has the
// focus - no need to ask Windows. After a resolution change (11520x2160 -> 3120x2160, 2026-10-28) the keys arrived
// that way but no hotkey ever fired: the foreground check below said "not ours".
thread_local bool t_keyFromGameWindow;
volatile LONG g_notFocusedSaid;
HWND g_coreWnd;
// FH3's CoreWindow as its own Activated events tell it (RegisterAcceleratorKeys): 1 active, 0 not, -1 not known yet.
// The foreground window is often ApplicationFrameHost's frame with no CoreWindow child to find (2026-10-28: every
// joystick hotkey refused), so this is asked first - the joystick thread has no t_keyFromGameWindow.
volatile LONG g_coreActive = -1;

bool OurWindowFocused()
{
    if (t_keyFromGameWindow) return true;
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return true;
    if (g_coreActive >= 0) return g_coreActive == 1;
    if (g_coreWnd && GetAncestor(g_coreWnd, GA_ROOT) == fg) return true;
    // FH3 is a UWP app: windowed, its CoreWindow sits inside a frame window that belongs to ApplicationFrameHost
    HWND core = FindWindowExW(fg, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
    pid = 0;
    if (core) GetWindowThreadProcessId(core, &pid);
    bool ours = pid == GetCurrentProcessId();
    if (!ours && InterlockedIncrement(&g_notFocusedSaid) <= 3) {
        wchar_t cls[64] = L"?";
        GetClassNameW(fg, cls, 64);
        DWORD fpid = 0;
        GetWindowThreadProcessId(fg, &fpid);
        Log("keyboard: a key while FH3 isn't the focus - the foreground window is %p '%ls' (process %lu)", fg, cls, fpid);
    }
    return ours;
}

// Button boxes often send instant key taps (down+up within microseconds), which the
// 30 ms GetAsyncKeyState poll misses. A low-level keyboard hook sees every event,
// injected or physical, and runs ahead of RegisterHotKey (SimHub). It never swallows keys.
// Seat keys and the rest are configurable: see LoadHotkeys (gh3vr.ini [hotkeys]).
volatile LONG g_seatPresses[4];
volatile LONG g_panelPresses;   // HUD panels cycle
// Panel calibration (Ctrl+Shift+F8). While on, the calibration keys are swallowed so the
// game doesn't also steer / change camera: Tab picks the panel, arrows move the capture
// rect (Shift x10), Ctrl+arrows resize it, Alt+arrows move the panel in the cockpit,
// Alt+PgUp/PgDn nearer/farther, +/- panel size. Leaving saves gh3vr_panels.ini.
volatile bool g_calib;
volatile LONG g_consoleToggle;   // Ctrl+Shift+F9
// Ctrl+Shift+F10: flat view on demand - the whole game screen on the flat panel, as in the
// menus, e.g. to read messages at the top of the HUD between Forzathon rounds.
volatile LONG g_flatToggled;
volatile int g_calibPanel;
volatile LONG g_calibBeep, g_calibToggled;

// Modifier state as the keyboard hook tracks it. Held-back modifiers never reach the system
// key state, so GetAsyncKeyState can't be used for them.
bool g_modCtrl, g_modShift, g_modAlt;

volatile LONG g_calibHelp;   // show the key list in the headset (F1 while calibrating, and when calibration starts)
// The in-headset menu (ghmenu.inc): open, ever opened, and its controls' presses (HK_MENU .. HK_MENU_BACK) for the
// Hotkeys thread
volatile bool g_ghMenuOpen, g_ghMenuUsed;
volatile LONG g_ghMenuEvents[7];

bool CalibKey(DWORD vk, bool alt)
{
    if (vk == VK_F1) {
        InterlockedIncrement(&g_calibHelp);
        return true;
    }
    bool ctrl = g_modCtrl;
    bool shift = g_modShift;
    float step = shift ? 10.f : 1.f;
    int p = g_calibPanel;
    switch (vk) {
    case VK_TAB:
        if (ctrl) XrPanelToggle(p);            // this panel on / off
        else g_calibPanel = XrPanelNext(p);
        break;
    case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: {
        float sx = vk == VK_LEFT ? -1.f : vk == VK_RIGHT ? 1.f : 0.f;
        float sy = vk == VK_UP ? -1.f : vk == VK_DOWN ? 1.f : 0.f;
        // plain arrows: the element in the cockpit, 1 cm (Shift: 1 mm) - what is adjusted most often.
        // Alt: the capture area, 1 px (Shift: 10 px). Ctrl: the capture area's size.
        float cm = g_modShift ? 0.001f : 0.01f;
        if (alt) XrPanelNudge(p, step * sx, step * sy, 0, 0, 0, 0, 0, 0);
        else if (ctrl) XrPanelNudge(p, 0, 0, step * sx, step * sy, 0, 0, 0, 0);
        else XrPanelNudge(p, 0, 0, 0, 0, cm * sx, -cm * sy, 0, 0);
        break;
    }
    case VK_PRIOR:
        if (ctrl) XrPanelDim(p, -0.05f);                                // more background (darker)
        else XrPanelNudge(p, 0, 0, 0, 0, 0, 0, -0.01f, 0);            // ahead is -z: farther
        break;
    case VK_NEXT:
        if (ctrl) XrPanelDim(p, 0.05f);
        else XrPanelNudge(p, 0, 0, 0, 0, 0, 0, 0.01f, 0);
        break;
    case VK_OEM_PLUS: case VK_ADD:
        if (ctrl) XrPanelAlpha(p, 0.05f);                                // the element itself: more solid
        else XrPanelNudge(p, 0, 0, 0, 0, 0, 0, 0, 0.005f);
        break;
    case VK_OEM_MINUS: case VK_SUBTRACT:
        if (ctrl) XrPanelAlpha(p, -0.05f);                               // more see-through
        else XrPanelNudge(p, 0, 0, 0, 0, 0, 0, 0, -0.005f);
        break;
    default: return false;
    }
    InterlockedIncrement(&g_calibBeep);
    return true;
}
bool g_shiftHeld;

// Every mod hotkey is handled here and SWALLOWED (down, repeats and up), so the game never
// sees it: FH4 switches its input mode on any keyboard key and ignores the wheel/controller
// for a second or two. Only the mod's exact combos are taken; everything else passes through
// untouched (plain Space is still the handbrake, only Ctrl+Space is ours).
// That includes the modifiers: a Ctrl/Shift/Alt press is held back until we know what it is
// for. If the next key makes one of our combos, the game never sees the modifier at all. If
// it doesn't (or kModHoldMs passes, or the modifier is released alone), the modifier is
// replayed with SendInput, tagged kInjectTag so the hook lets the replay through.
volatile LONG g_fkeyEvents[8];     // F5..F12, no modifiers
volatile LONG g_recenterEvents;    // Ctrl+Space
volatile LONG g_fovBackEvents;   // the menu's Foveated rendering row, left: one level down (2026-12-11)
volatile LONG g_fovEvents;         // foveated rendering mode
volatile LONG g_capEvents;          // HUD layer snapshot (gh3vr_hud_<n>.raw)
volatile LONG g_shotEvents;         // screenshot hotkey
volatile LONG g_warpEvents;         // afr_warp hotkey
volatile LONG g_fpsEvents;          // fps readout in the headset on / off
volatile LONG g_hudDefEvents;
volatile LONG g_perfEvents;         // performance summary in the headset
bool g_fpsOsd;
volatile LONG g_taaEvents;         // temporal anti-aliasing on / off
volatile LONG g_sharpEvents[2];    // sharpening up / down
volatile LONG g_resTestEvents;     // render_size_test
volatile LONG g_resStressEvents;   // render_size_stress
volatile bool g_resStressOn;       // the stress test runs: LiveScaleTick stays out of it

// Configurable hotkeys: gh3vr.ini [hotkeys], action = combo[, combo...], e.g.
// "foveated = Ctrl+Shift+F7, Alt+F17". Modifiers must match exactly. "none" unbinds.
// The panel calibration keys (Tab, arrows...) are fixed; they only apply while calibrating.
enum HotAction {
    HK_VR, HK_RECENTER, HK_SEAT_FWD, HK_SEAT_BACK, HK_SEAT_UP, HK_SEAT_DOWN, HK_STABLE,
    HK_PANELS, HK_FOVEATED,
    HK_CALIB, HK_FLAT, HK_CONSOLE, HK_TAA, HK_TAA_SHARPER, HK_TAA_SOFTER, HK_FPS, HK_CAPTURE, HK_PERF, HK_HUD_DEFAULT, HK_SHOT, HK_WARP, HK_HIDE_HUD,
    HK_RES_TEST, HK_RES_STRESS,
    HK_MENU, HK_MENU_UP, HK_MENU_DOWN, HK_MENU_LEFT, HK_MENU_RIGHT, HK_MENU_ENTER, HK_MENU_BACK,
    HK_PAD_A, HK_PAD_B, HK_PAD_X, HK_PAD_Y, HK_PAD_LB, HK_PAD_RB, HK_PAD_BACK, HK_PAD_START, HK_PAD_LS, HK_PAD_RS, HK_PAD_LT, HK_PAD_RT,
    HK_PAD_UP, HK_PAD_DOWN, HK_PAD_LEFT, HK_PAD_RIGHT,
    HK_MODE_UP, HK_MODE_DOWN, HK_MODE_LEFT, HK_MODE_RIGHT, HK_MODE_RISE, HK_MODE_LOWER,
    HK_MODE_HIDE_UI, HK_MODE_LB, HK_MODE_RB, HK_COUNT
};
struct HotDef { const wchar_t* key; const wchar_t* def; };
const HotDef kHotDefs[HK_COUNT] = {
    {L"vr_toggle", L"F8"},
    {L"recenter", L"Ctrl+Space"},
    {L"seat_forward", L"Ctrl+Up"},
    {L"seat_back", L"Ctrl+Down"},
    {L"seat_up", L"Ctrl+PgUp"},
    {L"seat_down", L"Ctrl+PgDn"},
    {L"stable_camera", L""},
    {L"panels", L"F11"},
    {L"foveated", L""},
    {L"calibration", L""},
    {L"flat_view", L""},
    {L"console", L"F9"},
    {L"anti_aliasing", L""},
    {L"taa_sharper", L""},
    {L"taa_softer", L""},
    {L"fps", L"F5"},
    {L"frame_capture", L"F4"},
    {L"performance", L"F6"},
    {L"hud_save_default", L""},
    {L"screenshot", L"F3"},
    {L"afr_warp", L""},
    {L"hide_hud", L""},           // Hide HUD (menu row too)
    {L"render_size_test", L""},   // (test: no key by default since 2026-12-21 - bind one in [hotkeys]) live render size test (2026-12-03): 80% of the size and back
    {L"render_size_stress", L""},   // (test: no key by default since 2026-12-21 - bind one in [hotkeys]) stress test (2026-12-05): render_size_test 120 times, each once the last is done; again = stop
    // the menu: its controls only act (and only stop reaching the game) while it is open; "XInput" = any Xbox-style pad
    {L"menu", L"F12"},   // easy to find by touch with a headset on (stable camera had it; that is in the menu now)
    {L"menu_up", L"Up, XInput:HatUp"},
    {L"menu_down", L"Down, XInput:HatDown"},
    {L"menu_left", L"Left, XInput:HatLeft"},
    {L"menu_right", L"Right, XInput:HatRight"},
    {L"menu_enter", L"Enter, XInput:B1"},
    {L"menu_back", L"Esc, XInput:B2"},
    // the wheel as a pad (ghwheelpad3.inc): controller buttons that are the virtual pad's buttons, hidden from the game
    {L"pad_a", L""},
    {L"pad_b", L""},
    {L"pad_x", L""},
    {L"pad_y", L""},
    {L"pad_lb", L""},       // bumpers
    {L"pad_rb", L""},
    {L"pad_back", L""},     // View / Back
    {L"pad_start", L""},    // Menu / Start
    {L"pad_ls", L""},       // stick clicks
    {L"pad_rs", L""},
    {L"pad_lt", L""},       // triggers, pressed all the way
    {L"pad_rt", L""},
    {L"pad_up", L""},       // d-pad (2026-12-21)
    {L"pad_down", L""},
    {L"pad_left", L""},
    {L"pad_right", L""},
    // the wheel pad's own controls, only in the drone / photo mode / Forzavista (hidden from the game only then)
    {L"mode_up", L""},
    {L"mode_down", L""},
    {L"mode_left", L""},
    {L"mode_right", L""},
    {L"mode_rise", L""},
    {L"mode_lower", L""},
    {L"mode_hide_ui", L""},   // View / Back: hide the user interface
    {L"mode_lb", L""},        // LB: photo mode's reset cosmetic damage
    {L"mode_rb", L""},        // RB: the drone's turbo / stabilize, photo mode's quickshot
};
enum : uint8_t { MODK_CTRL = 1, MODK_SHIFT = 2, MODK_ALT = 4 };
struct Combo { uint8_t vk, mods; };
std::vector<Combo> g_hot[HK_COUNT];
std::string g_hotText[HK_COUNT];     // for the status window

struct KeyName { const char* name; uint8_t vk; };
const KeyName kKeyNames[] = {
    {"Space", VK_SPACE}, {"Tab", VK_TAB}, {"Enter", VK_RETURN}, {"Backspace", VK_BACK},
    {"Insert", VK_INSERT}, {"Ins", VK_INSERT}, {"Delete", VK_DELETE}, {"Del", VK_DELETE},
    {"Home", VK_HOME}, {"End", VK_END}, {"PgUp", VK_PRIOR}, {"PageUp", VK_PRIOR},
    {"PgDn", VK_NEXT}, {"PageDown", VK_NEXT}, {"Up", VK_UP}, {"Down", VK_DOWN}, {"Left", VK_LEFT},
    {"Right", VK_RIGHT}, {"Pause", VK_PAUSE}, {"ScrollLock", VK_SCROLL}, {"Minus", VK_OEM_MINUS},
    {"Equals", VK_OEM_PLUS}, {"NumPlus", VK_ADD}, {"NumMinus", VK_SUBTRACT}, {"NumMul", VK_MULTIPLY},
    {"NumDiv", VK_DIVIDE}, {"NumDot", VK_DECIMAL}, {"Esc", VK_ESCAPE}, {"Escape", VK_ESCAPE},
};

// "Ctrl+Shift+F7" -> combo; false if not understood
bool ParseCombo(std::string s, Combo* c)
{
    c->vk = 0;
    c->mods = 0;
    size_t pos = 0;
    while (pos <= s.size()) {
        size_t plus = s.find('+', pos);
        std::string part = s.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos);
        while (!part.empty() && isspace((unsigned char)part.front())) part.erase(part.begin());
        while (!part.empty() && isspace((unsigned char)part.back())) part.pop_back();
        if (part.empty()) return false;
        if (c->vk) return false;   // something after the key
        if (!_stricmp(part.c_str(), "Ctrl") || !_stricmp(part.c_str(), "Control")) c->mods |= MODK_CTRL;
        else if (!_stricmp(part.c_str(), "Shift")) c->mods |= MODK_SHIFT;
        else if (!_stricmp(part.c_str(), "Alt")) c->mods |= MODK_ALT;
        else {
            int n = 0;
            if ((part[0] == 'F' || part[0] == 'f') && part.size() <= 3 && sscanf_s(part.c_str() + 1, "%d", &n) == 1 &&
                n >= 1 && n <= 24)
                c->vk = uint8_t(VK_F1 + n - 1);
            else if (part.size() == 1 && isalnum((unsigned char)part[0]))
                c->vk = uint8_t(toupper((unsigned char)part[0]));
            else if (part.size() == 4 && !_strnicmp(part.c_str(), "Num", 3) && isdigit((unsigned char)part[3]))
                c->vk = uint8_t(VK_NUMPAD0 + part[3] - '0');
            else
                for (auto& k : kKeyNames)
                    if (!_stricmp(part.c_str(), k.name)) c->vk = k.vk;
            if (!c->vk) return false;
        }
        if (plus == std::string::npos) break;
        pos = plus + 1;
    }
    return c->vk != 0;
}

#define GH_JOY_FOCUSED() OurWindowFocused()
#define GH_JOY_WGI   // FH3: controllers through Windows.Gaming.Input (DirectInput sees none in the sandbox)
#define GH_JOY_REPEAT_MS 150   // FH3: held step buttons at the keyboard's pace (key_repeat_ms default)
#define GH_MENU_OPEN() g_ghMenuOpen
#define GH_MENU_USED() g_ghMenuUsed
#define GH_MENU_NAV(a) ((a) >= HK_MENU_UP && (a) <= HK_MENU_BACK)
#define GH_PAD_MODE_ACT(a) ((a) >= HK_MODE_UP && (a) <= HK_MODE_RB)
#define GH_MENU_HIDE(a) ((a) == HK_MENU || ((a) >= HK_PAD_A && (a) <= HK_PAD_RIGHT) ? 1 : GH_MENU_NAV(a) ? 2 : GH_PAD_MODE_ACT(a) ? 3 : 0)
// the wheel as a pad (ghwheelpad3.inc, below)
extern bool g_wpOn;
extern volatile LONG g_wpMode;
#define GH_PAD_ACTIVE() (g_wpMode != 0)
void WheelPadHeld(int a, bool down);
void WheelPadWheel(void* self, ABI::Windows::Gaming::Input::RacingWheelReading* r);
bool WheelPadOwn();
bool WheelPadEnabled();
#define GH_JOY_HELD(a, down) WheelPadHeld(a, down)
#define GH_PAD_HOOK() WheelPadEnabled()
#define GH_PAD_WHEEL(self, r) WheelPadWheel(self, r)
#define GH_PAD_OWN() WheelPadOwn()
#include "ghjoy.inc"   // joystick / button-box buttons as hotkeys
#include "ghwheelpad3.inc"   // the wheel as an Xbox pad (FH3: a Windows.Gaming.Input Gamepad of our own)

// Settings the in-headset menu shows and changes: no hotkey of their own any more (since 2026-10-20). The actions stay
// (the menu fires them); a binding left in an older ini is ignored.
bool HotInMenu(int a)
{
    return a == HK_TAA || a == HK_TAA_SHARPER || a == HK_TAA_SOFTER || a == HK_FOVEATED || a == HK_STABLE || a == HK_WARP ||
           a == HK_FLAT ||   // flat view: an accidental press was a puzzle - the menu row says what it is
           a == HK_CALIB || a == HK_HUD_DEFAULT;   // Adjust HUD in the menu
}

void LoadHotkeys(const wchar_t* ini)
{
    for (int a = 0; a < HK_COUNT; a++) {
        wchar_t w[1024];
        GetPrivateProfileStringW(L"hotkeys", kHotDefs[a].key, kHotDefs[a].def, w, 1024, ini);
        char buf[3072];
        WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof(buf), nullptr, nullptr);
        g_hot[a].clear();
        g_joy[a].clear();
        g_hotText[a].clear();
        if (HotInMenu(a)) {
            if (buf[0] && _stricmp(buf, "none"))
                Log("config: hotkey %ls = '%s' ignored - that setting is in the headset menu now", kHotDefs[a].key, buf);
            g_hotText[a] = "(in the menu)";
            continue;
        }
        std::string all = buf;
        size_t pos = 0;
        while (pos <= all.size()) {
            size_t comma = all.find(',', pos);
            std::string one = all.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
            while (!one.empty() && isspace((unsigned char)one.front())) one.erase(one.begin());
            while (!one.empty() && isspace((unsigned char)one.back())) one.pop_back();
            Combo c;
            JoyBind j;
            bool key = ParseCombo(one, &c);
            if (one.empty() || !_stricmp(one.c_str(), "none")) {
            } else if (key || ParseJoy(one, &j)) {
                if (key) g_hot[a].push_back(c);
                else g_joy[a].push_back(j);
                if (!g_hotText[a].empty()) g_hotText[a] += " / ";
                g_hotText[a] += one;
            } else {
                Log("config: hotkey %ls = '%s' not understood - ignored", kHotDefs[a].key, one.c_str());
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        if (g_hotText[a].empty()) g_hotText[a] = "(none)";
    }
    Log("config: hotkeys loaded (gh3vr.ini [hotkeys])");
    WheelPadLoad(ini);   // before JoyStart: the wheel pad may need the joystick thread
    JoyStart(ini);
}

const char* HotText(HotAction a) { return g_hotText[a].c_str(); }

// FH3: the game's video player (see BinkVideoNow). BINK starts with the video's width and height.
using BinkNextFn = void(__cdecl*)(void*);
BinkNextFn o_BinkNext;
void __cdecl Hook_BinkNext(void* bink)
{
    UINT w = 0, h = 0;
    if (bink) {
        __try {
            w = static_cast<const UINT*>(bink)[0];
            h = static_cast<const UINT*>(bink)[1];
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    static UINT lastW, lastH;
    static int said;
    if ((w != lastW || h != lastH) && said < 20) {
        said++;
        lastW = w, lastH = h;
        Log("video: Bink %ux%u%s", w, h, w >= 1280 && h >= 720 ? " - full screen: flat while it plays" : " - small: VR stays on");
    }
    if (w >= 1280 && h >= 720) g_binkMs = GetTickCount64();
    o_BinkNext(bink);
}

// The action a key does. While the menu is open its controls come first; otherwise the other hotkeys.
int FindHotAction(uint8_t vk, uint8_t mods)
{
    int nav = -1, other = -1;
    for (int a = 0; a < HK_COUNT; a++)
        for (auto& c : g_hot[a])
            if (c.vk == vk && c.mods == mods) {
                if (GH_MENU_NAV(a)) {
                    if (nav < 0) nav = a;
                } else if (other < 0) {
                    other = a;
                }
            }
    if (nav >= 0 && (g_ghMenuOpen || other < 0)) return nav;
    return other;
}

constexpr ULONG_PTR kInjectTag = 0x46483456;   // 'FH4V'
constexpr UINT kModHoldMs = 300;
enum ModState : uint8_t { MOD_UP, MOD_HELD, MOD_PASSED, MOD_TAKEN };
struct ModKey { DWORD vk, scan, flags; ModState st; };
ModKey g_mods[6] = {{VK_LCONTROL}, {VK_RCONTROL}, {VK_LSHIFT}, {VK_RSHIFT}, {VK_LMENU}, {VK_RMENU}};
ModKey* g_heldOrder[6];            // held-back modifiers, in press order
int g_heldCount;
UINT_PTR g_modTimer;

ModKey* FindMod(DWORD vk)
{
    for (auto& m : g_mods)
        if (m.vk == vk) return &m;
    return nullptr;
}

void UpdateModFlags()
{
    auto dn = [](int i) { return g_mods[i].st != MOD_UP; };
    g_modCtrl = dn(0) || dn(1);
    g_modShift = dn(2) || dn(3);
    g_modAlt = dn(4) || dn(5);
    g_shiftHeld = g_modShift;
}

void AddKey(std::vector<INPUT>& in, DWORD vk, DWORD scan, DWORD llFlags, bool up)
{
    INPUT i = {};
    i.type = INPUT_KEYBOARD;
    i.ki.wVk = WORD(vk);
    i.ki.wScan = WORD(scan);
    i.ki.dwFlags = ((llFlags & LLKHF_EXTENDED) ? KEYEVENTF_EXTENDEDKEY : 0) | (up ? KEYEVENTF_KEYUP : 0);
    i.ki.dwExtraInfo = kInjectTag;
    in.push_back(i);
}

void StopModTimer()
{
    if (g_modTimer) KillTimer(nullptr, g_modTimer);
    g_modTimer = 0;
}

// Held-back modifiers turn out not to be ours: queue their key-downs for the game.
void ReleaseHeldMods(std::vector<INPUT>& in)
{
    for (int i = 0; i < g_heldCount; i++) {
        AddKey(in, g_heldOrder[i]->vk, g_heldOrder[i]->scan, g_heldOrder[i]->flags, false);
        g_heldOrder[i]->st = MOD_PASSED;
    }
    g_heldCount = 0;
    StopModTimer();
}

void SendKeys(std::vector<INPUT>& in)
{
    if (!in.empty()) SendInput(UINT(in.size()), in.data(), sizeof(INPUT));
}

void CALLBACK ModTimerProc(HWND, UINT, UINT_PTR, DWORD)
{
    std::vector<INPUT> in;
    ReleaseHeldMods(in);   // a modifier held on its own (a game binding): let it through
    SendKeys(in);
}

const int kRepeatCalib = 1000;
// The step actions: a held key repeats them. check = only say whether the action is one.
bool HotStep(int a, bool check = false)
{
    volatile LONG* ev;
    switch (a) {
    case HK_SEAT_FWD: ev = &g_seatPresses[0]; break;
    case HK_SEAT_BACK: ev = &g_seatPresses[1]; break;
    case HK_SEAT_UP: ev = &g_seatPresses[2]; break;
    case HK_SEAT_DOWN: ev = &g_seatPresses[3]; break;
    case HK_TAA_SHARPER: ev = &g_sharpEvents[0]; break;
    case HK_TAA_SOFTER: ev = &g_sharpEvents[1]; break;
    case HK_MENU_UP: case HK_MENU_DOWN: case HK_MENU_LEFT: case HK_MENU_RIGHT:
        if (!g_ghMenuOpen) return false;
        ev = &g_ghMenuEvents[a - HK_MENU];
        break;
    default: return false;
    }
    if (!check) InterlockedIncrement(ev);
    return true;
}

// What a hotkey does, for the keyboard hook and for joystick buttons (ghjoy.inc). false: not a mod action.
bool HotFire(int act)
{
    switch (act) {
    case HK_FLAT: g_flatView = !g_flatView; InterlockedIncrement(&g_flatToggled); break;
    case HK_FOVEATED: InterlockedIncrement(&g_fovEvents); break;
    case HK_TAA: InterlockedIncrement(&g_taaEvents); break;
    case HK_FPS: InterlockedIncrement(&g_fpsEvents); break;
    case HK_PERF: InterlockedIncrement(&g_perfEvents); break;
    case HK_HUD_DEFAULT: InterlockedIncrement(&g_hudDefEvents); break;
    case HK_CAPTURE: InterlockedIncrement(&g_capEvents); break;
    case HK_SHOT: InterlockedIncrement(&g_shotEvents); break;
    case HK_WARP: InterlockedIncrement(&g_warpEvents); break;
    case HK_HIDE_HUD:   // (2026-12-13, GrayHorizon: not in the drone / photo mode / Forzavista - the key goes to the game, so the
                        //  same key can be the wheel pad's "hide the user interface" there)
        if (g_wpMode) return false;
        XrHudHideToggle();
        break;
    case HK_RES_TEST: InterlockedIncrement(&g_resTestEvents); break;
    case HK_RES_STRESS: InterlockedIncrement(&g_resStressEvents); break;
    case HK_TAA_SHARPER: InterlockedIncrement(&g_sharpEvents[0]); break;
    case HK_TAA_SOFTER: InterlockedIncrement(&g_sharpEvents[1]); break;
    case HK_CONSOLE: InterlockedIncrement(&g_consoleToggle); break;
    case HK_CALIB: g_calib = !g_calib; InterlockedIncrement(&g_calibToggled); break;
    case HK_RECENTER: InterlockedIncrement(&g_recenterEvents); break;
    case HK_SEAT_FWD: InterlockedIncrement(&g_seatPresses[0]); break;
    case HK_SEAT_BACK: InterlockedIncrement(&g_seatPresses[1]); break;
    case HK_SEAT_UP: InterlockedIncrement(&g_seatPresses[2]); break;
    case HK_SEAT_DOWN: InterlockedIncrement(&g_seatPresses[3]); break;
    case HK_PANELS: InterlockedIncrement(&g_panelPresses); break;
    case HK_VR: InterlockedIncrement(&g_fkeyEvents[3]); break;
    case HK_STABLE: InterlockedIncrement(&g_fkeyEvents[7]); break;
    case HK_MENU: InterlockedIncrement(&g_ghMenuEvents[0]); break;
    case HK_MENU_UP: case HK_MENU_DOWN: case HK_MENU_LEFT: case HK_MENU_RIGHT: case HK_MENU_ENTER: case HK_MENU_BACK:
        if (!g_ghMenuOpen) return false;   // the menu is closed: the key or button is the game's
        InterlockedIncrement(&g_ghMenuEvents[act - HK_MENU]);
        break;
    default: return false;
    }
    return true;
}

volatile ULONGLONG g_keyHookTick;   // the last keyboard event the hook saw

volatile bool g_keysPolled;   // FH3: the keys come from KeyPollThread, not a hook (see there)
extern bool g_keyTaken[256];  // FH3: the keys KeyHookProc swallowed, hidden from the game's key state (HookUwpInput)

LRESULT CALLBACK KeyHookProc(int code, WPARAM msg, LPARAM lp)
{
    if (code == HC_ACTION) g_keyHookTick = GetTickCount64();
    static bool swallowed[256];    // down was swallowed: swallow its repeats and its up too
    static int repeatAct[256];     // what a held key's auto-repeat does (-1 nothing)
    static bool repeatAlt[256];
    if (code == HC_ACTION) {
        auto* k = reinterpret_cast<KBDLLHOOKSTRUCT*>(lp);
        if ((k->flags & LLKHF_INJECTED) && k->dwExtraInfo == kInjectTag)
            return CallNextHookEx(nullptr, code, msg, lp);   // our own replay
        DWORD vk = k->vkCode & 0xFF;
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        if (ModKey* m = FindMod(vk)) {
            if (down) {
                if (m->st == MOD_UP) {
                    m->scan = k->scanCode;
                    m->flags = k->flags;
                    if (!g_keysPolled && OurWindowFocused() && g_heldCount < 6) {
                        m->st = MOD_HELD;
                        g_heldOrder[g_heldCount++] = m;
                        StopModTimer();
                        g_modTimer = SetTimer(nullptr, 0, kModHoldMs, ModTimerProc);
                    } else {
                        m->st = MOD_PASSED;
                    }
                    UpdateModFlags();
                }
                // auto-repeat: only a modifier the game already has keeps repeating to it
                return m->st == MOD_PASSED ? CallNextHookEx(nullptr, code, msg, lp) : 1;
            }
            ModState st = m->st;
            m->st = MOD_UP;
            UpdateModFlags();
            if (st == MOD_HELD) {
                // pressed and released alone: give the game the whole tap
                std::vector<INPUT> in;
                ReleaseHeldMods(in);
                AddKey(in, m->vk, m->scan, m->flags, true);
                SendKeys(in);
                return 1;
            }
            if (st == MOD_TAKEN) return 1;
            return CallNextHookEx(nullptr, code, msg, lp);
        }
        if (!down) {
            if (swallowed[vk]) {
                swallowed[vk] = false;
                g_keyTaken[vk] = false;
                return 1;
            }
            return CallNextHookEx(nullptr, code, msg, lp);
        }
        if (swallowed[vk]) {   // auto-repeat of a key we took: the step keys repeat, toggles don't
            int a = repeatAct[vk];
            if (a == kRepeatCalib) {
                if (g_calib) CalibKey(vk, repeatAlt[vk]);
            } else if (a >= 0 && OurWindowFocused()) {
                HotStep(a);
            }
            return 1;
        }
        bool ctrl = g_modCtrl;
        bool shift = g_modShift;
        bool alt = g_modAlt;
        bool mine = OurWindowFocused();
        // calibration keys never reach the game while calibrating
        bool calibVk = vk == VK_TAB || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
                       vk == VK_PRIOR || vk == VK_NEXT || vk == VK_OEM_PLUS || vk == VK_ADD ||
                       vk == VK_OEM_MINUS || vk == VK_SUBTRACT || vk == VK_F1;
        int act = mine ? FindHotAction(uint8_t(vk), uint8_t((ctrl ? MODK_CTRL : 0) | (shift ? MODK_SHIFT : 0) |
                                                             (alt ? MODK_ALT : 0)))
                       : -1;
        if (!mine) {
        } else if (g_calib && calibVk && !(g_ghMenuOpen && act >= HK_MENU)) {
            CalibKey(vk, alt);
            repeatAct[vk] = vk == VK_TAB || vk == VK_F1 ? -1 : kRepeatCalib;   // Tab switches element: no repeat
            repeatAlt[vk] = alt;
        } else {
            repeatAct[vk] = HotStep(act, true) ? act : -1;
            // g_fkeyEvents slots are the original F5..F12 actions (the Hotkeys thread's layout)
            if (!HotFire(act)) mine = false;
        }
        if (mine) {
            // the held-back modifiers belonged to this combo: the game never gets them
            for (int i = 0; i < g_heldCount; i++) g_heldOrder[i]->st = MOD_TAKEN;
            g_heldCount = 0;
            StopModTimer();
            swallowed[vk] = true;
            g_keyTaken[vk] = true;
            return 1;
        }
        if (g_heldCount) {
            // an ordinary key with modifiers held back: replay them first, then this key
            std::vector<INPUT> in;
            ReleaseHeldMods(in);
            AddKey(in, vk, k->scanCode, k->flags, false);
            SendKeys(in);
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, msg, lp);
}

// A modifier still counted as held although no key has come for 10 s: its release was missed (the hook was gone for a
// moment - Windows drops one that once answers too slowly, and KeyHookThread only puts it back within 5 s). A key
// really held keeps auto-repeating, so nobody holds Ctrl / Shift / Alt that long without an event. Let it go: with it
// "down", every plain hotkey read as Shift+key and did nothing (FH6, 2026-10-17).
void ReleaseStaleMods()
{
    static const char* kName[6] = {"left Ctrl", "right Ctrl", "left Shift", "right Shift", "left Alt", "right Alt"};
    static const char* kSt[4] = {"up", "held back", "passed on", "taken"};
    bool any = false;
    for (int i = 0; i < 6; i++)
        if (g_mods[i].st != MOD_UP) {
            Log("keyboard: %s was still counted as down (%s) after 10 s without a key - released", kName[i],
                g_mods[i].st < 4 ? kSt[g_mods[i].st] : "?");
            g_mods[i].st = MOD_UP;
            any = true;
        }
    if (!any) return;
    g_heldCount = 0;
    StopModTimer();
    UpdateModFlags();
}

DWORD WINAPI KeyHookThread(LPVOID)
{
    HHOOK h = SetWindowsHookExW(WH_KEYBOARD_LL, KeyHookProc, GetModuleHandleW(nullptr), 0);
    Log("keyboard hook %s", h ? "installed" : "FAILED");
    // Windows removes a low-level hook without a word when it once answers too slowly (seen 2026-10-10: the
    // hotkeys dead after a lot of key presses, the game focused). So the hook is put in again every 5 s while
    // no key is in play: the new one first, then the old one goes - no gap.
    ULONGLONG last = GetTickCount64();
    for (;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 1000, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) return 0;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        ULONGLONG now = GetTickCount64();
        if (g_keyHookTick && now - g_keyHookTick > 10000) ReleaseStaleMods();
        if (now - last < 5000 || g_heldCount || now - g_keyHookTick < 1000) continue;
        last = now;
        HHOOK n = SetWindowsHookExW(WH_KEYBOARD_LL, KeyHookProc, GetModuleHandleW(nullptr), 0);
        if (!n) continue;
        if (h) UnhookWindowsHookEx(h);
        h = n;
    }
}

// FH3: inside its AppContainer sandbox Windows never calls a low-level keyboard hook - it installs, and no key ever
// arrives (2026-10-28). Polling GetAsyncKeyState isn't enough either: it reads zeros while the game window has the
// focus (windowed, the foreground window is ApplicationFrameHost's frame - another process, which a sandboxed process
// may not read keys behind); it only saw keys typed into the mod's own status window. So the keys come two ways, both
// through KeyHookProc as the hook would have brought them:
//  - FH3's own window (its Windows.UI.Core.CoreWindow, in this process): its window procedure is subclassed, every
//    WM_(SYS)KEYDOWN / UP goes through KeyHookProc first, and what a hotkey takes never reaches the game (as in FH4);
//  - the mod's status window and anything else of ours: polled every 5 ms, while the game window isn't the focus.
// Modifiers aren't held back in either (no replay of held-back keys here). A button-box tap shorter than 5 ms can be
// missed by the poll, not by the window path.
// v2 (the same day): the CoreWindow itself got no key messages at all (subclassed fine, nothing came). On current
// Windows a UWP window's keyboard focus is usually a child "input site" window. So every window of ours in that tree
// is subclassed (the tree goes into the log), and as a fallback - until a key message arrives that way - the game
// window's own thread is asked for its keyboard state every 5 ms (a posted message, answered in CoreKeyProc on that
// thread with GetKeyboardState: a thread's key state follows the input it receives even where no window procedure of
// ours sees it). That fallback can't keep a hotkey's keys from the game.
// v3: it was the key state that worked (12:11, every key), but some keys DO come as messages (Alt, 12:15) - and the
// first one switched the key-state route off. Now both always run, on the same thread, against one shared record of
// which keys are down (g_keyDown), so a key that came as a message isn't fed a second time from the state.
constexpr int kMaxSub = 12;
HWND g_subWnd[kMaxSub];
WNDPROC g_subProc[kMaxSub];
volatile LONG g_subN;
volatile LONG g_coreKeys, g_stateKeys;
BYTE g_keyDown[256];   // both routes, on the game window's thread: what KeyHookProc has been told is down
extern thread_local MSG t_lastFed;   // HookUwpInput's pump route
constexpr UINT kKeyStateMsg = WM_APP + 0x3A7;

WNDPROC SubProcOf(HWND w)
{
    for (LONG i = 0; i < g_subN; i++)
        if (g_subWnd[i] == w) return g_subProc[i];
    return nullptr;
}

void FeedKey(UINT vk, UINT scan, bool ext, bool up, UINT msg, bool* swallow)
{
    KBDLLHOOKSTRUCT k{};
    k.vkCode = vk;
    k.scanCode = scan;
    k.flags = (ext ? LLKHF_EXTENDED : 0) | (up ? LLKHF_UP : 0);
    k.time = GetTickCount();
    LRESULT r = KeyHookProc(HC_ACTION, msg, reinterpret_cast<LPARAM>(&k));
    if (swallow) *swallow = r != 0;
}

// v6: the keys straight from FH3's window, before the game hears them. The message routes saw only Alt (12:33): in a
// UWP app ordinary keys don't come as window messages - InputHost hands them to the CoreWindow, which raises its
// KeyDown / KeyUp events (and updates the thread's key state, which is why the key-state route sees them). The
// The Esc GrayHorizon Settings presses for us (PrEscViaSettings) arrives as a plain key: with the menu open it was taken
// as menu_back and FH3 never saw it (2026-12-05, both the window key events and the message route). Until this time an
// Esc is ours, for the game.
volatile ULONGLONG g_escPassUntil;
// CoreWindow's dispatcher raises AcceleratorKeyActivated for every key FIRST; a handler that marks it handled stops
// the KeyDown / KeyUp the game listens to. So GrayHorizon handles that event (registered from the window's own thread,
// in CoreKeyProc): every key goes through KeyHookProc there, with its real auto-repeats, and a key a hotkey takes is
// marked handled. The key-state route stays as a fallback (g_keyDown keeps the two from feeding a key twice).
volatile LONG g_accelKeys, g_accelTaken;
EventRegistrationToken g_accelToken;
bool g_accelTried;
// Once the handler is in, it is the ONLY source for the game window's keys: the key-state route ran alongside it and
// saw a key down a moment before its event - fed it, then repeated it itself - so a short press in the menu came out
// as 2-5 presses (2026-10-28). The other routes (key state, the message pump, CoreKeyProc's messages) only feed
// keys while this is off; the status window keeps its polling.
volatile bool g_accelOn;
// A held hotkey's repeats came at Windows' own keyboard rate (up to ~30 a second after the delay) - far too fast to
// step through the menu or nudge the seat (2026-10-28). They are paced here: one per key_repeat_ms (gh3vr.ini,
// default 150 = about 7 a second; 0 = Windows' rate). The repeats in between are still kept from the game.
DWORD g_keyRepeatMs = 150;

// ReShade in FH3 (2026-11-17): ReShade reads keys and the mouse only from window messages taken off the queue (its
// PeekMessage / GetMessage hooks), for the window it renders to - FH3's CoreWindow. A UWP window gets neither as messages
// (keys and pointer come as CoreWindow events), so ReShade saw nothing: no overlay, no shortcuts. Each key / pointer
// event is posted to that window as the message it would have been and taken straight back with PeekMessageW on this
// (the window's) thread - through ReShade's hook, which updates its input. When ReShade wants the input for itself
// (overlay open) it blanks the message: the event is then marked handled, so the game doesn't get it too.
HWND g_coreHwnd;   // FH3's CoreWindow (RegisterAcceleratorKeys, via ICoreWindowInterop)
volatile LONG g_rsFed;
bool RsFeed(UINT msg, WPARAM wp, LPARAM lp)
{
    if (!g_coreHwnd || !GhReShadeModule()) return false;
    if (!PostMessageW(g_coreHwnd, msg, wp, lp)) return false;
    MSG m{};
    if (!PeekMessageW(&m, g_coreHwnd, msg, msg, PM_REMOVE)) return false;
    if (InterlockedIncrement(&g_rsFed) == 1) Log("reshade: first input handed to ReShade (message 0x%04X)", msg);
    return m.message == WM_NULL;   // ReShade kept it (its overlay has the input)
}

HRESULT OnAcceleratorKey(ABI::Windows::UI::Core::ICoreDispatcher*, ABI::Windows::UI::Core::IAcceleratorKeyEventArgs* a)
{
    using namespace ABI::Windows::UI::Core;
    CoreAcceleratorKeyEventType type;
    ABI::Windows::System::VirtualKey vkey;
    CorePhysicalKeyStatus ks;
    if (FAILED(a->get_EventType(&type)) || FAILED(a->get_VirtualKey(&vkey)) || FAILED(a->get_KeyStatus(&ks))) return S_OK;
    bool down = type == CoreAcceleratorKeyEventType_KeyDown || type == CoreAcceleratorKeyEventType_SystemKeyDown;
    bool up = type == CoreAcceleratorKeyEventType_KeyUp || type == CoreAcceleratorKeyEventType_SystemKeyUp;
    if (!down && !up) return S_OK;   // characters, dead keys: the key itself decides
    if (GhReShadeModule()) {   // ReShade's turn first (its overlay, shortcuts): the generic key, as a window message
        bool rsSys = type == CoreAcceleratorKeyEventType_SystemKeyDown || type == CoreAcceleratorKeyEventType_SystemKeyUp;
        UINT rmsg = down ? (rsSys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (rsSys ? WM_SYSKEYUP : WM_KEYUP);
        LPARAM lp = 1 | (LPARAM(ks.ScanCode & 0xFF) << 16) | (ks.IsExtendedKey ? (1 << 24) : 0) |
                    (ks.WasKeyDown || up ? (LPARAM(1) << 30) : 0) | (up ? (LPARAM(1) << 31) : 0);
        if (RsFeed(rmsg, WPARAM(UINT(vkey) & 0xFF), lp)) {
            Microsoft::WRL::ComPtr<ICoreWindowEventArgs> h;
            if (SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&h)))) h->put_Handled(true);
            return S_OK;
        }
    }
    bool sys = type == CoreAcceleratorKeyEventType_SystemKeyDown || type == CoreAcceleratorKeyEventType_SystemKeyUp;
    UINT vk = UINT(vkey) & 0xFF, scan = ks.ScanCode;
    bool ext = ks.IsExtendedKey != 0;
    if (vk == VK_SHIFT) vk = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
    else if (vk == VK_CONTROL) vk = ext ? VK_RCONTROL : VK_LCONTROL;
    else if (vk == VK_MENU) vk = ext ? VK_RMENU : VK_LMENU;
    if (down && ks.WasKeyDown && FindMod(vk)) return S_OK;   // modifier auto-repeat
    static ULONGLONG lastStep[256];
    ULONGLONG now = GetTickCount64();
    if (down && ks.WasKeyDown && g_keyTaken[vk] && g_keyRepeatMs) {   // a held hotkey: paced
        if (now - lastStep[vk] < g_keyRepeatMs) {
            Microsoft::WRL::ComPtr<ICoreWindowEventArgs> h;
            if (SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&h)))) h->put_Handled(true);
            return S_OK;
        }
    }
    if (down) lastStep[vk] = now;
    g_keyDown[vk] = down;
    if (InterlockedIncrement(&g_accelKeys) == 1) Log("keyboard: first key from FH3's window events (vk 0x%02X) - hotkey keys kept from the game", vk);
    KBDLLHOOKSTRUCT k{};
    k.vkCode = vk;
    k.scanCode = scan;
    k.flags = (ext ? LLKHF_EXTENDED : 0) | (up ? LLKHF_UP : 0);
    k.time = GetTickCount();
    if (vk == VK_ESCAPE && now < g_escPassUntil) return S_OK;   // our pause's Esc (PrEscViaSettings): the game's
    UINT msg = down ? (sys ? WM_SYSKEYDOWN : WM_KEYDOWN) : (sys ? WM_SYSKEYUP : WM_KEYUP);
    t_keyFromGameWindow = true;   // (it came from the game window's own events: that window has the focus)
    LRESULT took = KeyHookProc(HC_ACTION, msg, reinterpret_cast<LPARAM>(&k));
    t_keyFromGameWindow = false;
    if (took) {
        Microsoft::WRL::ComPtr<ICoreWindowEventArgs> h;
        if (SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&h)))) h->put_Handled(true);
        if (InterlockedIncrement(&g_accelTaken) <= 3) Log("keyboard: vk 0x%02X %s kept from FH3", vk, up ? "up" : "down");
    }
    return S_OK;
}

// on the CoreWindow's thread (CoreKeyProc): the handler goes on its dispatcher, once
void RegisterAcceleratorKeys()
{
    if (g_accelTried) return;
    g_accelTried = true;
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        g_keyRepeatMs = GetPrivateProfileIntW(L"settings", L"key_repeat_ms", 150, ini);
    }
    using namespace ABI::Windows::UI::Core;
    using Microsoft::WRL::ComPtr;
    using Microsoft::WRL::Wrappers::HStringReference;
    ComPtr<ICoreWindowStatic> st;
    ComPtr<ICoreWindow> cw;
    ComPtr<ICoreDispatcher> disp;
    ComPtr<ICoreAcceleratorKeys> acc;
    HRESULT hr = RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Core_CoreWindow).Get(), IID_PPV_ARGS(&st));
    if (SUCCEEDED(hr)) hr = st->GetForCurrentThread(&cw);
    if (SUCCEEDED(hr) && !cw) hr = E_POINTER;
    if (SUCCEEDED(hr)) hr = cw->get_Dispatcher(&disp);
    if (SUCCEEDED(hr)) hr = disp.As(&acc);
    if (SUCCEEDED(hr)) {
        auto cb = Microsoft::WRL::Callback<ABI::Windows::Foundation::ITypedEventHandler<CoreDispatcher*, AcceleratorKeyEventArgs*>>(
            &OnAcceleratorKey);
        hr = cb ? acc->add_AcceleratorKeyActivated(cb.Get(), &g_accelToken) : E_OUTOFMEMORY;
    }
    g_accelOn = SUCCEEDED(hr);
    // ReShade: the window handle it registered, and the pointer events as mouse messages (RsFeed)
    if (cw) {
        ComPtr<ICoreWindowInterop> interop;
        if (SUCCEEDED(cw.As(&interop))) interop->get_WindowHandle(&g_coreHwnd);
    }
    if (cw && GhReShadeModule()) {
        using namespace ABI::Windows::UI::Input;
        using PtrHandler = ABI::Windows::Foundation::ITypedEventHandler<CoreWindow*, PointerEventArgs*>;
        auto handled = [](IPointerEventArgs* e) {
            ComPtr<ICoreWindowEventArgs> h;
            if (e && SUCCEEDED(e->QueryInterface(IID_PPV_ARGS(&h)))) h->put_Handled(true);
        };
        auto button = Microsoft::WRL::Callback<PtrHandler>([handled](ICoreWindow*, IPointerEventArgs* e) -> HRESULT {
            ComPtr<IPointerPoint> pt;
            ComPtr<IPointerPointProperties> pp;
            PointerUpdateKind kind;
            if (!e || FAILED(e->get_CurrentPoint(&pt)) || FAILED(pt->get_Properties(&pp)) || FAILED(pp->get_PointerUpdateKind(&kind)))
                return S_OK;
            UINT msg = 0;
            WPARAM wp = 0;
            switch (kind) {
            case PointerUpdateKind_LeftButtonPressed: msg = WM_LBUTTONDOWN; break;
            case PointerUpdateKind_LeftButtonReleased: msg = WM_LBUTTONUP; break;
            case PointerUpdateKind_RightButtonPressed: msg = WM_RBUTTONDOWN; break;
            case PointerUpdateKind_RightButtonReleased: msg = WM_RBUTTONUP; break;
            case PointerUpdateKind_MiddleButtonPressed: msg = WM_MBUTTONDOWN; break;
            case PointerUpdateKind_MiddleButtonReleased: msg = WM_MBUTTONUP; break;
            case PointerUpdateKind_XButton1Pressed: msg = WM_XBUTTONDOWN, wp = MAKEWPARAM(0, XBUTTON1); break;
            case PointerUpdateKind_XButton1Released: msg = WM_XBUTTONUP, wp = MAKEWPARAM(0, XBUTTON1); break;
            case PointerUpdateKind_XButton2Pressed: msg = WM_XBUTTONDOWN, wp = MAKEWPARAM(0, XBUTTON2); break;
            case PointerUpdateKind_XButton2Released: msg = WM_XBUTTONUP, wp = MAKEWPARAM(0, XBUTTON2); break;
            default: msg = WM_MOUSEMOVE; break;   // (a move, or a press / release reported as "other")
            }
            if (RsFeed(msg, wp, 0)) handled(e);
            return S_OK;
        });
        auto wheel = Microsoft::WRL::Callback<PtrHandler>([handled](ICoreWindow*, IPointerEventArgs* e) -> HRESULT {
            ComPtr<IPointerPoint> pt;
            ComPtr<IPointerPointProperties> pp;
            INT32 delta = 0;
            if (!e || FAILED(e->get_CurrentPoint(&pt)) || FAILED(pt->get_Properties(&pp)) || FAILED(pp->get_MouseWheelDelta(&delta)))
                return S_OK;
            if (RsFeed(WM_MOUSEWHEEL, MAKEWPARAM(0, SHORT(delta)), 0)) handled(e);
            return S_OK;
        });
        EventRegistrationToken t1, t2, t3, t4;
        HRESULT p1 = button ? cw->add_PointerPressed(button.Get(), &t1) : E_OUTOFMEMORY;
        HRESULT p2 = button ? cw->add_PointerReleased(button.Get(), &t2) : E_OUTOFMEMORY;
        HRESULT p3 = button ? cw->add_PointerMoved(button.Get(), &t3) : E_OUTOFMEMORY;
        HRESULT p4 = wheel ? cw->add_PointerWheelChanged(wheel.Get(), &t4) : E_OUTOFMEMORY;
        Log("reshade: keys and mouse handed to ReShade from FH3's window %p (pointer events 0x%08lx 0x%08lx 0x%08lx 0x%08lx)",
            (void*)g_coreHwnd, p1, p2, p3, p4);
    }
    // the window's activation, for OurWindowFocused (joystick hotkeys): now, then on each change
    if (cw) {
        ComPtr<ICoreWindow5> cw5;
        CoreWindowActivationMode mode;
        if (SUCCEEDED(cw.As(&cw5)) && SUCCEEDED(cw5->get_ActivationMode(&mode)))
            g_coreActive = mode == CoreWindowActivationMode_ActivatedInForeground ? 1 : 0;
        auto ab = Microsoft::WRL::Callback<ABI::Windows::Foundation::ITypedEventHandler<CoreWindow*, WindowActivatedEventArgs*>>(
            [](ICoreWindow*, IWindowActivatedEventArgs* e) -> HRESULT {
                CoreWindowActivationState s;
                if (e && SUCCEEDED(e->get_WindowActivationState(&s))) {
                    LONG on = s != CoreWindowActivationState_Deactivated;
                    if (InterlockedExchange(&g_coreActive, on) != on) Log("window: FH3 %s", on ? "activated" : "deactivated");
                    // a modifier's release that went to another window (Alt+Tab ...) left it "held": every hotkey
                    // then had an extra modifier and matched nothing (2026-10-28) - all of them up on each change
                    bool stuck = false;
                    for (auto& m : g_mods) stuck = stuck || m.st != MOD_UP, m.st = MOD_UP;
                    g_heldCount = 0;
                    StopModTimer();
                    UpdateModFlags();
                    if (stuck) Log("keyboard: modifier keys reset (one was still down when FH3 %s)", on ? "got the focus" : "lost it");
                }
                return S_OK;
            });
        EventRegistrationToken t;
        HRESULT ha = ab ? cw->add_Activated(ab.Get(), &t) : E_OUTOFMEMORY;
        Log("window: FH3's activation events %s (0x%08lx); active now: %ld", SUCCEEDED(ha) ? "hooked" : "NOT hooked", ha, g_coreActive);
    }
    Log("keyboard: FH3's window key events (AcceleratorKeyActivated) %s (0x%08lx, thread %lu); held hotkeys repeat every %lu ms",
        SUCCEEDED(hr) ? "hooked" : "NOT hooked - the game keeps seeing hotkey keys", hr, GetCurrentThreadId(), g_keyRepeatMs);
}

LRESULT CALLBACK CoreKeyProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    WNDPROC orig = SubProcOf(w);
    if (msg == kKeyStateMsg) {
        RegisterAcceleratorKeys();   // (once, here: it has to happen on this thread)
        if (g_accelOn) return 0;     // the window's own key events deliver the keys now
        // on the game window's thread: its keyboard state against the last one, while no key message reaches us
        // A key held down only shows as "down" here, with none of the auto-repeats a hook or a key message brings, so
        // a held step hotkey (seat, sizes) moved once like a tap (2026-10-28): the repeats are made here, at the
        // keyboard's own delay and rate, for keys this route saw go down.
        static ULONGLONG nextRepeat[256];
        static bool fromState[256];
        static DWORD repDelay, repEvery;
        if (!repDelay) {
            DWORD dl = 1, sp = 31;
            SystemParametersInfoW(SPI_GETKEYBOARDDELAY, 0, &dl, 0);   // 0..3 = 250..1000 ms
            SystemParametersInfoW(SPI_GETKEYBOARDSPEED, 0, &sp, 0);   // 0..31 = ~2.5..30 per second
            repDelay = 250 * (dl + 1);
            repEvery = DWORD(1000.f / (2.5f + sp * (27.5f / 31.f)));
        }
        ULONGLONG now = GetTickCount64();
        BYTE ks[256];
        if (GetKeyboardState(ks)) {
            for (int vk = 8; vk < 256; vk++) {
                if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;
                bool d = (ks[vk] & 0x80) != 0;
                if (d && g_keyDown[vk] && fromState[vk] && !FindMod(vk) && now >= nextRepeat[vk]) {
                    nextRepeat[vk] = now + repEvery;
                    bool alt = (ks[VK_LMENU] | ks[VK_RMENU]) & 0x80;
                    FeedKey(UINT(vk), MapVirtualKeyW(UINT(vk), MAPVK_VK_TO_VSC), false, false, alt ? WM_SYSKEYDOWN : WM_KEYDOWN, nullptr);
                    continue;
                }
                if (d == (g_keyDown[vk] != 0)) continue;
                g_keyDown[vk] = d;
                fromState[vk] = d;
                nextRepeat[vk] = now + repDelay;
                if (d && InterlockedIncrement(&g_stateKeys) == 1) Log("keyboard: first key from the game thread's key state (vk 0x%02X)", vk);
                bool alt = (ks[VK_LMENU] | ks[VK_RMENU]) & 0x80;
                FeedKey(UINT(vk), MapVirtualKeyW(UINT(vk), MAPVK_VK_TO_VSC), false, !d,
                        d ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : (alt ? WM_SYSKEYUP : WM_KEYUP), nullptr);
            }
        }
        return 0;
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        UINT vk = UINT(wp) & 0xFF, scan = (UINT(lp) >> 16) & 0xFF;
        bool ext = (lp >> 24) & 1, up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
        if (vk == VK_SHIFT) vk = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
        else if (vk == VK_CONTROL) vk = ext ? VK_RCONTROL : VK_LCONTROL;
        else if (vk == VK_MENU) vk = ext ? VK_RMENU : VK_LMENU;
        if (!up && (lp >> 30) & 1 && FindMod(vk)) return orig ? CallWindowProcW(orig, w, msg, wp, lp) : 0;   // modifier auto-repeat
        if (g_accelOn || (t_lastFed.message == msg && t_lastFed.wParam == wp && t_lastFed.lParam == lp))   // the key events / the pump have it
            return orig ? CallWindowProcW(orig, w, msg, wp, lp) : DefWindowProcW(w, msg, wp, lp);
        g_keyDown[vk] = !up;
        if (InterlockedIncrement(&g_coreKeys) == 1) {
            wchar_t cls[64] = L"?";
            GetClassNameW(w, cls, 64);
            Log("keyboard: first key from FH3's window %p '%ls' (vk 0x%02X) - hotkeys from the game window", w, cls, vk);
        }
        bool swallow = false;
        FeedKey(vk, scan, ext, up, msg, &swallow);
        if (swallow) return 0;   // a hotkey's: the game never sees it
    }
    return orig ? CallWindowProcW(orig, w, msg, wp, lp) : DefWindowProcW(w, msg, wp, lp);
}

BOOL CALLBACK FindCoreWnd(HWND top, LPARAM out)
{
    wchar_t cls[64];
    DWORD pid = 0;
    HWND c = GetClassNameW(top, cls, 64) && !wcscmp(cls, L"Windows.UI.Core.CoreWindow") ? top
             : FindWindowExW(top, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);   // windowed: inside the frame
    if (c) GetWindowThreadProcessId(c, &pid);
    if (c && pid == GetCurrentProcessId()) {
        *reinterpret_cast<HWND*>(out) = c;
        return FALSE;
    }
    return TRUE;
}

void SubclassOne(HWND w, int depth)
{
    static HWND seen[64];
    static int nSeen;
    for (int i = 0; i < nSeen; i++)
        if (seen[i] == w) return;
    if (nSeen < 64) seen[nSeen++] = w;
    wchar_t cls[64] = L"?";
    GetClassNameW(w, cls, 64);
    DWORD pid = 0, tid = GetWindowThreadProcessId(w, &pid);
    bool ours = pid == GetCurrentProcessId();
    bool done = false;
    if (ours && g_subN < kMaxSub && !SubProcOf(w)) {
        WNDPROC old = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(w, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&CoreKeyProc)));
        if (old) {
            g_subWnd[g_subN] = w;
            g_subProc[g_subN] = old;
            InterlockedIncrement(&g_subN);
            done = true;
        }
    }
    Log("keyboard: %*swindow %p '%ls' thread %lu%s%s", depth * 2, "", w, cls, tid, ours ? "" : " (another process)",
        done ? " - subclassed" : ours ? " - NOT subclassed" : "");
}

BOOL CALLBACK SubclassChild(HWND w, LPARAM depth)
{
    SubclassOne(w, int(depth));
    return TRUE;
}

// subclass FH3's window and its children once it exists (again if the game makes a new one)
void HookCoreWindow()
{
    if (g_coreWnd && IsWindow(g_coreWnd)) {
        EnumChildWindows(g_coreWnd, SubclassChild, 2);   // children made later (only new ones are logged)
        return;
    }
    HWND c = nullptr;
    EnumWindows(FindCoreWnd, reinterpret_cast<LPARAM>(&c));
    if (!c) return;
    g_coreWnd = c;
    HWND root = GetAncestor(c, GA_ROOT);
    if (root && root != c) SubclassOne(root, 0);   // windowed: the frame (ApplicationFrameHost's - only logged)
    SubclassOne(c, 1);
    EnumChildWindows(c, SubclassChild, 2);
}

// v5: no key ever passed those libraries' PeekMessageW / GetMessageW (12:21) - the window thread's messages come off
// the queue elsewhere (TextInputFramework, combase and twinapi import them too). Every PeekMessageW / GetMessageW in
// the process ends in user32 calling win32u's NtUserPeekMessage / NtUserGetMessage, so the message route now sits
// there: user32's own two imports are redirected (all callers at once); the libraries keep only the key-state ones.
// v4: hiding a hotkey's keys from FH3. FH3 itself imports no keyboard functions: it reads keys through WinRT (the
// CoreWindow's key events or its key state). Both come from Windows' own UWP libraries in this process, which pull
// the window thread's messages and read key state through delay-loaded imports: Windows.UI.dll and CoreMessaging.dll
// (PeekMessageW / GetMessageW), Windows.UI.dll and InputHost.dll (GetKeyState / GetAsyncKeyState / GetKeyboardState).
// Those import slots are pointed at the wrappers below (in memory only; FH3's exe and the system files are untouched):
//  - every key message taken off the queue goes through KeyHookProc first; one a hotkey takes becomes WM_NULL, so no
//    key event is ever raised for it;
//  - while a hotkey holds a key, the key-state calls report it up.
// A key fed here isn't fed again by CoreKeyProc (the same message, dispatched) or the key-state route (g_keyDown).
bool g_keyTaken[256];                // KeyHookProc swallowed this key's down: hidden until its up
// (g_escPassUntil: above the window key events)
// An Esc the mod makes inside the game (PrEscInGame): until this time the key-state calls below report Esc held.
volatile ULONGLONG g_fakeEscUntil;
bool FakeEscNow(int vk) { return vk == VK_ESCAPE && GetTickCount64() < g_fakeEscUntil; }
// NtUserPeekMessage / NtUserGetMessage: PeekMessageW's / GetMessageW's arguments first; undocumented, so two more
// whole registers / stack slots are passed through untouched in case a Windows version adds one
using PeekMessageWFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, UINT, ULONG_PTR);
using GetMessageWFn = BOOL(WINAPI*)(LPMSG, HWND, UINT, UINT, ULONG_PTR, ULONG_PTR);
using GetKeyStateFn = SHORT(WINAPI*)(int);
using GetKeyboardStateFn = BOOL(WINAPI*)(PBYTE);
PeekMessageWFn r_PeekMessageW;
GetMessageWFn r_GetMessageW;
GetKeyStateFn r_GetKeyState, r_GetAsyncKeyState;
GetKeyboardStateFn r_GetKeyboardState;
volatile LONG g_pumpKeys, g_pumpTaken, g_stateHidden;
thread_local MSG t_lastFed;          // the last key message fed from the pump (CoreKeyProc skips it if dispatched)

// a key message off the queue: through KeyHookProc; true = a hotkey took it (the caller blanks it)
bool PumpKey(MSG* m)
{
    UINT msg = m->message;
    if (msg != WM_KEYDOWN && msg != WM_SYSKEYDOWN && msg != WM_KEYUP && msg != WM_SYSKEYUP) return false;
    if (g_accelOn) return false;   // the window's key events have it (RegisterAcceleratorKeys)
    UINT vk = UINT(m->wParam) & 0xFF, scan = (UINT(m->lParam) >> 16) & 0xFF;
    bool ext = (m->lParam >> 24) & 1, up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
    if (vk == VK_SHIFT) vk = MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX);
    else if (vk == VK_CONTROL) vk = ext ? VK_RCONTROL : VK_LCONTROL;
    else if (vk == VK_MENU) vk = ext ? VK_RMENU : VK_LMENU;
    t_lastFed = *m;
    if (!up && (m->lParam >> 30) & 1 && FindMod(vk)) return false;   // modifier auto-repeat
    g_keyDown[vk] = !up;
    if (InterlockedIncrement(&g_pumpKeys) == 1) Log("keyboard: first key from the window thread's message pump (vk 0x%02X)", vk);
    KBDLLHOOKSTRUCT k{};
    k.vkCode = vk;
    k.scanCode = scan;
    k.flags = (ext ? LLKHF_EXTENDED : 0) | (up ? LLKHF_UP : 0);
    k.time = GetTickCount();
    // our own injected keys (tagged kInjectTag, as SendInput's extra info) pass to the game untouched, the Esc for the
    // pause above all
    if (ULONG_PTR(GetMessageExtraInfo()) == kInjectTag || (vk == VK_ESCAPE && GetTickCount64() < g_escPassUntil)) {
        k.flags |= LLKHF_INJECTED;
        k.dwExtraInfo = kInjectTag;
    }
    bool took = KeyHookProc(HC_ACTION, msg, reinterpret_cast<LPARAM>(&k)) != 0;
    if (took && InterlockedIncrement(&g_pumpTaken) <= 3) Log("keyboard: vk 0x%02X %s kept from FH3", vk, up ? "up" : "down");
    return took;
}

BOOL WINAPI Hook_PeekMessageW(LPMSG m, HWND w, UINT lo, UINT hi, UINT rm, ULONG_PTR x)
{
    BOOL r = r_PeekMessageW(m, w, lo, hi, rm, x);
    if (r && m && (rm & PM_REMOVE) && PumpKey(m)) m->message = WM_NULL;
    return r;
}

BOOL WINAPI Hook_GetMessageW(LPMSG m, HWND w, UINT lo, UINT hi, ULONG_PTR x, ULONG_PTR y)
{
    BOOL r = r_GetMessageW(m, w, lo, hi, x, y);
    if (r > 0 && m && PumpKey(m)) m->message = WM_NULL;
    return r;
}

bool Hidden(int vk) { return vk >= 0 && vk < 256 && g_keyTaken[vk]; }

SHORT WINAPI Hook_GetKeyState(int vk)
{
    SHORT s = r_GetKeyState(vk);
    if (FakeEscNow(vk)) return SHORT(0x8000 | (s & 1));
    if (Hidden(vk) && (s & 0x8000)) {
        InterlockedIncrement(&g_stateHidden);
        return SHORT(s & 1);
    }
    return s;
}

SHORT WINAPI Hook_GetAsyncKeyState(int vk)
{
    SHORT s = r_GetAsyncKeyState(vk);
    if (FakeEscNow(vk)) return SHORT(0x8000);
    if (Hidden(vk) && (s & 0x8000)) {
        InterlockedIncrement(&g_stateHidden);
        return 0;
    }
    return s;
}

BOOL WINAPI Hook_GetKeyboardState(PBYTE ks)
{
    BOOL r = r_GetKeyboardState(ks);
    if (r && ks)
        for (int vk = 0; vk < 256; vk++)
            if (g_keyTaken[vk]) ks[vk] &= 0x7F;
    if (r && ks && FakeEscNow(VK_ESCAPE)) ks[VK_ESCAPE] |= 0x80;
    return r;
}

// point one module's import slots for these names (normal and delay-loaded imports) at the wrappers
struct ImportWant { const char* name; void* fn; };
const ImportWant kKeyStateImports[] = {
    {"GetKeyState", (void*)&Hook_GetKeyState}, {"GetAsyncKeyState", (void*)&Hook_GetAsyncKeyState},
    {"GetKeyboardState", (void*)&Hook_GetKeyboardState}, {nullptr, nullptr}};
const ImportWant kPumpImports[] = {
    {"NtUserPeekMessage", (void*)&Hook_PeekMessageW}, {"NtUserGetMessage", (void*)&Hook_GetMessageW}, {nullptr, nullptr}};

int PatchModuleImports(HMODULE mod, const ImportWant* want)
{
    auto* b = reinterpret_cast<BYTE*>(mod);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(b + reinterpret_cast<IMAGE_DOS_HEADER*>(b)->e_lfanew);
    int n = 0;
    auto patch = [&](ULONGLONG* iat, const ULONGLONG* names) {
        for (size_t i = 0; names[i]; i++) {
            if (names[i] >> 63) continue;   // by ordinal
            const char* fn = reinterpret_cast<const char*>(b + (names[i] & 0xFFFFFFFF) + 2);
            for (const ImportWant* w = want; w->name; w++)
                if (!strcmp(fn, w->name) && iat[i] != reinterpret_cast<ULONGLONG>(w->fn)) {
                    DWORD old;
                    if (VirtualProtect(&iat[i], 8, PAGE_READWRITE, &old)) {
                        iat[i] = reinterpret_cast<ULONGLONG>(w->fn);
                        VirtualProtect(&iat[i], 8, old, &old);
                        n++;
                    }
                }
        }
    };
    auto& dd = nt->OptionalHeader.DataDirectory;
    if (dd[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress)
        for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(b + dd[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress); d->Name; d++)
            patch(reinterpret_cast<ULONGLONG*>(b + d->FirstThunk),
                  reinterpret_cast<const ULONGLONG*>(b + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk)));
    if (dd[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress)
        for (auto* d = reinterpret_cast<IMAGE_DELAYLOAD_DESCRIPTOR*>(b + dd[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress); d->DllNameRVA; d++)
            patch(reinterpret_cast<ULONGLONG*>(b + d->ImportAddressTableRVA), reinterpret_cast<const ULONGLONG*>(b + d->ImportNameTableRVA));
    return n;
}

int PatchImportsGuarded(HMODULE m, const ImportWant* want)
{
    __try {
        return PatchModuleImports(m, want);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// once each of the three modules is loaded (FH3 loads them as its window comes up)
void HookUwpInput()
{
    static bool done[3];
    static const wchar_t* mods[3] = {L"Windows.UI.dll", L"CoreMessaging.dll", L"InputHost.dll"};
    if (!r_PeekMessageW) {
        HMODULE u = LoadLibraryW(L"user32.dll"), w = LoadLibraryW(L"win32u.dll");
        r_PeekMessageW = reinterpret_cast<PeekMessageWFn>(GetProcAddress(w, "NtUserPeekMessage"));
        r_GetMessageW = reinterpret_cast<GetMessageWFn>(GetProcAddress(w, "NtUserGetMessage"));
        r_GetKeyState = reinterpret_cast<GetKeyStateFn>(GetProcAddress(u, "GetKeyState"));
        r_GetAsyncKeyState = reinterpret_cast<GetKeyStateFn>(GetProcAddress(u, "GetAsyncKeyState"));
        r_GetKeyboardState = reinterpret_cast<GetKeyboardStateFn>(GetProcAddress(u, "GetKeyboardState"));
        if (!r_PeekMessageW || !r_GetMessageW || !r_GetKeyState || !r_GetAsyncKeyState || !r_GetKeyboardState) {
            Log("keyboard: user32 functions not found - FH3 keeps seeing hotkey keys");
            done[0] = done[1] = done[2] = true;
            return;
        }
    }
    for (int i = 0; i < 3; i++) {
        if (done[i]) continue;
        HMODULE m = GetModuleHandleW(mods[i]);
        if (!m) continue;
        done[i] = true;
        int n = PatchImportsGuarded(m, kKeyStateImports);
        Log("keyboard: %ls - %d key-state import(s) redirected", mods[i], n);
    }
    static bool pumpDone;
    if (!pumpDone) {
        pumpDone = true;
        int n = PatchImportsGuarded(GetModuleHandleW(L"user32.dll"), kPumpImports);
        Log("keyboard: user32.dll - %d message import(s) of win32u redirected%s", n, n == 2 ? " (hotkey keys hidden from FH3)" : " - EXPECTED 2");
    }
}

DWORD WINAPI KeyPollThread(LPVOID)
{
    g_keysPolled = true;
    Log("keyboard: no low-level hooks in FH3's sandbox - keys from FH3's window, and polled for the status window");
    bool was[256] = {};
    bool said = false;
    ULONGLONG lastFind = 0;
    for (;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 5, QS_ALLINPUT);   // (the modifier timer is a thread timer)
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        ULONGLONG now = GetTickCount64();
        if (now - lastFind >= 1000) {
            lastFind = now;
            HookCoreWindow();
            HookUwpInput();
        }
        // the game window has the focus: its own keys come through CoreKeyProc (no polling: no double presses)
        HWND fg = GetForegroundWindow();
        bool gameFocus = g_coreWnd && (fg == g_coreWnd || GetAncestor(g_coreWnd, GA_ROOT) == fg);
        if (gameFocus && !g_accelOn) PostMessageW(g_coreWnd, kKeyStateMsg, 0, 0);   // the key-state route, until the key events are in (see CoreKeyProc)
        for (int vk = 8; vk < 256; vk++) {
            if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU) continue;   // the left / right ones come too
            bool d = !gameFocus && (GetAsyncKeyState(vk) & 0x8000) != 0;
            if (d == was[vk]) continue;
            was[vk] = d;
            if (d && !said) {
                said = true;
                Log("keyboard: first key seen (vk 0x%02X, FH3 %s)", vk, OurWindowFocused() ? "focused" : "NOT focused");
            }
            KBDLLHOOKSTRUCT k{};
            k.vkCode = DWORD(vk);
            k.scanCode = MapVirtualKeyW(UINT(vk), MAPVK_VK_TO_VSC);
            k.flags = d ? 0 : LLKHF_UP;
            k.time = GetTickCount();
            bool alt = was[VK_LMENU] || was[VK_RMENU];
            KeyHookProc(HC_ACTION, d ? (alt ? WM_SYSKEYDOWN : WM_KEYDOWN) : (alt ? WM_SYSKEYUP : WM_KEYUP), reinterpret_cast<LPARAM>(&k));
        }
    }
}

#define GH_MENU_GAME "FH3"
#define GH_MENU_PHOTOS   // View > "3D photos": the 3D photo viewer (xrhook ghphoto.inc, 2026-12-11)
#define GH_MENU_CAR_EXPO   // the Cockpit page's "Exposure (saved per car)" row (2026-11-16)
#define GH_MENU_MENU_SIZE   // View: "Menu size" (XrMenuZoom, FH3 / FH4 2026-12-13)
#define GH_MENU_GLOBAL_EXPO   // the View page's "Exposure (global)" row (FH3 / FH4 2026-12-13)
#define GH_MENU_RES        // Video > Resolution: preset and render scale, live (2026-12-04; defined below)
#define GH_MENU_LEARN      // its learning mode row
#define GH_MENU_HALF       // the Video page's Half rate row (live)
#define GH_MENU_APPLY      // Apply rows (FH4 resizes inside a pause)
#define GH_MENU_WELCOME    // the new-headset welcome: trim, upscaler, then learning mode (12-04, from FH6)
// ... opened once the player drives (the game's HUD scene, the game in front): at the boot and title screens the menu took
// the buttons the game needs to get in, and the trim is applied in the game's pause (GrayHorizon 2026-12-04)
bool LiveInMenu() { return g_uiSceneOn ? UiSceneMenu() : GamePaused(); }
bool WelcomeReady()
{
    char sc[64];
    // (FH3: its scene ids change between sessions) driving as PrScene tells it: the cockpit or the chase view (2026-12-17:
    // the cockpit alone - a new headset driven in the chase view never got its welcome, so learning mode never started)
    if (!g_uiSceneOn) return !GamePaused() && (g_inCockpit || g_inChase) && !BinkVideoNow() && (OurWindowFocused() || XrHeadsetFocused());
    return ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "Hud") && (OurWindowFocused() || XrHeadsetFocused());
}
#define GH_MENU_WELCOME_READY() WelcomeReady()
#define GH_MENU_FULL_OUT_OF_REACH() XrFullRateOutOfReach()   // (the summary: no full-rate choice then)
#define GH_MENU_LEARN_DONE // learning mode's summary page, at the pause after it ends (from FH4, 2026-12-06)
bool LearnDoneReady()   // the game's pause menu, the game in front
{
    char sc[64];
    if (!g_uiSceneOn) return GamePaused() && (OurWindowFocused() || XrHeadsetFocused());   // (FH3: its scene ids change between sessions)
    return ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "PauseMenuTiled") && (OurWindowFocused() || XrHeadsetFocused());
}
#define GH_MENU_LEARN_DONE_READY() LearnDoneReady()
bool ResMenuPct(int* pct, bool* pending);
const char* ResMenuPresetName(int pct);
void ResMenuPresetStep(int dir);
void ResMenuScaleStep(int dir);
void ResMenuApply();
bool ResMenuApplyNeeded();
void MenuHalfToggle();
bool ResMenuLearnOn();
void ResMenuLearnText(char* v, size_t cap);
void ResMenuLearnToggle();
int ResMenuAutoHalf();
void ResMenuAutoHalfStep(int dir);
bool ResMenuRateText(bool half, char* v, size_t cap);
void ResMenuUseRate(bool half);
bool ResMenuTrimOk();
int ResMenuTrimPct(int i);
void ResMenuTrimStep(int i, int dir);
bool ResMenuBusy();
bool ResMenuUpscaler();
bool ResMenuHsPct(int* pct, int* fullW, int* fullH);
void ResMenuHsStep(int dir);
bool ResMenuSizes(UINT* ow, UINT* oh, UINT* rw, UINT* rh);
void ResMenuUpText(char* v, size_t cap);
void ResMenuUpStep(int dir);
bool ResMenuDlssRunning();
void ResMenuPresetText(char* v, size_t cap);
void ResMenuDlssPresetStep(int dir);
#define GH_MENU_TAA_ON() TaaEnabled()
#include "ghmenu.inc"   // the in-headset menu

// ---- live render size, inside a pause (2026-12-03) ------------------------------------------------------------------
// FH4 resizes cleanly while paused (120 flips in the pause menu: no crash, VRAM settled), but not while it draws the world
// (two crashes in ~120 flips on its command-recording worker, ~32 MB of VRAM kept per resize). Its pause flag only
// reports a pause (CGameManager +0x28, set by CGameManager::SetPaused exe+0x2797300: writing it freezes nothing), so the
// real pause menu is used: from the driving scene ('Hud') Esc opens it, the size changes, Esc closes it again. Already in
// a menu: the size changes at once, nothing is pressed. Runs on its own thread (it waits on the game for up to a few s).
volatile LONG g_prBusy;
struct PrJob { UINT w, h; bool escOk; float scale; UINT ow, oh; };   // ow / oh: new headset image size (0 = kept)
struct LiveTrim { bool chg; float t[4]; UINT fw, fh; bool full; };   // a new trim (top, bottom, nose side, outer) and the untrimmed size
// (full: a new untrimmed size with the trim kept - given exactly too, 2026-12-17: scaled from the rounded headset images
// it drifted, 7232 tall became 7200, and learning mode's drive check never saw its planned size)
LiveTrim g_prTrim;   // set by the caller before PausedResize (under g_prBusy): applied right before the resize
// FH3 (ui_scene off by default: its scene ids change between sessions): the scene from the pause flag - paused = the pause
// menu (or the map / photo mode: Esc leaves those too), not paused with the cockpit camera = driving, else neither
bool PrScene(char* sc, size_t cap)
{
    if (g_uiSceneOn) return ReadUiScene(sc, cap);
    // driving: the cockpit or the chase view (2026-12-05: the menu's Apply in the chase view said "neither driving nor in
    // a menu" - only the cockpit counted)
    strcpy_s(sc, cap, GamePaused() ? "PauseMenuTiled" : (g_inCockpit || g_inChase) && !BinkVideoNow() ? "Hud" : "Other");
    return true;
}
bool PrWaitScene(const char* want, DWORD ms, bool match)
{
    char sc[64];
    for (DWORD t = 0; t < ms; t += 20) {
        if (PrScene(sc, sizeof(sc)) && (strcmp(sc, want) == 0) == match) return true;
        Sleep(20);
    }
    return false;
}
// Esc for the game: only once the player has let go of the hotkey's modifiers (waits up to 2 s); key-ups for both Ctrls,
// Shifts and Alts first (harmless if they are up; the game must not see Ctrl+Shift+Esc); Esc held 60 ms - FH4 reads the
// keyboard once a frame, and a down / up in the same instant was missed (12-04: the menu stayed open, Esc then dead).
// FH3's sandbox: our own SendInput reaches nothing (2026-12-04: "Esc did not open the pause menu"). GrayHorizon Settings
// runs outside it (started from the desktop by LiveStartProgram, or beside the launcher) and presses the key for us: its
// window takes kEscMsg from the sandbox (2026-12-05). Its window: class fhvr_settings, the title naming FH3.
HWND SettingsWindowFh3()
{
    for (HWND h = FindWindowExW(nullptr, nullptr, L"fhvr_settings", nullptr); h; h = FindWindowExW(nullptr, h, L"fhvr_settings", nullptr)) {
        wchar_t t[256] = L"";
        GetWindowTextW(h, t, 256);
        if (wcsstr(t, L"Forza Horizon 3")) return h;
    }
    return nullptr;
}
bool PrEscViaSettings()
{
    static const UINT msg = RegisterWindowMessageW(L"GrayHorizon_PressEsc");
    constexpr WPARAM kMagic = 0x47484553;   // 'GHES' (fhvr_settings.cpp kEscMagic)
    static int told;
    HWND s = msg ? SettingsWindowFh3() : nullptr;
    if (!s) {
        if (!(told & 1)) Log("render size: GrayHorizon Settings is not open - Esc sent from the sandbox (it may not arrive)");
        told |= 1;
        return false;
    }
    g_escPassUntil = GetTickCount64() + 1000;   // (PumpKey: this Esc is the game's, not the menu's back key)
    if (!PostMessageW(s, msg, kMagic, 1)) {
        g_escPassUntil = 0;
        DWORD e = GetLastError();
        if (!(told & 2)) Log("render size: GrayHorizon Settings did not take the Esc message (%lu: an older Settings?) - Esc sent from the sandbox", e);
        told |= 2;
        return false;
    }
    Sleep(60);
    PostMessageW(s, msg, kMagic, 0);
    if (!(told & 4)) Log("render size: Esc pressed through GrayHorizon Settings (outside the game's sandbox)");
    told |= 4;
    return true;
}
// Esc made inside the game (2026-12-05, GrayHorizon: "if we can pass it through, couldn't we just make it?"): the mod sits in
// FH3's own message loop and key-state calls (HookUwpInput), so it posts the key's down and up to FH3's CoreWindow (the
// same process: the sandbox does not stop that) and reports Esc held to the key-state calls meanwhile. Whether FH3 takes
// a key made like this is what PrEsc finds out: the pause flag must change.
bool PrEscInGame()
{
    HWND w = g_coreWnd;
    if (!w || !IsWindow(w)) return false;
    ULONGLONG now = GetTickCount64();
    g_escPassUntil = now + 1000;   // (PumpKey: the game's, not the menu's back key)
    g_fakeEscUntil = now + 100;
    PostMessageW(w, WM_KEYDOWN, VK_ESCAPE, 0x00010001);   // repeat 1, scan 0x01
    Sleep(100);
    PostMessageW(w, WM_KEYUP, VK_ESCAPE, 0xC0010001);     // + previous state down, transition up
    return true;
}
void PrEsc()
{
    for (int t = 0; t < 100 && (g_modCtrl || g_modShift || g_modAlt); t++) Sleep(20);
    // (2026-12-05: FH3 reads its keys from the window's key events - AcceleratorKeyActivated - which a posted key message
    // never raises: "did nothing in 1.2 s". Off; kept for a game that reads the message route.)
    static int inGameWorks = 0;   // -1 not known yet, 1 FH3 took the made key, 0 it did not (then Settings, at once)
    if (inGameWorks != 0) {
        bool was = GamePaused();
        ULONGLONG t0 = GetTickCount64();
        if (PrEscInGame()) {
            while (GamePaused() == was && GetTickCount64() - t0 < 1200) Sleep(10);
            if (GamePaused() != was) {
                if (inGameWorks != 1) Log("render size: Esc made inside the game worked - the pause %s after %llu ms (GrayHorizon Settings not needed)",
                                          was ? "closed" : "opened", GetTickCount64() - t0);
                inGameWorks = 1;
                return;
            }
            if (inGameWorks == -1) {
                Log("render size: Esc made inside the game did nothing in 1.2 s - GrayHorizon Settings presses it from now on");
                inGameWorks = 0;
            } else {
                Log("render size: Esc made inside the game did nothing this time (it worked before) - GrayHorizon Settings tried");
            }
        }
    }
    if (PrEscViaSettings()) return;
    std::vector<INPUT> in;
    AddKey(in, VK_LCONTROL, 0x1D, 0, true);
    AddKey(in, VK_RCONTROL, 0x1D, LLKHF_EXTENDED, true);
    AddKey(in, VK_LSHIFT, 0x2A, 0, true);
    AddKey(in, VK_RSHIFT, 0x36, 0, true);
    AddKey(in, VK_LMENU, 0x38, 0, true);
    AddKey(in, VK_RMENU, 0x38, LLKHF_EXTENDED, true);
    AddKey(in, VK_ESCAPE, 0x01, 0, false);
    SendKeys(in);
    Sleep(60);
    in.clear();
    AddKey(in, VK_ESCAPE, 0x01, 0, true);
    SendKeys(in);
}
ULONGLONG g_prDoneMs;   // when the last change by the mod ended (LiveScaleTick: a resize after it is the game's own)
void PrDone()   // the change is over, whichever way: menus back to their 3D rules, the next change may start
{
    g_resizeFlat = false;
    g_prDoneMs = GetTickCount64();
    InterlockedExchange(&g_prBusy, 0);
}
DWORD WINAPI PausedResizeThread(LPVOID p)
{
    PrJob j = *static_cast<PrJob*>(p);
    delete static_cast<PrJob*>(p);
    char sc[64] = "";
    bool known = PrScene(sc, sizeof(sc));
    bool driving = known && !strcmp(sc, "Hud");
    bool opened = false;
    if (driving && !j.escOk) {   // (a live setting change waits for the player's own pause: LiveScaleTick)
        PrDone();
        return 0;
    }
    if (driving) {
        if (!OurWindowFocused()) {
            Log("render size: %ux%u not changed - the game window does not have the keyboard (Esc would go elsewhere)", j.w, j.h);
            XrToast("Resolution: click into the game window first");
            PrDone();
            return 0;
        }
        PrEsc();
        if (!PrWaitScene("PauseMenuTiled", 2000, true)) {
            PrScene(sc, sizeof(sc));
            Log("render size: %ux%u not changed - Esc did not open the pause menu (scene '%s')", j.w, j.h, sc);
            PrDone();
            return 0;
        }
        opened = true;
    } else if (!known || !(g_uiSceneOn ? UiSceneMenu() : GamePaused())) {
        Log("render size: %ux%u not changed - the game is neither driving nor in a menu (scene '%s')", j.w, j.h, sc);
        PrDone();
        return 0;
    }
    // The 3D pause menu (menu_view) goes to the flat screen for the change: the headset images are rebuilt with the new
    // size, and the old engine wanted the flat screen around a resize (GrayHorizon 2026-12-10). The 1.5 s settle below covers it.
    g_resizeFlat = true;
    // The menu being up is not enough (12-03: a resize 61 ms after the pause menu appeared crashed in the same recording
    // worker as the in-play crashes - the menu was still opening). The game keeps drawing the world behind the pause
    // menu (the main camera is set every frame there too), so what made the 120 flips in a settled pause menu safe is the
    // pause itself having settled: the pause flag held for 1.5 s (from the moment it is seen, opened by us or not).
    {
        ULONGLONG w0 = GetTickCount64(), pausedAt = 0;
        bool settled = false;
        for (;;) {
            ULONGLONG now = GetTickCount64();
            if (!GamePaused()) pausedAt = 0;
            else if (!pausedAt) pausedAt = now;
            if (pausedAt && now - pausedAt >= 1500) { settled = true; break; }
            if (now - w0 > 5000) break;
            Sleep(20);
        }
        Log("render size: waited %llu ms - paused %d%s", GetTickCount64() - w0, int(GamePaused()),
            settled ? " (settled 1.5 s)" : " - the game did not stay paused: NOT resized");
        if (!settled) {
            if (opened && PrScene(sc, sizeof(sc)) && !strcmp(sc, "PauseMenuTiled")) PrEsc();
            PrDone();
            return 0;
        }
    }
    if (j.ow && j.oh) XrToolkitRestartWarn(j.ow, j.oh);   // (a restart coming: said first)
    ULONGLONG t0 = GetTickCount64();
    LiveTrim tr = g_prTrim;
    g_prTrim.chg = g_prTrim.full = false;
    float oldT[4] = {};
    UINT oldFw = 0, oldFh = 0;
    if (tr.chg || tr.full) {   // the frustums change with the trim: set right before the resize (a frame or two drawn between, in the pause)
        XrTrim(&oldT[0], &oldT[1]);
        XrTrimSides(&oldT[2], &oldT[3]);
        XrFullNow(&oldFw, &oldFh);
        XrSetTrimLive(tr.t[0], tr.t[1], tr.t[2], tr.t[3], tr.fw, tr.fh);
    }
    if (j.ow && j.oh) DxSetHeadsetSize(j.ow, j.oh);   // taken at the resize this request brings (dxhook DxOutputResized)
    bool asked = DxRequestRenderSize(j.w, j.h), done = false;
    for (int i = 0; asked && i < 150 && !done; i++) {   // up to 3 s for the game to take the new size
        unsigned w = 0, h = 0;
        done = DxGameSize(&w, &h) && w == j.w && h == j.h;
        if (!done) Sleep(20);
    }
    if (done) Sleep(250);   // the rebuilt targets settle before the game runs on
    if (done && j.scale > 0.f) DxSetUpscaleScale(j.scale);
    if (!done && j.ow) DxSetHeadsetSize(0, 0);   // (not taken: it must not ride along with some later resize)
    if (tr.chg || tr.full) {
        if (!done) XrSetTrimLive(oldT[0], oldT[1], oldT[2], oldT[3], oldFw, oldFh);   // (the old size stays: so does its trim)
        XrTrimFreshEnd();
    }
    Log("render size: %ux%u %s in %llu ms (%s)", j.w, j.h, done ? "done" : asked ? "NOT reached" : "not asked for",
        GetTickCount64() - t0, opened ? "inside the pause menu the mod opened" : "in a menu already");
    if (done && !opened) {   // learning mode's next step, in the player's own pause: say so (GrayHorizon 2026-12-04)
        int st = 0, mx = 0;
        bool hf = false;
        if (XrTuneStatus(&st, &mx, &hf)) XrToastFor(5000, "Unpause to continue learning mode");
    }
    if (opened) {
        if (PrScene(sc, sizeof(sc)) && !strcmp(sc, "PauseMenuTiled")) {
            PrEsc();
            if (!PrWaitScene("PauseMenuTiled", 2000, false)) Log("render size: the pause menu did not close - left open");
        } else {
            Log("render size: the pause menu is no longer up (scene '%s') - nothing pressed", sc);
        }
    }
    PrDone();
    return 0;
}
// Change the render size inside a pause; false if one is already in progress.
// escOk: from the driving scene, Esc opens the pause menu for it (the test key); else only inside a menu.
// scale: the render scale this size is (upscaler status), 0 = not a scale change.
bool PausedResize(UINT w, UINT h, bool escOk = true, float scale = 0.f, UINT ow = 0, UINT oh = 0)
{
    if (InterlockedCompareExchange(&g_prBusy, 1, 0)) return false;
    HANDLE t = CreateThread(nullptr, 0, PausedResizeThread, new PrJob{w, h, escOk, scale, ow, oh}, 0, nullptr);
    if (!t) {
        PrDone();
        return false;
    }
    CloseHandle(t);
    return true;
}
// ---- live render scale (2026-12-04) ----------------------------------------------------------------------------------
// With DLSS / FSR the headset images stay the size they are and only the game's render size follows the render scale, so
// a new upscale_scale (GrayHorizon Settings, or the ini by hand) can apply while the game runs: the next time the game is
// in a menu or paused, the size changes there (never from the driving scene: no Esc is pressed for it). Read as at start
// (this headset's upscale_scale, else [settings]; at half rate its upscale_scale_half); only a change from the value read
// at start counts, so a size picked by Automatic or learning mode stays until the player moves the slider.
// Not during a learning drive (its records need one size for the whole drive).
float g_iniScaleStart = -1.f;     // what IniRenderScale said at start
float IniRenderScale(const wchar_t* ini)
{
    wchar_t us[16];
    XrHsString(ini, L"upscale_scale", L"0.67", us, 16);
    float sc = float(_wtof(us));
    if (sc < 0.33f || sc > 1.f) sc = 0.67f;
    XrHsHalfScaleGet(ini, &sc);
    return sc;
}
// the render size for a scale, as at start: multiples of 8, raised until both sides are at least 640
bool ScaleToSize(unsigned ow, unsigned oh, float* sc, UINT* w, UINT* h)
{
    *w = UINT(float(ow) * *sc + 4.f) & ~7u, *h = UINT(float(oh) * *sc + 4.f) & ~7u;
    while ((*w < 640 || *h < 640) && *sc < 1.f) {
        *sc = fminf(1.f, *sc + 0.01f);
        *w = UINT(float(ow) * *sc + 4.f) & ~7u, *h = UINT(float(oh) * *sc + 4.f) & ~7u;
    }
    return *w >= 640 && *h >= 640 && *w <= ow && *h <= oh;
}
// ---- live headset resolution (2026-12-04) -----------------------------------------------------------------------------
// The headset's own size (Manual: [resolutions(_canted)(_half)] for this headset, or a fixed resolution=WxH) changes live
// too, as the render scale: a change from the value read at start applies at the next pause. It is the untrimmed size;
// the headset images are that with trim_* taken off, rounded and raised to 640 as at start. With DLSS / FSR the render
// size is the render scale of that; without, the render size is the headset image size (the eye images follow it).
wchar_t g_resStart[32];        // the headset's own size at start ("" = none: Automatic / learning picked it)
bool g_resStartSet;
// The headset image size (and its untrimmed size) from before the game changed its size by itself: LiveTarget asks for it
// until it is reached. Without an upscaler the headset images follow the game's picture, so the size in use says nothing
// then (2026-12-23, a player's FH3: 3544x3872 -> 4096x2160 before driving, "goes back at the pause" - and never did).
struct SizeBack { UINT ow, oh, fw, fh; } g_sizeBack;
int HsMode(const wchar_t* ini)   // XrFullSize's per-eye mode: 0 canted, 1 off-center, 2 both eyes
{
    return GetPrivateProfileIntW(L"settings", L"per_eye", 0, ini) == 0 ? 2 : GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0 ? 0 : 1;
}
// the headset's own size now, as text ("" = none) and parsed
// the headset whose settings are in use: the one in VR once seen (a module swapped since the launch: live, 2026-12-04)
const wchar_t* HsId() { return g_headsetNow[0] ? g_headsetNow : g_launchHeadset; }
bool HsOwnRes(const wchar_t* ini, wchar_t* txt, size_t cap, int* w, int* h)
{
    txt[0] = 0;
    wchar_t mode[32];
    GetPrivateProfileStringW(L"settings", L"resolution", L"auto", mode, 32, ini);
    int tw = 0, th = 0;
    bool ok = _wcsicmp(mode, L"auto") ? swscanf_s(mode, L"%dx%d", &tw, &th) == 2 : LookupResolution(ini, HsId(), &tw, &th);
    if (!ok || tw < 64 || th < 64) return false;
    swprintf_s(txt, cap, L"%dx%d", tw, th);
    *w = tw, *h = th;
    return true;
}
// untrimmed -> the headset image, as at start (trims, multiples of 8, at least 640 on both sides)
// The ini's trims (canted per-eye only, 0 - 40% each), as XrTrimHeight / XrTrimWidth read them at start
void IniTrims(const wchar_t* ini, float t[4])
{
    static const wchar_t* keys[4] = {L"trim_top", L"trim_bottom", L"trim_inner", L"trim_outer"};
    for (int i = 0; i < 4; i++) {
        wchar_t v[32];
        XrHsString(ini, keys[i], L"0", v, 32);
        float f = float(_wtof(v)) / 100.f;
        t[i] = !(f > 0.f) || !g_perEye || !g_canted ? 0.f : f > 0.4f ? 0.4f : f;
    }
}
// [settings] wide_screen=1 (hidden, 2026-12-23, asked for by a player): the headset images 16:9 with the same number of
// pixels, so FH3 lays its menus and HUD out as on a monitor. The view in the headset keeps its field of view.
bool g_wideScreen;
void WideShape(int* w, int* h)
{
    if (!g_wideScreen || *w <= 0 || *h <= 0) return;
    double px = double(*w) * double(*h);
    *w = int(sqrt(px * 16.0 / 9.0) + 0.5), *h = int(sqrt(px * 9.0 / 16.0) + 0.5);
}
void HsTrimmed(int uw, int uh, UINT* ow, UINT* oh, const float* tr = nullptr)
{
    float t = 0.f, b = 0.f, in = 0.f, out = 0.f;
    XrTrim(&t, &b);
    XrTrimSides(&in, &out);
    if (tr) t = tr[0], b = tr[1], in = tr[2], out = tr[3];
    int w = int(float(uw) * (1.f - in - out) + 0.5f), h = int(float(uh) * (1.f - t - b) + 0.5f);
    WideShape(&w, &h);
    w = (w + 4) & ~7, h = (h + 4) & ~7;
    if (w > 0 && h > 0 && (w < 640 || h < 640)) {
        float k = fmaxf(640.f / float(w), 640.f / float(h));
        w = (int(ceilf(float(w) * k)) + 7) & ~7, h = (int(ceilf(float(h) * k)) + 7) & ~7;
    }
    *ow = UINT(w), *oh = UINT(h);
}
// the headset image size now (the upscaler's output, else the headset images as made - after the upscaler went off live
// they are bigger than the game's picture until Apply - else the game's size)
bool HsNow(unsigned* ow, unsigned* oh)
{
    return DxUpscaleOutput(ow, oh) || XrEyeImageSize(ow, oh) || DxGameSize(ow, oh);
}
// What the ini asks for now: headset image size, render size and scale. Only what changed since start counts; the rest
// stays as it is (a size or scale picked by Automatic or learning mode is kept). False = no usable size.
bool LiveTarget(const wchar_t* ini, UINT* ow, UINT* oh, UINT* rw, UINT* rh, float* use, float* scIni, LiveTrim* lt = nullptr)
{
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh)) return false;
    wchar_t txt[32];
    int uw = 0, uh = 0;
    bool own = HsOwnRes(ini, txt, 32, &uw, &uh);
    // the trim (2026-12-04): a change from the one in use counts; the headset image is the untrimmed size trimmed anew
    LiveTrim tl{};
    IniTrims(ini, tl.t);
    float cur[4] = {};
    XrTrim(&cur[0], &cur[1]);
    XrTrimSides(&cur[2], &cur[3]);
    for (int i = 0; i < 4; i++)
        if (fabsf(tl.t[i] - cur[i]) > 0.0005f) tl.chg = true;
    // learning mode's drive (2026-12-04, no restarts): its planned size and render scale, whatever the tables say
    int tuW = 0, tuH = 0;
    float tuSc = 0.f;
    bool tune = XrTuneDrive(ini, &tuW, &tuH, &tuSc);
    {   // learning mode just ended (done or stopped): the tables' size and render scale apply again, even when they are the
        // values from before it (2026-12-04: done at 100%, the game stayed at the last drive's 50%)
        static bool wasTune;
        if (wasTune && !tune) {
            g_resStart[0] = 0;
            g_iniScaleStart = 9.f;
            Log("live size: learning mode ended - its result (the headset's own size and render scale) applies at the next pause");
        }
        wasTune = tune;
    }
    bool sizeChg = own && g_resStartSet && wcscmp(txt, g_resStart);
    if (tune) sizeChg = true, uw = tuW, uh = tuH;
    bool back = g_sizeBack.ow && !sizeChg;
    if (sizeChg || tl.chg || back) {
        UINT fw = 0, fh = 0;
        if (sizeChg) fw = UINT(uw), fh = UINT(uh);
        else if (back) fw = g_sizeBack.fw, fh = g_sizeBack.fh;
        else XrFullNow(&fw, &fh);
        HsTrimmed(int(fw), int(fh), ow, oh, tl.t);
        if (back && !tl.chg) *ow = g_sizeBack.ow, *oh = g_sizeBack.oh;   // (exactly the one it was)
        tl.fw = (fw + 4) & ~7u, tl.fh = (fh + 4) & ~7u;
    } else
        *ow = co, *oh = coh;
    // (learning mode: its size is the untrimmed one, rounded - within 16 px of the size in use is that size, as TuneTick counts it)
    if (tune && !tl.chg && abs(int(*ow) - int(co)) <= 16 && abs(int(*oh) - int(coh)) <= 16) *ow = co, *oh = coh;
    tl.full = (sizeChg || back) && !tl.chg && (*ow != co || *oh != coh);   // (the headset images change: their untrimmed size given exactly)
    if (lt) *lt = tl;
    unsigned uo = 0, uoh = 0;
    if (!DxUpscaleOutput(&uo, &uoh)) {   // no upscaler: the game renders the headset image size
        *rw = *ow, *rh = *oh, *use = 0.f, *scIni = -1.f;
        return *ow >= 640 && *oh >= 640;
    }
    float sc = IniRenderScale(ini);
    *scIni = sc;
    if (tune && tuSc > 0.f) {   // (learning mode: the drive's render scale; within 2 points of the one in use: that one)
        if (*ow == co && *oh == coh && fabsf(tuSc - float(gw) / float(co)) <= 0.02f) {
            *rw = gw, *rh = gh, *use = float(gw) / float(co);
            return true;
        }
        float u = tuSc;
        if (!ScaleToSize(*ow, *oh, &u, rw, rh)) return false;
        *use = u;
        return true;
    }
    bool same = fabsf(sc - g_iniScaleStart) < 0.005f;
    float u = same ? float(gw) / float(co) : sc;   // (unchanged: the scale in use)
    if (same && *ow == co && *oh == coh) {   // nothing changed: the size in use (gw/co rounds the height differently)
        *rw = gw, *rh = gh, *use = u;
        return true;
    }
    if (!ScaleToSize(*ow, *oh, &u, rw, rh)) return false;
    *use = u;
    return true;
}
// Learning mode while driving (GrayHorizon 2026-12-04): "Learning mode active" flashed for half a second every 30 s, and at once
// whenever the game comes back from a pause (the drive measures afresh from there) - or "pause the game to continue" when
// the next step waits for a pause.
bool ResMenuApplyNeeded();
void LearnBlinkTick()
{
    static ULONGLONG last, lastCheck;
    static bool on, wasMenu = true;
    ULONGLONG now = GetTickCount64();
    if (now - lastCheck >= 1000) {
        lastCheck = now;
        int st = 0, mx = 0;
        bool h = false;
        on = g_xrEnabled && XrTuneStatus(&st, &mx, &h);
    }
    bool menu = LiveInMenu() || g_ghMenuOpen;
    if (!on || menu) {
        if (menu) wasMenu = true;
        return;
    }
    if (!wasMenu && now - last < 30000) return;
    if (XrToastShowing()) return;   // (another message first: this one comes right after it)
    bool back = wasMenu;
    wasMenu = false;
    last = now;
    if (ResMenuApplyNeeded()) XrToastFor(back ? 1500 : 800, "Learning mode: pause the game to continue");
    else XrToastFor(back ? 1500 : 500, "Learning mode active");
}
void ResMenuApply();
volatile extern int g_rateApply;
extern ULONGLONG g_rateApplyAt;
int IniUpMode(const wchar_t* ini);   // (below: the welcome starts the ini's upscaler)
void UpSignsFor(const wchar_t* ini, int mode, float* js, float* ms);
void LiveScaleTick()
{
    if (g_rateApply >= 0 && !g_prBusy) {   // half rate switched from the menu: each rate keeps its own size and render scale
        if (int(g_halfRate) == g_rateApply) {
            g_rateApply = -1;
            ResMenuApply();   // (nothing when they match; else the game pauses for it, as the Apply row)
        } else if (GetTickCount64() - g_rateApplyAt > 5000) {
            g_rateApply = -1;
        }
    }
    static ULONGLONG last, lastTry;
    static UINT pendW, pendH, pendOw, toldW, triedW, triedH, triedOw;
    if (XrTakeHeadsetSwitch() && g_xrEnabled) {   // live module swap (2026-12-04): this headset's own settings at the next pause
        if (XrSetupStartEnd()) {   // a headset with no settings yet, measured now: the welcome (trim, upscaler, then learning mode)
            {   // the ini's upscaler was off at the start for want of a resolution ("needs a resolution"): on now, live, as the
                // menu's Upscaler row does it (2026-12-17, GrayHorizon: the welcome said "DLSS (next start)" and showed TAA)
                wchar_t ini[MAX_PATH];
                XrSettingsPath(ini);
                int want = IniUpMode(ini), run = DxUpscaleMode();
                if (want && !run) {
                    float js = 1.f, ms = 1.f;
                    UpSignsFor(ini, want, &js, &ms);
                    DxRequestUpscaler(want, -100, js, ms);
                    g_iniScaleStart = 9.f;   // (on from off: the ini's render scale is the one to apply)
                    Log("welcome: upscaler %s started now (it waited for the headset's size)", want == 1 ? "DLSS" : "FSR");
                }
            }
            Log("welcome: new headset measured - the welcome pages open (learning mode starts from them)");
            MenuWelcome();
            return;
        }
        g_resStart[0] = 0;          // (its own size counts as a change even when the table matches the start)
        g_sizeBack = {};            // (the other headset's)
        g_iniScaleStart = 9.f;      // (and its own render scale)
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        if (g_halfRateAuto && !g_safeMode) {   // its own rate choice ([headset_<id>] rate): switched first, its size follows
            bool h = XrHalfRateFor(ini, HsId());
            if (h != bool(g_halfRate)) {
                XrRequestHalfRate(h);
                g_rateApply = h ? 1 : 0, g_rateApplyAt = GetTickCount64();
                Log("live size: module swap - half rate %s for this headset", h ? "on" : "off");
            }
        }
        Log("live size: module swap - %ls's own size, trim and render scale apply at the next pause", HsId());
    }
    if (g_resStressOn) return;   // (the stress test changes the size outside the ini: not put back under it)
    ULONGLONG now = GetTickCount64();
    if (now - last < 1000 || g_iniScaleStart < 0.f || !g_resStartSet || !g_xrEnabled) return;
    last = now;
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh)) return;
    {   // The game changed its size by itself, not the mod (2026-12-11: FH3 threw its settings away for a preset, the mod
        // put the headset's size back at boot, and leaving the game's options menu applied the preset's 3840x2160 again).
        // The size the mod's settings ask for counts again: put back in this pause (or the next), as a render scale change.
        static unsigned lastGw, lastGh;
        static SizeBack good;   // (as of the last look, a second ago at most)
        if (lastGw && (gw != lastGw || gh != lastGh) && !g_prBusy && now - g_prDoneMs > 3000) {
            g_iniScaleStart = 9.f;
            if (!g_sizeBack.ow) g_sizeBack = good;
            Log("live size: the game changed its render size by itself (%ux%u -> %ux%u, its own video menu?) - the headset's size "
                "(%ux%u) goes back at the pause", lastGw, lastGh, gw, gh, g_sizeBack.ow, g_sizeBack.oh);
        }
        if (!g_sizeBack.ow) {
            good.ow = co, good.oh = coh;
            XrFullNow(&good.fw, &good.fh);
        }
        lastGw = gw, lastGh = gh;
    }
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    UINT ow = 0, oh = 0, w = 0, h = 0;
    float use = 0.f, scIni = -1.f;
    LiveTrim lt{};
    if (!LiveTarget(ini, &ow, &oh, &w, &h, &use, &scIni, &lt)) return;
    bool upOn = scIni >= 0.f;
    if (w == gw && h == gh && ow == co && oh == coh && !lt.chg) {   // there (or already was): the ini's values are the ones in use
        if (pendW) XrToast(upOn ? "Resolution %ux%u, render scale %.0f%%" : "Resolution %ux%u", ow, oh, use * 100.f);
        if (upOn) g_iniScaleStart = scIni;
        g_sizeBack = {};
        wchar_t txt[32];
        int uw = 0, uh = 0;
        HsOwnRes(ini, txt, 32, &uw, &uh);
        wcscpy_s(g_resStart, txt);
        pendW = pendH = pendOw = 0;
        return;
    }
    if (pendW != w || pendH != h || pendOw != ow) {   // (held for one tick first: menu presses come one after another)
        pendW = w, pendH = h, pendOw = ow;
        Log("live size: headset images %ux%u (now %ux%u), render %ux%u (now %ux%u) asked for while the game runs - at the next pause",
            ow, oh, co, coh, w, h, gw, gh);
        return;
    }
    if (!LiveInMenu()) {
        if (toldW != w + ow && !g_ghMenuOpen && g_lastMainViewMs && now - g_lastMainViewMs < 1000) {
            toldW = w + ow;
            XrToast("New resolution: pause the game to apply");
        }
        return;
    }
    if (g_ghMenuOpen) return;   // (menu open: its Apply row does it, as FH5 / FH6 - GrayHorizon 2026-12-22: paused, a size step applied by itself)
    bool again = w == triedW && h == triedH && ow == triedOw;
    if (g_prBusy || (again && now - lastTry < 8000)) return;   // (a menu where the game does not pause: tried every 8 s)
    lastTry = now, triedW = w, triedH = h, triedOw = ow;
    if (w == gw && h == gh) w = upOn && w + 8 > ow ? w - 8 : w + 8;   // (narrower when wider would pass the headset image:
    // render scale 1.00 made it 8 wider than the upscaler's output and the headset froze - FH6 Game Pass learning drive 4, 2026-12-16)
    // (the render size has to change, or the game does not resize)
    g_prTrim = lt;
    if (!PausedResize(w, h, false, use, upOn && (ow != co || oh != coh) ? ow : 0, upOn ? oh : 0)) g_prTrim.chg = g_prTrim.full = false;
}

// ---- the menu's Video > Resolution page (2026-12-04) ----------------------------------------------------------------
// Preset and render scale: both are the same setting (upscale_scale, or this headset's upscale_scale_half at half rate),
// written where the mod reads it; LiveScaleTick applies it at the next pause. A scale between the presets is "Custom".
// For now only with DLSS / FSR: without an upscaler the headset images would have to change size too.
struct ResPreset { int pct; const char* name; };
const ResPreset kResPresets[] = {{100, N_("Native")}, {77, N_("Ultra quality")}, {67, N_("Quality")}, {58, N_("Balanced")},
                                 {50, N_("Performance")}};
bool ResMenuPct(int* pct, bool* pending)
{
    unsigned ow = 0, oh = 0, gw = 0, gh = 0;
    if (!DxUpscaleOutput(&ow, &oh)) return false;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    float sc = IniRenderScale(ini), use = sc;
    *pct = int(sc * 100.f + 0.5f);
    UINT w = 0, h = 0;
    *pending = DxGameSize(&gw, &gh) && ScaleToSize(ow, oh, &use, &w, &h) && (w != gw || h != gh);
    return true;
}
const char* ResMenuPresetName(int pct)
{
    for (const ResPreset& p : kResPresets)
        if (p.pct == pct) return p.name;
    return N_("Custom");
}
void ResMenuWrite(int pct)
{
    if (pct < 33) pct = 33;
    if (pct > 100) pct = 100;
    wchar_t ini[MAX_PATH], v[16];
    XrSettingsPath(ini);
    swprintf_s(v, L"%.2f", pct / 100.0);
    // at half rate a headset with its own upscale_scale_half reads that one (IniRenderScale)
    float tmp = 0.f;
    bool half = XrHsHalfScaleGet(ini, &tmp);
    XrHsWrite(ini, half ? L"upscale_scale_half" : L"upscale_scale", v);
    Log("menu: render scale %d%% (%ls)", pct, half ? L"upscale_scale_half" : L"upscale_scale");
}
void ResMenuScaleStep(int dir)
{
    int pct = 0;
    bool pending = false;
    if (!ResMenuPct(&pct, &pending)) return;
    ResMenuWrite(pct + (dir > 0 ? 1 : -1));
}
// Apply: at once, from the driving scene too (Esc opens the pause menu for it and closes it again - PausedResize); the
// headset menu stays open, so two settings can be compared straight away.
bool ResMenuBusy() { return g_prBusy != 0; }
void ResMenuApply()
{
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh) || g_prBusy) return;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    UINT ow = 0, oh = 0, w = 0, h = 0;
    float use = 0.f, scIni = -1.f;
    LiveTrim lt{};
    if (!LiveTarget(ini, &ow, &oh, &w, &h, &use, &scIni, &lt) || (w == gw && h == gh && ow == co && oh == coh && !lt.chg)) return;
    bool upOn = scIni >= 0.f;
    if (w == gw && h == gh) w = upOn && w + 8 > ow ? w - 8 : w + 8;   // (narrower when wider would pass the headset image:
    // render scale 1.00 made it 8 wider than the upscaler's output and the headset froze - FH6 Game Pass learning drive 4, 2026-12-16)
    Log("menu: apply now - headset images %ux%u (now %ux%u), render %ux%u (now %ux%u), scale %.2f", ow, oh, co, coh, w, h, gw, gh, use);
    g_prTrim = lt;
    if (!PausedResize(w, h, true, use, upOn && (ow != co || oh != coh) ? ow : 0, upOn ? oh : 0)) g_prTrim.chg = g_prTrim.full = false;   // LiveScaleTick takes it as applied
}
// Half rate row (Video): on / off at once (xrhook XrApplyHalfRate, between headset frames), saved as half_rate. Half rate
// has its own size table and render scale: when they differ, Apply lights. Not during a learning drive (its plan is per rate).
volatile int g_rateApply = -1;   // the rate the menu switched to: its own size / render scale applied once the switch is in
ULONGLONG g_rateApplyAt;
void MenuHalfToggle()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int st = 0, mx = 0;
    bool th = false;
    if (XrTuneStatus(&st, &mx, &th)) {
        XrToast("Learning mode is running:\nstop it first to change half rate");
        return;
    }
    if (g_safeMode) return;
    bool on = !g_halfRate;
    if (g_halfRateAuto && HsId()[0]) {   // (all four mods since 2026-12-16: the choice is this headset's own)
        wchar_t sec[96];
        swprintf_s(sec, L"headset_%ls", HsId());
        WritePrivateProfileStringW(sec, L"rate", on ? L"half" : L"full", ini);
        WritePrivateProfileStringW(L"settings", L"half_rate_auto", on ? L"1" : L"0", ini);
    } else {
        WritePrivateProfileStringW(L"settings", L"half_rate", on ? L"1" : L"0", ini);
    }
    XrRequestHalfRate(on);
    g_rateApply = on ? 1 : 0, g_rateApplyAt = GetTickCount64();   // (its own size and render scale: applied at once - LiveScaleTick)
    Log("menu: half rate %s", on ? "on" : "off");
}
// Trim page (canted per-eye): top, bottom, nose side, outer side, 1% a press, 0 - 40%; written where the mod reads them
// (this headset's own section if it has them, else [settings]); Apply brings them (with the headset image size they give).
bool ResMenuTrimOk() { return g_perEye && g_canted; }
int ResMenuTrimPct(int i)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    float t[4];
    IniTrims(ini, t);
    return int(t[i & 3] * 100.f + 0.5f);
}
void ResMenuTrimStep(int i, int dir)
{
    static const wchar_t* keys[4] = {L"trim_top", L"trim_bottom", L"trim_inner", L"trim_outer"};
    int p = ResMenuTrimPct(i) + (dir > 0 ? 1 : -1);
    if (p < 0) p = 0;
    if (p > 40) p = 40;
    wchar_t ini[MAX_PATH], v[16];
    XrSettingsPath(ini);
    swprintf_s(v, L"%d", p);
    if (XrCfgHs()[0]) {   // (12-04) the trim is the lenses': always this headset's own - a new headset's went to [settings],
        wchar_t sec[96], c[16];   // the default every headset without its own takes. All four at once (one key own, the rest shared, mixed)
        swprintf_s(sec, L"headset_%ls", XrCfgHs());
        for (int k = 0; k < 4; k++)
            if (!GetPrivateProfileStringW(sec, keys[k], L"", c, 16, ini)) {
                swprintf_s(c, L"%d", ResMenuTrimPct(k));
                WritePrivateProfileStringW(sec, keys[k], c, ini);
            }
        WritePrivateProfileStringW(sec, keys[i & 3], v, ini);
    } else
        XrHsWrite(ini, keys[i & 3], v);
    Log("menu: %ls %d%%", keys[i & 3], p);
    float t[4];
    IniTrims(ini, t);
    XrSetTrimPreview(true, t);   // (at once: the black edges follow each press - TrimPreviewTick turns it off)
}
// Trim preview (2026-12-04): on while the Trim page is open (the edges a press changes come at once, above); off when the
// page or the menu closes - the real resize follows (Apply, or by itself at the next pause).
void TrimPreviewTick()
{
    static bool was;
    bool on = g_xrEnabled && g_ghMenuOpen && (g_menu.page == MP_TRIM || g_menu.page == MP_W_TRIM) && ResMenuTrimOk();
    if (!on) {
        if (was) XrSetTrimPreview(false, nullptr), was = false;
        return;
    }
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    float t[4];
    IniTrims(ini, t);
    XrSetTrimPreview(true, t);
    was = true;
}
// Learning mode page (2026-12-04): set the trim and the upscaler first (they decide what there is to learn), then Start.
// Every drive applies at the next pause; Stop goes back to the sizes in the tables (re-applied at the next pause).
bool ResMenuLearnOn()
{
    int st = 0, mx = 0;
    bool h = false;
    return XrTuneStatus(&st, &mx, &h);
}
void ResMenuLearnText(char* v, size_t cap)
{
    int st = 0, mx = 0;
    bool h = false;
    if (XrTuneStatus(&st, &mx, &h)) GhFmt(v, cap, h ? "active (half rate)  -  Enter: stop" : "active  -  Enter: stop");
    else GhFmt(v, cap, "%s", GhTr("Enter: start"));
}
void ResMenuLearnToggle()
{
    if (ResMenuLearnOn()) {
        XrTuneStop();
        g_resStart[0] = 0;        // (the tables' size and render scale again, at the next pause)
        g_iniScaleStart = 9.f;
        XrToast("Learning mode stopped");
        return;
    }
    if (XrTuneStartLive()) XrToast("Learning mode active.\nJust drive - pause when it asks.");
}
// auto_half: 0 off, 1 if needed, 2 learn both
int ResMenuAutoHalf()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int v = int(GetPrivateProfileIntW(L"settings", L"auto_half", 1, ini));
    return v < 0 ? 0 : v > 2 ? 2 : v;
}
void ResMenuAutoHalfStep(int dir)
{
    wchar_t ini[MAX_PATH], v[8];
    XrSettingsPath(ini);
    int n = (ResMenuAutoHalf() + (dir < 0 ? 2 : 1)) % 3;
    swprintf_s(v, L"%d", n);
    WritePrivateProfileStringW(L"settings", L"auto_half", v, ini);
    Log("menu: half rate learning %ls", n == 0 ? L"off" : n == 1 ? L"if needed" : L"learn both");
}
// The two results (each rate keeps its own size and render scale): Enter switches to that rate - its size at the next pause
bool ResMenuRateText(bool half, char* v, size_t cap)
{
    int w = 0, h = 0;
    float sc = 0.f;
    if (!XrRateResult(half, &w, &h, &sc)) return false;
    bool now = half == bool(g_halfRate);
    if (sc > 0.f) GhFmt(v, cap, now ? "%dx%d at %.0f%%  (in use)" : "%dx%d at %.0f%%  -  Enter: use", w, h, sc * 100.f);
    else GhFmt(v, cap, now ? "%dx%d  (in use)" : "%dx%d  -  Enter: use", w, h);
    return true;
}
void ResMenuUseRate(bool half)
{
    if (half == bool(g_halfRate)) return;
    int w = 0, h = 0;
    float sc = 0.f;
    if (!XrRateResult(half, &w, &h, &sc)) return;
    MenuHalfToggle();
}
// Apply is greyed until a size or scale waits for a pause (the upscaler and DLSS preset apply at once). Looked at 4x a second.
bool ResMenuApplyNeeded()
{
    static ULONGLONG last;
    static bool need;
    ULONGLONG now = GetTickCount64();
    if (now - last < 250) return need;
    last = now;
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    UINT ow = 0, oh = 0, w = 0, h = 0;
    float use = 0.f, scIni = -1.f;
    LiveTrim lt{};
    need = HsNow(&co, &coh) && DxGameSize(&gw, &gh) && LiveTarget(ini, &ow, &oh, &w, &h, &use, &scIni, &lt) &&
           (w != gw || h != gh || ow != co || oh != coh || lt.chg);
    return need;
}
// Headset resolution row: the headset's own size as a share of its full size for this per-eye mode ([full_sizes], measured
// in VR), by height; 1% a press, 30% - 150%. Without its own size yet (Automatic / learning picked it), the size in use.
bool ResMenuUpscaler()
{
    unsigned a = 0, b = 0;
    return DxUpscaleOutput(&a, &b);
}
bool ResMenuHsPct(int* pct, int* fullW, int* fullH)
{
    wchar_t ini[MAX_PATH], txt[32];
    XrSettingsPath(ini);
    int fw = 0, fh = 0, uw = 0, uh = 0;
    if (!XrFullSize(ini, HsId(), HsMode(ini), &fw, &fh)) return false;
    if (!HsOwnRes(ini, txt, 32, &uw, &uh)) {   // the size in use, untrimmed
        unsigned co = 0, coh = 0;
        if (!HsNow(&co, &coh)) return false;
        float t = 0.f, b = 0.f;
        XrTrim(&t, &b);
        uh = int(float(coh) / fmaxf(0.2f, 1.f - t - b) + 0.5f);
    }
    *pct = int(100.f * float(uh) / float(fh) + 0.5f);
    if (fullW) *fullW = fw;
    if (fullH) *fullH = fh;
    return true;
}
void ResMenuHsStep(int dir)
{
    int pct = 0, fw = 0, fh = 0;
    if (!ResMenuHsPct(&pct, &fw, &fh)) return;
    pct += dir > 0 ? 1 : -1;
    if (pct < 30) pct = 30;
    if (pct > 150) pct = 150;
    int w = (int(float(fw) * pct / 100.f) + 4) & ~7, h = (int(float(fh) * pct / 100.f) + 4) & ~7;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    XrSetHeadsetResolution(ini, HsId(), w, h);
    Log("menu: headset resolution %d%% - %dx%d (this headset's own size)", pct, w, h);
}
// the headset image and render size Apply would give (LiveTarget), shown beside the percentages
bool ResMenuSizes(UINT* ow, UINT* oh, UINT* rw, UINT* rh)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    float use = 0.f, scIni = -1.f;
    return LiveTarget(ini, ow, oh, rw, rh, &use, &scIni);
}
// Upscaler row: DLSS (NVIDIA RTX cards only) / FSR / Off, the ini's upscale. All at once while VR runs (dxhook
// DxApplyUpscaler); Off, and on from off, then light Apply for the render size that goes with it.
bool CardIsRtx(const wchar_t* ini)
{
    wchar_t card[128];
    GetPrivateProfileStringW(L"settings", L"gpu_card", L"", card, 128, ini);
    return !card[0] || wcsstr(card, L"RTX");   // (unknown card: as camhook decides at start, DLSS allowed)
}
int IniUpMode(const wchar_t* ini)   // 0 off, 1 DLSS, 2 FSR - as camhook decides it at start
{
    wchar_t up[16];
    GetPrivateProfileStringW(L"settings", L"upscale", L"off", up, 16, ini);
    int m = !_wcsicmp(up, L"dlss") ? 1 : !_wcsicmp(up, L"fsr") ? 2 : 0;
    if (m == 1 && !CardIsRtx(ini)) m = 2;
    return m;
}
void UpSignsFor(const wchar_t* ini, int mode, float* js, float* ms)
{
    *js = int(GetPrivateProfileIntW(L"settings", mode == 2 ? L"fsr_jitter_sign" : L"dlss_jitter_sign", 1, ini)) < 0 ? -1.f : 1.f;
    *ms = int(GetPrivateProfileIntW(L"settings", mode == 2 ? L"fsr_mv_sign" : L"dlss_mv_sign", 1, ini)) < 0 ? -1.f : 1.f;
}
void ResMenuUpText(char* v, size_t cap)
{
    static const char* names[3] = {N_("Off"), "DLSS", "FSR"};
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int want = IniUpMode(ini), run = DxUpscaleMode();
    (void)run;   // (the wanted one: it starts live - no "(next start)" since 2026-12-17, GrayHorizon: no restart at all)
    GhFmt(v, cap, "<  %s  >", GhTr(names[want]));
}
void ResMenuUpStep(int dir)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int opts[3], n = 0;
    if (CardIsRtx(ini)) opts[n++] = 1;
    opts[n++] = 2;
    opts[n++] = 0;
    int want = IniUpMode(ini), i = 0;
    while (i < n && opts[i] != want) i++;
    int next = opts[((i < n ? i : 0) + (dir > 0 ? 1 : n - 1)) % n];
    static const wchar_t* keys[3] = {L"off", L"dlss", L"fsr"};
    WritePrivateProfileStringW(L"settings", L"upscale", keys[next], ini);
    int run = DxUpscaleMode();
    unsigned ew = 0, eh = 0;
    bool live = g_xrEnabled && XrEyeImageSize(&ew, &eh);
    Log("menu: upscaler %ls%s", keys[next], live ? " (now)" : " (at the next start)");
    if (live && next != run) {
        float js = 1.f, ms = 1.f;
        UpSignsFor(ini, next, &js, &ms);
        DxRequestUpscaler(next, -100, js, ms);
        if (!run) g_iniScaleStart = 9.f;   // (on from off: the ini's render scale is the one to apply - Apply lights)
    }
}
// DLSS preset row (DLSS running): auto (dxhook AutoPreset: K, or E on RTX 20 / 30), or a model letter; the ini's
// dlss_preset. Applied at once; a letter this nvngx_dlss.dll does not know falls back to auto (dxhook).
const char kDlssLetters[] = "EFJKLM";
bool ResMenuDlssRunning() { return DxUpscaleMode() == 1; }
void ResMenuPresetText(char* v, size_t cap)
{
    wchar_t ini[MAX_PATH], pr[16];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"settings", L"dlss_preset", L"auto", pr, 16, ini);
    if (pr[0] && !pr[1] && iswalpha(pr[0])) GhFmt(v, cap, "<  %c  >", char(towupper(pr[0])));
    else GhFmt(v, cap, "<  %s  >", GhTr("Auto"));
}
void ResMenuDlssPresetStep(int dir)
{
    wchar_t ini[MAX_PATH], pr[16];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"settings", L"dlss_preset", L"auto", pr, 16, ini);
    int n = int(sizeof(kDlssLetters) - 1), i = -1;   // -1 = auto, then the letters
    if (pr[0] && !pr[1])
        for (int k = 0; k < n; k++)
            if (towupper(pr[0]) == wchar_t(kDlssLetters[k])) i = k;
    i += dir > 0 ? 1 : -1;
    if (i < -1) i = n - 1;
    if (i >= n) i = -1;
    wchar_t v[8] = L"auto";
    if (i >= 0) v[0] = wchar_t(kDlssLetters[i]), v[1] = 0;
    WritePrivateProfileStringW(L"settings", L"dlss_preset", v, ini);
    Log("menu: DLSS preset %ls", v);
    if (DxUpscaleMode() == 1) DxRequestUpscaler(-1, i < 0 ? -1 : kDlssLetters[i] - 'A' + 1, 1.f, 1.f);
}
// right: the next preset above the scale (sharper), left: the next one below (faster) - the same way as the percentage
// row (GrayHorizon, 2026-12-04); from Custom, the nearest that way
void ResMenuPresetStep(int dir)
{
    int pct = 0;
    bool pending = false;
    if (!ResMenuPct(&pct, &pending)) return;
    int n = int(sizeof(kResPresets) / sizeof(*kResPresets)), pick = -1;
    if (dir < 0) {
        for (int i = 0; i < n && pick < 0; i++)
            if (kResPresets[i].pct < pct) pick = kResPresets[i].pct;
    } else {
        for (int i = n - 1; i >= 0 && pick < 0; i--)
            if (kResPresets[i].pct > pct) pick = kResPresets[i].pct;
    }
    if (pick > 0) ResMenuWrite(pick);
}

// render_size_test key: the size at the first press, then 80% of it (same shape, multiples of 8), back and forth.
void RenderSizeTest()
{
    static unsigned baseW, baseH, baseOw, baseOh;
    unsigned w = 0, h = 0, ow = 0, oh = 0;
    if (!DxGameSize(&w, &h)) return;
    if (DxUpscaleOutput(&ow, &oh)) {   // (2026-12-04) with an upscaler: the headset image size, 85% and back, same render scale
        if (!baseOw) baseOw = ow, baseOh = oh;
        bool atBase = ow == baseOw && oh == baseOh;
        UINT tow = atBase ? (UINT(baseOw * 0.85) + 4) & ~7u : baseOw, toh = atBase ? (UINT(baseOh * 0.85) + 4) & ~7u : baseOh;
        float sc = float(w) / float(ow);
        UINT tw = 0, th = 0;
        if (!ScaleToSize(tow, toh, &sc, &tw, &th)) return;
        if (tw == w && th == h) tw += 8;   // (the render size has to change, or the game does not resize)
        Log("render size test: headset images %ux%u -> %ux%u, render %ux%u -> %ux%u (scale %.2f)", ow, oh, tow, toh, w, h, tw, th, sc);
        if (!PausedResize(tw, th, true, sc, tow, toh)) Log("render size: a change is still in progress - key ignored");
        return;
    }
    if (!baseW) baseW = w, baseH = h;
    bool atBase = w == baseW && h == baseH;   // from the size the game has now: an aborted try changes nothing
    UINT tw = atBase ? (UINT(baseW * 0.8) + 4) & ~7u : baseW, th = atBase ? (UINT(baseH * 0.8) + 4) & ~7u : baseH;
    if (!PausedResize(tw, th)) Log("render size: a change is still in progress - key ignored");
}

DWORD WINAPI Hotkeys(LPVOID)
{
    struct { int vk; volatile bool* flag; const char* name; const char* toast; } keys[] = {
        {VK_F9, &g_cullFov, "cull camera: headset FOV", N_("Culling uses the headset FOV")},
        {VK_F10, &g_cullView, "cull camera: follows head", N_("Culling follows your head")},
        {VK_F11, &g_perEye, "per-eye off-center frustum", N_("Per-eye rendering")},
        {VK_F12, &g_stableCam, "stable cockpit camera (no game head motion)", N_("Stable camera")},
        {VK_F8, &g_xrEnabled, "OpenXR output", N_("VR")},
    };
    constexpr int kKeys = sizeof(keys) / sizeof(keys[0]);
    bool orderLogged = false;
    for (;;) {
        Sleep(30);
        MenuTick();   // first: what the menu fires is acted on below in this same pass
        if (!orderLogged && g_orderLen >= 40) {
            orderLogged = true;
            g_order[sizeof(g_order) - 1] = 0;
            Log("main camera call order (V=view F=fov H=posHi L=posLo): %.40s", g_order);
        }
        bool focused = OurWindowFocused();
        // Auto-start normally happens at boot (xrhook, after the game's resize); this is the
        // fallback if that never fired: turn VR on the first time the cockpit view is entered.
        // XR init stays on the monitor if no headset is available. Once F8 has been used, the
        // player's choice sticks for the rest of the run.
        if (!g_autoXrDone && g_mainCam && (g_inCockpit || g_inChase)) {
            g_autoXrDone = true;
            if (!g_xrEnabled) {
                g_xrEnabled = true;
                Log("auto-start: OpenXR output ON (first cockpit or chase view)");
            }
        }
        (void)focused;
        // Ctrl+Space: recenter (the usual binding in FH VR mods; easy to map on a wheel button)
        {   // render size stress test (FH5's, 2026-12-05): FH3 resizes inside a pause - stay in the pause menu while it runs.
            // A flip 3 s after the last one has finished (its paused change done, its old headset images gone).
            static int left, vram0, n0;
            static ULONGLONG nextMs;
            if (InterlockedExchange(&g_resStressEvents, 0) > 0) {
                if (left) {
                    Log("render size stress: stopped by the key, %d flips left", left);
                    XrToast("Render size stress: stopped");
                    left = (n0 - left) % 2;   // (one more if the size is not back at the start)
                } else {
                    left = n0 = 120, vram0 = DxVramMB(), nextMs = 0;
                    Log("render size stress: %d flips, each 3 s after the last - VRAM %d MB at the start", left, vram0);
                    XrToast("Render size stress: 120 changes - stay in the pause menu");
                }
            }
            g_resStressOn = left > 0;
            if (left && (g_prBusy || !XrResizeSettled())) nextMs = GetTickCount64() + 3000;   // (one change at a time)
            else if (left && GetTickCount64() >= nextMs) {
                nextMs = GetTickCount64() + 3000;
                left--;
                InterlockedIncrement(&g_resTestEvents);
                int v = DxVramMB();
                Log("render size stress: flip %d of %d, VRAM %d MB (%+d since the start)", n0 - left, n0, v, v - vram0);
                if (!left) {
                    Log("render size stress: done - VRAM %d MB (%+d since the start)", v, v - vram0);
                    XrToast("Render size stress: done");
                }
            }
        }
        if (InterlockedExchange(&g_resTestEvents, 0) > 0) {   // live render size test
            RenderSizeTest();
            Tone(1000, 60);
        }
        for (LONG n = InterlockedExchange(&g_recenterEvents, 0); n > 0; n--) {
            XrRequestRecenter();   // no headset text: the view jumps, that's feedback enough
            Tone(1600, 80);
        }
        // Seat offset presses caught by the low-level keyboard hook (KeyHookProc); applied
        // here so the hook callback itself stays fast.
        {
            const float df[4] = {0.01f, -0.01f, 0.f, 0.f}, du[4] = {0.f, 0.f, 0.01f, -0.01f};
            for (int i = 0; i < 4; i++) {
                for (LONG n = InterlockedExchange(&g_seatPresses[i], 0); n > 0; n--) {
                    XrAdjustSeat(df[i], du[i]);
                    XrStatusInfo st;
                    XrGetStatus(&st);
                    if (!g_ghMenuOpen) XrToast("Seat: forward %+.0f cm, up %+.0f cm", st.seatFwd * 100.f, st.seatUp * 100.f);
                    Tone(i % 2 ? 900 : 1300, 40);
                }
            }
        }
        for (LONG n = InterlockedExchange(&g_flatToggled, 0); n > 0; n--) {
            Log("hotkey: flat view %s", g_flatView ? "ON" : "off");   // no headset text: it's obvious, and
                                                                      // it got in the way switching quickly
            if (g_flatView) { Tone(1200, 70); Tone(800, 90); } else { Tone(800, 70); Tone(1200, 90); }
        }
        // panel calibration feedback (keys are handled in the keyboard hook)
        {   // while calibrating: the element and the keys stay on screen (refreshed after every key and every 3 s)
            static ULONGLONG lastHelp;
            XrCalibSelect(g_calib ? int(g_calibPanel) : -1);
            bool ask = InterlockedExchange(&g_calibHelp, 0) != 0;
            if (g_calib && !g_ghMenuOpen && (ask || GetTickCount64() - lastHelp >= 3000)) {   // the menu shows its own
                lastHelp = GetTickCount64();
                char look[64] = "";
                float al = 1.f, dm = 1.f;
                bool lookKeys = XrPanelLook(g_calibPanel, &al, &dm);   // an always-on element: it has an opacity and a background
                if (lookKeys)
                    GhFmt(look, "  opacity %d%%  background %d%%", int(al * 100.f + 0.5f), int((1.f - dm) * 100.f + 0.5f));
                XrToastFor(4000,
                           "Calibrating: %s (%s)%s\n"
                           "Tab: next element  -  Ctrl+Tab: on / off\n"
                           "Arrows: move it (Shift: fine)  -  PgUp / PgDn: depth  -  + / -: size\n"
                           "Alt+arrows: capture area (Shift x10)  -  Ctrl+arrows: resize it\n"
                           "%s"
                           "%s again: save for this car\n"
                           "%s: save as the default for all cars",
                           GhTr(XrPanelName(g_calibPanel)), GhTr(XrPanelEnabled(g_calibPanel) ? "on" : "OFF"), look,
                           lookKeys ? GhTr("Ctrl + / -: opacity  -  Ctrl+PgUp / PgDn: background\n") : "", g_hotText[HK_CALIB].c_str(),
                           g_hotText[HK_HUD_DEFAULT].c_str());
            }
        }
        if (InterlockedExchange(&g_hudDefEvents, 0)) {
            if (g_calib) {
                XrToast("Finish calibrating first");
            } else {
                XrSaveHudDefault();
                Tone(900, 100); Tone(900, 100);
            }
        }
        for (LONG n = InterlockedExchange(&g_calibToggled, 0); n > 0; n--) {
            if (g_calib) {
                XrPanelShowAll();
                Log("calibration ON (panel %s)", XrPanelName(g_calibPanel));
                InterlockedIncrement(&g_calibHelp);
                Tone(900, 120); Tone(1200, 120); Tone(1500, 160);
            } else {
                XrSavePanels();
                void XrCarSpeedoReapply();
                XrCarSpeedoReapply();   // this car's saved speedometer on / off again (xrhook LoadCarSpeedo)
                Log("calibration OFF - saved %s", XrHudSavedFor());
                XrToast("HUD saved %s", XrHudSavedForShown());
                Tone(1500, 120); Tone(1200, 120); Tone(900, 160);
            }
        }
        // Flat view left on in the cockpit: a brief reminder every 30 s that 3D is one key away
        {
            static ULONGLONG since;
            ULONGLONG now = GetTickCount64();
            bool remind = g_flatView && g_xrEnabled && g_inCockpit && !GamePaused();
            if (!remind) since = 0;
            else if (!since) since = now;
            else if (now - since >= 30000) {
                since = now;
                XrToastFor(700, "Flat view");
            }
        }
        for (LONG n = InterlockedExchange(&g_warpEvents, 0); n > 0; n--) {   // (2026-11-20: frame generation, half rate only)
            if (!g_halfRate) {
                if (!g_ghMenuOpen) XrToast("Frame generation: needs half rate (Settings)");
                continue;
            }
            g_afrWarp = !g_afrWarp;
            { wchar_t fgIni[MAX_PATH]; XrSettingsPath(fgIni); WritePrivateProfileStringW(L"settings", L"frame_gen", g_afrWarp ? L"1" : L"0", fgIni); }
            Log("hotkey: frame generation %s", g_afrWarp ? "ON" : "off");
            if (!g_ghMenuOpen) XrToast("Frame generation: %s", GhTr(g_afrWarp ? "ON" : "off"));
            Tone(g_afrWarp ? 1500 : 700, 120);
        }
        for (LONG n = InterlockedExchange(&g_shotEvents, 0); n > 0; n--) {
            XrRequestScreenshot();
            Tone(1800, 40);
        }
        for (LONG n = InterlockedExchange(&g_capEvents, 0); n > 0; n--) {
            XrRequestHudDump();
            {
                void DxRequestCapture();   // dxhook: the next two stereo frames into gh3vr_frames.log
                DxRequestCapture();
            }
            Log("hotkey: HUD layer snapshot requested (gh3vr_hud_<n>.raw; the panels must be on)");
            XrToast("HUD snapshot");
            Tone(1200, 80);
        }
        if (InterlockedExchange(&g_perfEvents, 0) > 0) {
            Tone(XrPerfToast() ? 1000 : 700, 60);
        }
        for (LONG n = InterlockedExchange(&g_fpsEvents, 0); n > 0; n--) {
            g_fpsOsd = !g_fpsOsd;
            Log("hotkey: fps readout %s", g_fpsOsd ? "ON" : "off");
            Tone(g_fpsOsd ? 800 : 500, 80);
        }
        {   // fps readout: refreshed every second, shown until the next one
            static ULONGLONG last;
            static long long lastPresents;
            static unsigned long long lastPairs;
            ULONGLONG now = GetTickCount64();
            if (now - last >= 1000) {
                XrStatusInfo st{};
                XrGetStatus(&st);
                long long p = TotalPresents();
                float secs = last ? (now - last) / 1000.f : 1.f;
                if (g_fpsOsd && last && g_xrEnabled)
                    XrToastFor(1300, "%.0f fps   %.0f pairs/s", (p - lastPresents) / secs, (st.pairs - lastPairs) / secs);
                last = now;
                lastPresents = p;
                lastPairs = st.pairs;
            }
        }
        if (InterlockedExchange(&g_calibBeep, 0)) {
            InterlockedIncrement(&g_calibHelp);   // the display follows the key just pressed
            Tone(1000 + 100 * g_calibPanel, 60);
        }   // 25 ms was often inaudible
        // panels hotkey (caught by the keyboard hook): HUD panels both / map / speedo / off
        for (LONG n = InterlockedExchange(&g_panelPresses, 0); n > 0; n--) {
            int off = XrCyclePanels();
            Log("hotkey: speedometer element %s", off ? "hidden" : "shown");
            // (no toast since 2026-11-16 - GrayHorizon: the change shows by itself)
            Tone(off ? 900 : 1500, 60);
        }
        // temporal anti-aliasing on / off (saved to gh3vr.ini)
        for (LONG n = InterlockedExchange(&g_taaEvents, 0); n > 0; n--) {
            if (DlssActive()) {   // the upscaler does the anti-aliasing; the temporal AA never runs with it
                Log("hotkey: anti-aliasing key ignored - the upscaler does the anti-aliasing");
                if (!g_ghMenuOpen) XrToast("Anti-aliasing is done by the upscaler");
                Tone(700, 120);
                continue;
            }
            bool on = !TaaEnabled();
            TaaSet(on, 0.f);
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            WritePrivateProfileStringW(L"settings", L"anti_aliasing", on ? L"1" : L"0", ini);
            Log("hotkey: temporal anti-aliasing %s", TaaStatusText());
            if (!g_ghMenuOpen) XrToast("Anti-aliasing: %s", TaaStatusText());
            if (on && TaaEnabled()) { Tone(900, 70); Tone(1400, 90); } else { Tone(1400, 70); Tone(900, 90); }
        }
        // sharpening, 0.1 steps (saved to gh3vr.ini): of the upscaler's image while one is on,
        // of the temporal AA otherwise
        for (int dir = 0; dir < 2; dir++)
            for (LONG n = InterlockedExchange(&g_sharpEvents[dir], 0); n > 0; n--) {
                bool up = DlssActive();
                float v = floorf((up ? UpSharpness() : TaaSharpness()) * 10.f + 0.5f) / 10.f + (dir ? -0.1f : 0.1f);
                if (v < 0.f) v = 0.f;
                if (up) UpSetSharpness(v);
                else TaaSetSharpness(v);
                v = up ? UpSharpness() : TaaSharpness();
                wchar_t ini[MAX_PATH], b[16];
                XrSettingsPath(ini);
                swprintf_s(b, L"%.1f", v);
                WritePrivateProfileStringW(L"settings", up ? L"upscale_sharpness" : L"taa_sharpness", b, ini);
                Log("hotkey: %s sharpness %.1f", up ? "upscaler" : "TAA", v);
                if (!g_ghMenuOpen) XrToast(up ? "Upscaler sharpness %.1f" : "Anti-aliasing sharpness %.1f", v);
                Tone(DWORD(600 + 500 * v), 70);
            }
        // foveated hotkey: foveated rendering off / quality / balanced / performance
        LONG fovUp = InterlockedExchange(&g_fovEvents, 0), fovDown = InterlockedExchange(&g_fovBackEvents, 0);
        for (LONG n = fovUp + fovDown; n > 0; n--) {   // (up first, then down)
            int fovStep = fovUp-- > 0 ? 1 : 3;
            static const char* names[] = {"off", "quality", "balanced", "performance"};
            if (!VrsSupported()) {
                Log("hotkey: foveated rendering not supported on this GPU");
                if (!g_ghMenuOpen) XrToast("Foveated rendering: not supported on this GPU");
                Tone(400, 250);
                continue;
            }
            g_foveated = (g_foveated + fovStep) % 4;
            wchar_t ini[MAX_PATH], v[8];
            XrSettingsPath(ini);
            swprintf_s(v, L"%d", g_foveated);
            XrHsWrite(ini, L"foveated", v);
            Log("hotkey: foveated rendering %s", names[g_foveated]);
            if (!g_ghMenuOpen) XrToast("Foveated rendering: %s", GhTr(names[g_foveated]));
            if (!g_foveated) Tone(600, 150);
            for (int b = 0; b < g_foveated; b++) {
                Tone(1300, 60);
                Sleep(50);
            }
        }
        // (F5 / F6 HUD depth / shift keys removed 2026-09-28: with the HUD on panels they only
        //  moved the drivatar names and markers off. hud_depth / hud_shift remain ini settings.)
        // (F5/F6 eye-separation scale, F7 eye-offset target and F11 overscan were diagnostics;
        //  removed 2026-09-23 once IPD, High+Low offsets and 0% overscan were settled.)
        for (int i = 0; i < kKeys; i++) {
            for (LONG n = InterlockedExchange(&g_fkeyEvents[keys[i].vk - VK_F5], 0); n > 0; n--) {
                *keys[i].flag = !*keys[i].flag;
                if (keys[i].vk == VK_F8) g_autoXrDone = true;
                Log("hotkey: %s %s (main cam %p, cockpit %d)", keys[i].name, *keys[i].flag ? "ON" : "OFF",
                    g_mainCam, (int)g_inCockpit);
                if (!g_ghMenuOpen) XrToast("%s %s", GhTr(keys[i].toast), GhTr(*keys[i].flag ? "ON" : "off"));
                if (keys[i].vk == VK_F11 && *keys[i].flag && g_ssaoOn) {
                    Log("hotkey: per-eye rendering on while the game's SSAO is on - expect fringes beside near objects "
                        "(per_eye=1 in gh3vr.ini switches SSAO off at the next start)");
                    XrToast("Per-eye ON: turn SSAO off (edges fringe)");
                }
                Tone(*keys[i].flag ? 1500 : 700, 120);
            }
        }
    }
}

// --- status window ----------------------------------------------------------------------
// A console window with live status and the hotkey list (gh3vr.ini console=1, default on;
// Ctrl+Shift+F9 hides/shows it). Its close button is removed: closing a console window
// would end the game process.
void ConsoleWrite(HANDLE out, const std::string& text)
{
    COORD home{0, 0};
    SetConsoleCursorPosition(out, home);
    DWORD n;
    WriteConsoleA(out, text.data(), DWORD(text.size()), &n, nullptr);
}

void Line(std::string& s, const char* fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    std::string l(buf, size_t(n < 255 ? n : 255));
    if (l.size() < 96) l.append(96 - l.size(), ' ');
    s += l;
    s += '\n';
}

// --- live status for GrayHorizon Settings -------------------------------------------------------------
// The settings program shows this beside the settings (one window for both, 2026-10-07). A seqlock:
// seq is odd while the block is being written.
struct FhvrLive {
    DWORD magic;              // 'FHVL'
    DWORD size;
    DWORD pid;                // the game's process
    volatile LONG seq;
    volatile LONG toggle;     // the status hotkey: +1 per press (the program hides / shows its window)
    float fps, pairs, target, gpu;   // game fps, stereo pairs/s, the headset's rate (0 = unknown), GPU % (-1 = none)
    DWORD textLen;
    char text[16000];
};
FhvrLive* g_live;

void LiveOpen()
{
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FhvrLive), L"Local\\FHVR_live_gh3vr");
    if (m) g_live = static_cast<FhvrLive*>(MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0));
    if (!g_live) {
        Log("live status: no shared memory (%lu) - GrayHorizon Settings will not show it", GetLastError());
        return;
    }
    InterlockedIncrement(&g_live->seq);
    g_live->magic = 0x4C564846;
    g_live->size = sizeof(FhvrLive);
    g_live->pid = GetCurrentProcessId();
    g_live->textLen = 0;
    g_live->fps = g_live->pairs = g_live->target = 0.f;
    g_live->gpu = -1.f;
    if (g_live->seq & 1) InterlockedIncrement(&g_live->seq);   // (a block left half-written by a game that crashed)
    else InterlockedExchange(&g_live->seq, g_live->seq + 2);
}

void LivePublish(const std::string& s, float fps, float pps)
{
    if (!g_live) return;
    size_t n = s.find(" == HOTKEYS");   // the program lists the hotkeys itself
    if (n == std::string::npos) n = s.size();
    if (n > sizeof(g_live->text) - 1) n = sizeof(g_live->text) - 1;
    InterlockedIncrement(&g_live->seq);
    memcpy(g_live->text, s.data(), n);
    g_live->text[n] = 0;
    g_live->textLen = DWORD(n);
    g_live->fps = fps;
    g_live->pairs = pps;
    g_live->target = XrPerfTargetRate();
    g_live->gpu = float(DxGpuNow());
    InterlockedIncrement(&g_live->seq);
}

// FH3 starts from GrayHorizon Settings (2026-11-15): outside the sandbox it opens OpenXR Toolkit's settings key to FH3
// and starts FH3 Data Out, then leaves gh3vr_started.txt beside gh3vr.ini. Started another way (Start menu, Xbox app):
// the mod runs as usual, without those, and says once per start how to start it (gh3vr.ini start_note=0: not shown).
static DWORD WINAPI StartNoteThread(LPVOID)
{
    MessageBoxW(nullptr,
                L"Forza Horizon 3 was started without GrayHorizon Settings.\n\n"
                L"VR works as usual, but OpenXR Toolkit's settings and FH3 Data Out need FH3 started from GrayHorizon "
                L"Settings: its \"Start Forza Horizon 3\" button, or the \"GrayHorizon FH3\" desktop shortcut it can make.",
                L"GrayHorizon FH3", MB_OK | MB_ICONINFORMATION | MB_TOPMOST);
    return 0;
}
void Fh3StartCheck(const wchar_t* ini)
{
    std::wstring marker = ini;
    marker.erase(marker.find_last_of(L'\\') + 1);
    marker += L"gh3vr_started.txt";
    WIN32_FILE_ATTRIBUTE_DATA a{};
    bool fresh = false;
    if (GetFileAttributesExW(marker.c_str(), GetFileExInfoStandard, &a)) {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        ULONGLONG t = (ULONGLONG(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
        ULONGLONG n = (ULONGLONG(now.dwHighDateTime) << 32) | now.dwLowDateTime;
        fresh = n >= t && n - t < 3ull * 60 * 10000000;   // written in the last 3 minutes
        DeleteFileW(marker.c_str());
    }
    if (fresh) {
        Log("start: from GrayHorizon Settings (OpenXR Toolkit key and FH3 Data Out handled there)");
        return;
    }
    Log("start: NOT from GrayHorizon Settings - OpenXR Toolkit's settings and FH3 Data Out need FH3 started from there");
    if (GetPrivateProfileIntW(L"settings", L"start_note", 1, ini))
        CloseHandle(CreateThread(nullptr, 0, StartNoteThread, nullptr, 0, nullptr));
}

// "GrayHorizon Settings.exe --live" from the game's folder. Started as a child of the desktop shell: a
// child of the game would count as the game for Steam ("still running" after the game has gone).
bool LiveStartProgram()
{
    // already open (started beside the launcher, whose Start button started the game): that window shows the live
    // status too - a second copy from in here would be FH3's sandboxed one beside it
    if (FindWindowW(L"fhvr_settings", L"GrayHorizon VR for Forza Horizon 3 - settings and live status (gh3vr.ini)")) {
        Log("live status: GrayHorizon Settings is open already - it shows the status");
        return true;
    }
    wchar_t exe[MAX_PATH];
    XrModulePath(exe, L"x");
    wchar_t* sl = wcsrchr(exe, L'\\');
    if (!sl) return false;
    wcscpy_s(sl + 1, MAX_PATH - (sl + 1 - exe), L"GrayHorizon Settings.exe");
    if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
        Log("live status: GrayHorizon Settings.exe is not in the game's folder - using the mod's own status window");
        return false;
    }
    wchar_t cmd[MAX_PATH + 32];
    swprintf_s(cmd, L"\"%s\" --live", exe);
    wchar_t dir[MAX_PATH];
    wcscpy_s(dir, exe);
    *wcsrchr(dir, L'\\') = 0;
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_SHOWNOACTIVATE;   // never take the focus from the game
    PROCESS_INFORMATION pi{};
    bool ok = false;
    DWORD shellPid = 0;
    GetWindowThreadProcessId(GetShellWindow(), &shellPid);
    HANDLE shell = shellPid ? OpenProcess(PROCESS_CREATE_PROCESS, FALSE, shellPid) : nullptr;
    if (shell) {
        SIZE_T sz = 0;
        InitializeProcThreadAttributeList(nullptr, 2, 0, &sz);
        std::vector<char> buf(sz);
        auto* al = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buf.data());
        // every image from System32 when it has one there: the Steam overlay gets injected into what the game starts,
        // and its winmm.dll was otherwise taken from the game's folder (FH5, 2026-10-07: a loader kept there put up
        // its own error box in our program)
        static DWORD64 policy = 1ull << 60;   // PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON
        if (InitializeProcThreadAttributeList(al, 2, 0, &sz) &&
            UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS, &shell, sizeof(shell), nullptr, nullptr) &&
            UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &policy, sizeof(policy), nullptr, nullptr)) {
            si.lpAttributeList = al;
            ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT, nullptr, dir, &si.StartupInfo, &pi) != 0;
            DeleteProcThreadAttributeList(al);
        }
        CloseHandle(shell);
    }
    if (!ok) {
        si.lpAttributeList = nullptr;
        si.StartupInfo.cb = sizeof(STARTUPINFOW);
        ok = CreateProcessW(exe, cmd, nullptr, nullptr, FALSE, 0, nullptr, dir, &si.StartupInfo, &pi) != 0;
        if (ok) Log("live status: GrayHorizon Settings started as the game's own child (the desktop shell could not be used)");
    }
    if (!ok) {
        Log("live status: could not start GrayHorizon Settings.exe (%lu) - using the mod's own status window", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Log("live status: GrayHorizon Settings started (--live): settings and status in one window");
    return true;
}

// param: the ini's console key - 0 no window, 1 GrayHorizon Settings (the mod's own window if it is missing), 2 the mod's own window
DWORD WINAPI StatusThread(LPVOID param)
{
    int conMode = int(INT_PTR(param));
    LiveOpen();
    bool ownWindow = conMode == 2 || (conMode == 1 && !LiveStartProgram());
    HWND prev = GetForegroundWindow();
    if (ownWindow && !AllocConsole()) return 0;   // (no console: the calls below fail quietly)
    if (prev) SetForegroundWindow(prev);   // don't pause the game by stealing focus at boot
    SetConsoleTitleW(L"GrayHorizon FH3 VR - status (the console hotkey hides this window)");
    HWND cw = ownWindow ? GetConsoleWindow() : nullptr;
    if (HMENU m = GetSystemMenu(cw, FALSE)) DeleteMenu(m, SC_CLOSE, MF_BYCOMMAND);
    SetConsoleCtrlHandler([](DWORD) -> BOOL { return TRUE; }, TRUE);
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    SHORT rows = 58;   // grows below if the text needs more (hotkey list, extra combos)
    COORD size{98, rows};
    SetConsoleScreenBufferSize(out, size);
    SMALL_RECT win{0, 0, 97, SHORT(rows - 1)};
    SetConsoleWindowInfo(out, TRUE, &win);
    CONSOLE_CURSOR_INFO ci{1, FALSE};
    SetConsoleCursorInfo(out, &ci);
    bool visible = true;
    long long lastPresents = TotalPresents();
    unsigned long long lastPairs = 0;
    ULONGLONG lastT = GetTickCount64();
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    for (;;) {
        Sleep(1000);
        for (LONG n = InterlockedExchange(&g_consoleToggle, 0); n > 0; n--) {
            if (!cw) {
                if (g_live) InterlockedIncrement(&g_live->toggle);   // GrayHorizon Settings hides / shows itself
                continue;
            }
            visible = !visible;
            ShowWindow(cw, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
        XrStatusInfo st;
        XrGetStatus(&st);
        ULONGLONG t = GetTickCount64();
        float dt = float(t - lastT) / 1000.f;
        long long pr = TotalPresents();
        float fps = dt > 0 ? float(pr - lastPresents) / dt : 0.f;
        float pps = dt > 0 ? float(st.pairs - lastPairs) / dt : 0.f;
        // (frame generation: every submit is a pair the headset shows - no halving since 2026-11-16)
        lastT = t, lastPresents = pr, lastPairs = st.pairs;
        wchar_t wres[64], wdet[64];
        GetPrivateProfileStringW(L"settings", L"resolution", L"auto", wres, 64, ini);
        GetPrivateProfileStringW(L"settings", L"auto_detected", L"-", wdet, 64, ini);
        bool oxrmc = GetModuleHandleW(L"XR_APILAYER_NOVENDOR_motion_compensation.dll") != nullptr;
        static const char* panelNames[] = {"on", "on", "on", "off (the game's flat HUD)"};
        std::string s;
        Line(s, " GrayHorizon FH3 VR mod %s  -  status%s", FH3VR_VERSION,
             g_safeMode ? "      SAFE MODE (gh3vr.ini safe_mode=1)" : "");
        Line(s, " == VR ========================================================================");
        if (st.failed) Line(s, " VR:        FAILED to start (see gh3vr.log)");
        else if (st.noHmd) Line(s, " VR:        no headset found - playing on the monitor (F8 to retry)");
        else Line(s, " VR:        %s   %s%s", st.enabled ? "ON" : "off", st.runtime[0] ? st.runtime : "",
                  st.running ? "   session running" : "");
        Line(s, " View:      %s", g_flatView ? "FLAT VIEW (flat view key to return to 3D)"
                             : GamePaused() ? "game paused / menu (flat screen)"
                             : g_inChase ? "chase view (3D)" : (g_inCockpit && !g_noWheelView) ? "cockpit (3D)" : "other camera (flat screen)");
        if (st.ipdMm > 0)
            Line(s, " Headset:   IPD %.1f mm   left eye L%.0f R%.0f U%.0f D%.0f deg", st.ipdMm, st.fov[0][0], st.fov[0][1],
                 st.fov[0][2], st.fov[0][3]);
        else
            Line(s, " Headset:   -");
        Line(s, " Headset id: %ls%s", g_headsetNow[0] ? g_headsetNow : L"-",
             g_headsetRestart[0] ? "   << headset changed: restart FH3 to switch resolution" : "");
        if (g_headsetRestart[0]) Line(s, "            this headset wants %ls (gh3vr.ini [resolutions] / auto)", g_headsetRestart);
        Line(s, " Motion compensation layer (OXRMC): %s", oxrmc ? "loaded" : "not loaded");
        Line(s, " == PERFORMANCE ===============================================================");
        Line(s, " Speed:     %.0f fps game, %.0f stereo pairs/s (smooth at the headset's refresh)", fps, pps);
        {
            char perf[220];
            char verdict[100];
            XrPerfStatusLine(perf, sizeof(perf), verdict, sizeof(verdict));
            Line(s, " Last min:  %s", perf);
            if (verdict[0]) Line(s, " Summary:   %s", verdict);
            if (XrPerfSuggestLine(perf, sizeof(perf))) Line(s, " Suggested: %s", perf);
        }
        Line(s, " == VIDEO =====================================================================");
        Line(s, " Render:    %ux%u   gh3vr.ini resolution=%ls  (auto would use %ls)", st.w, st.h, wres, wdet);
        {
            float tt = 0.f, tb = 0.f, ti = 0.f, to = 0.f;
            XrTrim(&tt, &tb);
            XrTrimSides(&ti, &to);
            if (tt > 0.f || tb > 0.f || ti > 0.f || to > 0.f)
                Line(s, " Picture trim: top %.1f%%, bottom %.1f%%, inner (nose side) %.1f%%, outer %.1f%% not drawn", tt * 100.f,
                     tb * 100.f, ti * 100.f, to * 100.f);
        }
        if (g_rcObj && g_detailFovDeg != 0.f && g_rcZoomLast > 0.f)
            Line(s, " Detail distances: as at %.0f deg (zoom %.2f, the headset's own would be %.2f)",
                 g_detailFovDeg > 0.f ? g_detailFovDeg : g_gameFovDeg, g_rcZoomLast, g_rcZoomGame);
        Line(s, " Per-eye rendering: %s   Stable camera: %s", !g_perEye ? "off" : g_canted ? "canted" : "off-centre",
             g_stableCam ? "ON" : "off");
        bool upOn = DlssActive();
        if (upOn)
            Line(s, " Anti-aliasing: %s   sharpening %.1f", DlssStatusText(), UpSharpness());
        else
            Line(s, " Anti-aliasing: temporal AA %s (sharpness %.1f)%s%s", TaaStatusText(), TaaSharpness(), DlssStatusText()[0] ? "   upscaler: " : "",
                 DlssStatusText());
        Line(s, " Foveated rendering: %s", VrsStatusText());
        Line(s, " == PANELS AND SEAT ===========================================================");
        Line(s, " HUD elements: %s   Calibration: %s", panelNames[st.panelMode & 3], g_calib ? XrPanelName(g_calibPanel) : "off");
        Line(s, " Car: %ls   seat %s", st.car[0] ? st.car : L"-", st.car[0] ? (st.carSeat ? "for this car" : "default") : "-");
        Line(s, " Seat offset: forward %+.0f cm, up %+.0f cm    HUD depth: %s", st.seatFwd * 100.f, st.seatUp * 100.f,
             g_hudDepth > 0 ? (std::to_string(g_hudDepth).substr(0, 4) + " m").c_str() : "infinity");
        Line(s, " == HOTKEYS (work while the game window has focus; change them in gh3vr.ini [hotkeys]) ==");
        auto hk = [&](HotAction a, const char* what) { Line(s, "   %-22s %s", HotText(a), what); };
        hk(HK_VR, "VR on / off (starts by itself at boot when a headset is found)");
        hk(HK_RECENTER, "recenter (seat position and flat screen)");
        hk(HK_FLAT, "flat view on / off (whole game screen, e.g. to read HUD messages)");
        hk(HK_CONSOLE, "hide / show this window");
        hk(HK_SEAT_FWD, "seat forward 1 cm   (seat changes are saved for the current car)");
        hk(HK_SEAT_BACK, "seat back 1 cm");
        hk(HK_SEAT_UP, "seat up 1 cm");
        hk(HK_SEAT_DOWN, "seat down 1 cm");
        hk(HK_STABLE, "stable camera: remove the game's simulated head motion");
        hk(HK_FOVEATED, "foveated rendering: off / quality / balanced / performance");
        if (upOn) {
            hk(HK_TAA_SHARPER, "upscaler sharpening +0.1 (0 = off ... 1)");
            hk(HK_TAA_SOFTER, "upscaler sharpening -0.1");
        } else {
            hk(HK_TAA, "temporal anti-aliasing on / off");
            hk(HK_TAA_SHARPER, "anti-aliasing sharpness +0.1 (0 = off ... 1)");
            hk(HK_TAA_SOFTER, "anti-aliasing sharpness -0.1");
        }
        hk(HK_PANELS, "speedometer element off / on (kept for this car)");
        hk(HK_HIDE_HUD, "hide the whole HUD / show it again (until the game is closed)");
        hk(HK_CALIB, "HUD calibration on / off (off saves: for the car you are in, else the default)");
        hk(HK_HUD_DEFAULT, "HUD: the layout on screen becomes the default for all cars without their own");
        Line(s, "       Tab            switch map / speedo");
        Line(s, "       arrows         move the element in the cockpit 1 cm (Shift: 1 mm)");
        Line(s, "       Ctrl+arrows    resize the capture area");
        Line(s, "       Alt+arrows     move the capture area 1 px (Shift x10)");
        Line(s, "       PgUp / PgDn    panel farther / nearer    + / -  panel size");
        hk(HK_FPS, "fps / stereo pairs readout in the headset");
        hk(HK_PERF, "live performance display in the headset on / off (last 30 s; also in gh3vr_stats.txt)");
        hk(HK_CAPTURE, "HUD layer snapshot into gh3vr_hud_<n>.raw (diagnostics)");
        Line(s, " ------------------------------------------------------------------------------");
        Line(s, " Settings: gh3vr.ini (resolution, scale, mirror, stable_camera, console) and");
        Line(s, " gh3vr_panels.ini next to the game. Log: gh3vr.log");
        SHORT need = SHORT(std::count(s.begin(), s.end(), '\n') + 1);
        if (need > rows) {
            COORD big = GetLargestConsoleWindowSize(out);
            SHORT fit = big.Y > 0 && need > big.Y ? big.Y : need;
            COORD sz{98, need};
            SetConsoleScreenBufferSize(out, sz);   // buffer holds everything; the window shows what fits
            SMALL_RECT w{0, 0, 97, SHORT(fit - 1)};
            SetConsoleWindowInfo(out, TRUE, &w);
            rows = need;
        }
        LivePublish(s, fps, pps);
        if (ownWindow) ConsoleWrite(out, s);
    }
}

DWORD WINAPI Worker(LPVOID)
{
    DxEnableDred();   // FH3: first, before the game makes its device (DxDredReport)
    DxSkyEarly();     // then the PSO hooks, before it makes its post-process PSOs
    Sleep(5000);
    if (!BuildVtable()) return 0;
    BuildMultiCamVtable();
    BuildUiVtable();
    BuildSplitViewVtable();
    CloseHandle(CreateThread(nullptr, 0, Hotkeys, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, KeyPollThread, nullptr, 0, nullptr));   // FH3: not KeyHookThread (see there)
    o_BinkNext = reinterpret_cast<BinkNextFn>(JoyIatHook("bink2winrt_x64.uni10.dll", "BinkNextFrame", (void*)&Hook_BinkNext));
    Log("video: Bink's frames %s", o_BinkNext ? "watched (full-screen videos flat)" : "NOT watched (no import found)");
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        // (always: the status is published for GrayHorizon Settings also with console=0)
        CloseHandle(CreateThread(nullptr, 0, StatusThread, LPVOID(INT_PTR(GetPrivateProfileIntW(L"settings", L"console", 1, ini))), 0,
                                 nullptr));
        Fh3StartCheck(ini);   // started from GrayHorizon Settings? (else: a note, and the mod carries on)
    }
    bool dxEarly = InstallDxHooks(), dx = false;
    ULONGLONG dxSince = GetTickCount64(), dxScene = 0;
    FindUiScene();
    // Rescan every 10 s, and early (at most every 2 s) when the game is presenting but the
    // hooked main camera has gone quiet for 0.5 s, or the stable camera lost the player car.
    ULONGLONG lastScan = 0, lastReport = GetTickCount64();
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (dxEarly && !dx) {
            // the frame hooks: at once without the Steam overlay; with it, 1 s after the game's first UI scene (its
            // swapchain is made and the overlay has hooked it by then - see InstallDxHooksLate); 60 s at the most
            bool overlay = GetModuleHandleW(L"GameOverlayRenderer64.dll") != nullptr;
            char sc[64];
            if (!dxScene && ReadUiScene(sc, sizeof(sc)) && sc[0]) dxScene = now;
            bool late = now - dxSince >= 60000;
            if (!overlay || (dxScene && now - dxScene >= 1000) || late) {
                dxEarly = false;
                dx = InstallDxHooksLate();
                Log("dx frame hooks %s %.1f s after the device hooks (%s)", dx ? "in" : "FAILED", (now - dxSince) / 1000.0,
                    !overlay ? "no Steam overlay" : late ? "Steam overlay, no UI scene seen in 60 s" : "after the Steam overlay's");
                if (dx && late) XrOnResize();   // the game's boot resize has passed unseen: VR may start at once
            }
        }
        bool quiet = dx && g_xrEnabled && g_lastMainViewMs && now - LastPresentMs() < 500
                     && now - g_lastMainViewMs > 500;
        bool early = (quiet || g_rescanReq) && now - lastScan >= 2000;
        if (lastScan == 0 || now - lastScan >= 10000 || early) {
            g_rescanReq = false;
            int n = SwapObjects();
            lastScan = GetTickCount64();
            if (n) Log("swap pass%s: %d new object(s) in %llu ms", early ? " (early)" : "", n, lastScan - now);
        }
        {
            // other cars: the list of car objects around the camera, every 2 s while driving in VR
            // other_cars_scan (gh3vr.ini, re-read every 5 s): 0 stops the scan, for testing while the game runs
            static ULONGLONG lastIni;
            static LONG scanOn = 1;
            if (now - lastIni >= 5000) {
                lastIni = now;
                wchar_t ini[MAX_PATH];
                XrSettingsPath(ini);
                wchar_t nb[32];
                GetPrivateProfileStringW(L"settings", L"near_clip", DxDepthClamp() ? L"0" : L"0.01", nb, 32, ini);   /* depth_clamp: the game's own */
                float nc = float(_wtof(nb));
                if (nc < 0.f || nc > 1.f) nc = 0.f;
                if (fabsf(nc - g_nearClip) > 1e-4f) Log("near plane: %.3f m in VR (near_clip; 0 = the game's own)", nc);
                g_nearClip = nc;
                LONG on = GetPrivateProfileIntW(L"settings", L"other_cars_scan", 1, ini) != 0;
                if (on != scanOn) Log("other cars: scan %s (other_cars_scan)", on ? "on" : "OFF");
                scanOn = on;
            }
            LiveScaleTick();   // a new render scale in the ini applies at the next pause
            LearnBlinkTick();  // learning mode: "Learning mode active" every 30 s and after a pause
            TrimPreviewTick(); // the Trim page's black edges: on while it is open
            if (scanOn && dx && g_xrEnabled && g_frameEye.eye >= 0) {
                double eye[3] = {g_rawHi[0], g_rawHi[1], g_rawHi[2]};
                OcTick(eye, now, g_base + RVA_CARPRES_VT1, g_base + RVA_CARPRES_VT2);
            }
        }
        {   // every UI scene change goes into the log (the names the game uses)
            static ULONGLONG lastFind;
            if (!g_uiSceneKey && now - lastFind >= 5000) {
                lastFind = now;
                FindUiScene();
            }
            static char lastScene[64];
            char sc[64];
            static bool watching;
            if (g_uiSceneKey && !watching) {
                watching = true;
                HANDLE h = CreateThread(nullptr, 0, SceneWatchThread, nullptr, 0, nullptr);
                if (h) SetThreadPriority(h, THREAD_PRIORITY_BELOW_NORMAL), CloseHandle(h);
            }
            bool haveSc = ReadUiScene(sc, sizeof(sc));
            if (haveSc) UiSceneNote(sc);
            if (haveSc && strcmp(sc, lastScene)) {
                static ULONGLONG sceneAt;
                if (sceneAt) SdDump(lastScene, now - sceneAt);
                sceneAt = now;
                Log("ui scene: '%s' -> '%s'%s", lastScene, sc, !g_uiSceneOn ? "" : strcmp(sc, "Hud") ? " (flat screen)" : " (3D in the cockpit)");
                if (!strcmp(sc, "Hud")) g_hudSeen = true;
                if (!strcmp(lastScene, "Hud") && !strncmp(sc, "Scene_0x", 8)) {
                    if (UiSceneFromHud(sc)) strcpy_s(g_cineCand, sc);
                    else Log("cinematic view: '%s' came through another scene after driving - not the screen without a menu", sc);
                }
                g_cineSceneOn = g_cineSceneName[0] && !strcmp(sc, g_cineSceneName);
                strcpy_s(lastScene, sc);
                XrSetupNagScene(sc);
                static int loadReports;   // (the loading phases: the first dozen scene changes)
                if (loadReports < 12) loadReports++, DxLoadReport(sc);
            }
            // (2026-12-09: telemetry is entered straight from driving as well - the fly-by scene is the one where the
            // cinematic camera then runs)
            if (g_cineCand[0] && g_cineClsActive && !strcmp(lastScene, g_cineCand) && strcmp(g_cineCand, g_cineSceneName)) {
                strcpy_s(g_cineSceneName, g_cineCand);
                g_cineSceneOn = true;
                Log("cinematic view: '%s' is the screen without a menu this session (from driving, the cinematic camera on)", g_cineCand);
            }
            XrSetupNagTick();
        }
        if (now - lastReport >= 5000) {
            lastReport = now;
            RenderCamHookCheck(reinterpret_cast<uintptr_t>(static_cast<void*>(g_mainCam)));
            {
                LONG zc = InterlockedExchange(&g_rcZoomCalls, 0), za = InterlockedExchange(&g_rcZoomAll, 0);
                static int saidZoom;
                if (za && saidZoom < 12) {
                    saidZoom++;
                    Log("detail_fov: zoom %.4f handed to the game instead of %.4f (game FOV %.1f deg), %.1f times/s of %.1f asked", g_rcZoomLast, g_rcZoomGame,
                        g_gameFovDeg, zc / 5.0, za / 5.0);
                }
            }
            {
                wchar_t tini[MAX_PATH];
                XrSettingsPath(tini);
                // snow_fix: re-read here, so it can be changed while the game runs
                LONG sf = LONG(GetPrivateProfileIntW(L"settings", L"snow_fix", 1, tini));
                if (sf != g_snowFix) Log("snow_fix %ld", sf);
                g_snowFix = sf;
                LONG sw = InterlockedExchange(&g_snowWrites, 0), sc = InterlockedExchange(&g_snowCuts, 0), sn = InterlockedExchange(&g_snowFrames, 0);
                if (g_fxPm && sw) Log("weather particles: previous view set %ld times/5s over %ld views (%ld cuts)", sw, sn, sc);
                // TEST 11-19 (particle culling): the particle manager's floats +0x600..+0x9ff while in VR (4 reports)
                static int fxSaid;
                if (g_fxPm && g_wideFov > 0.f && fxSaid < 4) {
                    fxSaid++;
                    __try {
                        const float* f = reinterpret_cast<const float*>(g_fxPm + 0x600);
                        for (int row = 0; row < 64; row++) {
                            char line[256];
                            int o = sprintf_s(line, "fx pm +0x%03x:", 0x600 + row * 16);
                            for (int k = 0; k < 4; k++) o += sprintf_s(line + o, sizeof(line) - o, " %10.4f", f[row * 4 + k]);
                            Log("%s", line);
                        }
                        Log("fx pm: game FOV %.2f deg, wide %.2f deg, scene tanV %.4f", g_gameFovDeg, g_wideFov * 57.29578f, g_sceneTanV);
                    } __except (EXCEPTION_EXECUTE_HANDLER) {}
                }
            }
            Log("report:");
            if (g_ocTracked || g_ocSent) Log("other cars: %ld car object(s) listed, %ld nearest in the last frame", g_ocTracked, g_ocSent);
            Report();
            if (dx) ReportDx();
            GhCpuReportLite();   // busiest threads and the cores they run on (ghcpu.inc)
            XrReport();
        }
        Sleep(200);
    }
}

}   // namespace
bool ExpoGamePaused() { return GamePaused(); }   // (dxhook: the scene-black log)

// Learning mode (xrhook TuneTick / TuneTryHalf, 2026-12-17): would the next pause (FH5 / FH6: the next live change) change
// the size, render scale or trim - the drive's plan as the applier sees it. A drive the applier cannot bring closer to its
// plan (the render size's 640 floor raised 50% to 56%; the untrimmed size drifted 32 px in rounding) counts as it runs,
// instead of "pause the game to continue" for ever (GrayHorizon's FH3 runs: the pause did nothing, the drive never counted).
bool CamLiveChangeWaits()
{
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    UINT ow = 0, oh = 0, w = 0, h = 0;
    float use = 0.f, scIni = -1.f;
    LiveTrim lt{};
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh)) return true;   // (not known this moment: as if it waits)
    return LiveTarget(ini, &ow, &oh, &w, &h, &use, &scIni, &lt) && (w != gw || h != gh || ow != co || oh != coh || lt.chg);
}

// dxhook's way into ghcpu.inc (inside the namespace above): which core the submit / present thread is on
void GhCpuSample(int what) { GhCpuSampleIn(what); }
// xrhook (PanelOn): the driving HUD seen this session - no HUD panels before (GrayHorizon 2026-12-12: the cutouts showed over
// the long first start while the shaders compiled)
bool CamHudSeen() { return g_hudSeen; }
LONG CamCoreActive() { return g_coreActive; }   // (dxhook's cache test: Enter only into FH3)

// OpenXR Toolkit in FH3 (2026-11-14): GetAsyncKeyState sees nothing in the app sandbox, so the Toolkit's Ctrl+F1..F3
// did nothing; xrhook points its GetAsyncKeyState at one that also asks this (the keys FH3's window reported).
bool Fh3KeyDown(int vk)
{
    auto d = [](int k) { return k > 0 && k < 256 && g_keyDown[k] != 0; };
    if (vk == VK_CONTROL) return d(VK_LCONTROL) || d(VK_RCONTROL) || d(VK_CONTROL);
    if (vk == VK_SHIFT) return d(VK_LSHIFT) || d(VK_RSHIFT) || d(VK_SHIFT);
    if (vk == VK_MENU) return d(VK_LMENU) || d(VK_RMENU) || d(VK_MENU);
    return d(vk);
}

bool UiSceneVideo() { return UiSceneVideoNow(); }
float CamGameFov() { return g_gameFovDeg; }

// xinput_proxy.cpp's way into ghjoy.inc (inside the namespace above)
void JoyXInputFilter(DWORD user, void* state) { JoyXiFilter(user, state); }
bool JoyXInputKeyHidden(WORD vk) { return JoyXiKeyHidden(vk); }

void FxLog(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    LogV(fmt, ap);
    va_end(ap);
}

// FH4 rewrites UserConfigSelections from its menu preset on exit, which puts MirrorResolution
// back to 320 (the menu maximum). We run from the import table, before the game reads the
// file, so raise it here on every launch. 640 = readable signs in the mirrors in VR at no
// measurable fps cost (2026-09-23). Binary edit: the file is CRLF XML.
// The game's settings file (UserConfigSelections). FH3: the same file and format as FH4 (resolution, SSAO, motion blur;
// no MirrorResolution - that edit is skipped), kept in its package's TempState:
// %LOCALAPPDATA%\Packages\Microsoft.OpusPG_8wekyb3d8bbwe\TempState\scratch\User_PCLocalStorageDirectory\
// ConnectedStorage\ForzaUserConfigSelections\UserConfigSelections - beside LocalState, the mod's data folder
// (XrDataDir), which works out the package folder inside the sandbox and out. The sandbox may write it.
bool GameConfigPath(const wchar_t* ini, wchar_t (&path)[MAX_PATH])
{
    (void)ini;
    XrDataDir(path);
    wchar_t* sl = wcsrchr(path, L'\\');
    if (!sl || _wcsicmp(sl, L"\\LocalState")) return false;   // not in a package (no FH3 package folder found)
    *sl = 0;
    wcscat_s(path, L"\\TempState\\scratch\\User_PCLocalStorageDirectory\\ConnectedStorage\\"
                   L"ForzaUserConfigSelections\\UserConfigSelections");
    return true;
}

// Replace the value="..." of the first <Tag ...> in FH4's config XML. Returns the old value.
int SetXmlValue(std::string& s, const char* tag, int value)
{
    size_t t = s.find(tag);
    size_t v = t == std::string::npos ? t : s.find("value=\"", t);
    size_t end = v == std::string::npos ? v : s.find('"', v + 7);
    if (end == std::string::npos || end - (v + 7) > 6) return -1;
    int old = atoi(s.c_str() + v + 7);
    if (old != value) s.replace(v + 7, end - (v + 7), std::to_string(value));
    return old;
}

// gh3vr.ini [settings]:
//   resolution = auto | WIDTHxHEIGHT | off   (FH4's render resolution; the menu can't set these)
//   scale      = 1.0                          (auto: multiplies the headset's recommended height)
//   mirror     = 640                          (minimum mirror resolution; 0 = leave alone)
//   auto_detected = WxH                       (written in VR, used by resolution=auto)
void ApplyConfigOverrides()
{
    wchar_t ini[MAX_PATH], rbuf[64];
    XrSettingsPath(ini);
    if (GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES) {
        FILE* d = nullptr;
        if (_wfopen_s(&d, ini, L"w") == 0 && d) {
            fputs("; FH3 VR settings, applied every launch before the game reads its own config.\n"
                  "; resolution: auto (match the headset, detected in VR, used from the next launch),\n"
                  ";             WIDTHxHEIGHT (e.g. 3722x3456), or off (keep FH3's own setting)\n"
                  "; scale: with auto, multiplies the headset's recommended height (0.25 - 3)\n"
                  "; mirror: minimum mirror resolution (FH3's menu caps it at 320; 0 = leave alone)\n"
                  "; stable_camera: 1 removes the game's simulated head motion in VR (F12 toggles in game)\n"
                  "; per_eye: 1 renders each eye's own off-centre view (~29% fewer pixels, faster, but FH3\n"
                  ";   can't fully handle the skewed view: grass flashes in the right eye, SSAO edge,\n"
                  ";   stretched HUD), 0 = one wide view for both eyes (default; F11 toggles in game)\n"
                  "; hud_depth: metres at which the HUD appears (0 = infinity, as the game draws it)\n"
                  "; hud_shift: per-eye on: HUD placement (1.0 = distant names and markers line up;\n"
                  ";   leave at 1.0 unless your headset reports its FOV or IPD wrongly)\n"
                  "; foveated: 0 off, 1 quality, 2 balanced, 3 performance - sharp centre, coarser edges,\n"
                  ";   ~14% more fps at 2 when GPU-bound (its hotkey cycles in game)\n"
                  "; anti_aliasing: 1 = temporal anti-aliasing, no shimmer on trees and fences (works with MSAA\n"
                  ";   off in FH3's video menu too - the fastest); taa_sharpness: 0 (off) - 1.0 (standard) - 2.0 (strongest)\n"
                  "; taa_near: 0 - 3, keeps gauges and the cockpit crisp while you turn your head (0 = off,\n"
                  ";   higher = reacts to smaller head movements),\n"
                  ";   for everything within taa_near_distance metres (default 1.5)\n"
                  "; upscale: dlss = render smaller, NVIDIA DLSS rebuilds the headset resolution (RTX cards;\n"
                  ";   nvngx_dlss.dll next to the game); fsr = the same with AMD FSR (any GPU;\n"
                  ";   amd_fidelityfx_*.dll next to the game); upscale_scale 0.67 / 0.58 / 0.5, 1.0 = native AA\n"
                  "; upscale_sharpness: sharpening of the upscaled image, 0 - 2.0; auto = none with DLSS,\n"
                  ";   the usual amount with FSR. The sharpening hotkeys change it while an upscaler is on\n"
                  ";   (and taa_sharpness otherwise).\n"
                  "; dlss_preset: auto (NVIDIA's default transformer model on RTX 40/50, the older model E on\n"
                  ";   RTX 20/30: about half the cost), default, or a letter (E, K...)\n"
                  "; console: 1 shows the status / hotkey window (the status window hotkey hides it)\n"
                  "; osd: 1 shows hotkey results as text in the headset\n"
                  "; safe_mode: 1 turns off upscaling, foveated rendering, anti-aliasing, per-eye rendering and\n"
                  ";   all OpenXR API layers for this run (your other settings stay as they are). If a problem\n"
                  ";   goes away in safe mode, turn the features back on one at a time to find the cause.\n"
                  "; half_rate: 1 = for slower PCs: the game only needs the headset's refresh rate in fps\n"
                  ";   (e.g. 90 at 90 Hz) instead of double; the headset fills every other refresh. Costs\n"
                  ";   smoothness and some depth wobble on things rushing past. Only if you can't get double.\n"
                  "[settings]\nresolution=auto\nscale=1.0\nmirror=640\nstable_camera=1\nper_eye=0\nhud_depth=1.0\nfoveated=0\n"
                  "anti_aliasing=0\ntaa_sharpness=1.0\nupscale=off\nupscale_scale=0.67\nupscale_sharpness=auto\ndlss_preset=auto\nconsole=1\nosd=1\n"
                  "safe_mode=0\n"
                  "\n; Hotkeys: Ctrl / Shift / Alt + a key (F1-F24, A-Z, 0-9, Space, Up, Down, Left, Right,\n"
                  "; PgUp, PgDn, Home, End, Insert, Delete, Tab, Enter, Num0-Num9...). Several combos per\n"
                  "; action are separated by commas (e.g. seat_forward=Ctrl+Up, Alt+F18); none = no key.\n"
                  "; Modifiers must match exactly. Read at game start.\n"
                  "[hotkeys]\n"
                  "vr_toggle=F8\nrecenter=Ctrl+Space\n"
                  "seat_forward=Ctrl+Up\nseat_back=Ctrl+Down\nseat_up=Ctrl+PgUp\nseat_down=Ctrl+PgDn\n"
                  "stable_camera=F12\nper_eye=Ctrl+Shift+F11\n"
                  "panels=F11\nfoveated=F10\ncalibration=F7\n"
                  "flat_view=F2\nconsole=F9\nanti_aliasing=Ctrl+Shift+F12\n"
                  "taa_sharper=Ctrl+Shift+PgUp\ntaa_softer=Ctrl+Shift+PgDn\nfps=F5\nperformance=F6\n"
                  "\n; resolution=auto: pick a resolution per headset. The key is the headset's FOV\n"
                  "; fingerprint (settings/headset, written in VR), matched within 1.5 degrees:\n"
                  ";   L67_R45_U57_D57=5240x3456\n"
                  "[resolutions]\n", d);
            fclose(d);
        }
    }
    {   // canted per-eye is the only mode since 1.3.0 (2026-11-07): the off-centre and "one wide view for both eyes" modes are
        // retired (no trim, more pixels; a player could not set a trim, not knowing they were in the wide mode). An ini from
        // before - or none, FH3 / FH4 defaulted to the wide mode - is put on canted here, before anything reads it.
        int pe = int(GetPrivateProfileIntW(L"settings", L"per_eye", -1, ini)), ca = int(GetPrivateProfileIntW(L"settings", L"canted", -1, ini));
        if (pe != 1 || ca != 1) {
            WritePrivateProfileStringW(L"settings", L"per_eye", L"1", ini);
            WritePrivateProfileStringW(L"settings", L"canted", L"1", ini);
            Log("config: per_eye=%d canted=%d -> canted per-eye rendering (the other modes are retired since 1.3.0)", pe, ca);
        }
    }
    g_safeMode = GetPrivateProfileIntW(L"settings", L"safe_mode", 0, ini) != 0;
    g_osd = GetPrivateProfileIntW(L"settings", L"osd", 1, ini) != 0;
    {   // half_rate: 0 / 1, or auto (no line) - learning mode's choice per headset (XrHalfRateFor); resolution=auto may
        // find another headset below and asks again
        wchar_t hs0[64];
        GetPrivateProfileStringW(L"settings", L"headset", L"", hs0, 64, ini);
        g_halfRate = XrHalfRateFor(ini, hs0) && !g_safeMode;
        g_halfPace = g_halfRate;
    }
    if (g_halfRate) Log("config: half_rate=1 - one stereo pair per two headset refreshes");
    Log("FH3 VR %s%s", FH3VR_VERSION, g_safeMode ? " - SAFE MODE: upscaling, foveated rendering, anti-aliasing, "
                                                 "per-eye rendering and OpenXR API layers off (gh3vr.ini safe_mode)" : "");
    XrGpuFirstRun(ini);
    {
        wchar_t hs0[64];
        GetPrivateProfileStringW(L"settings", L"headset", L"", hs0, 64, ini);
        XrCfgHeadset(hs0);
    }
    GetPrivateProfileStringW(L"settings", L"resolution", L"auto", rbuf, 64, ini);
    int resW = 0, resH = 0;
    float autoScale = 0.f;   // resolution=auto with DLSS / FSR: the render scale Automatic picked (0 = upscale_scale)
    if (!_wcsicmp(rbuf, L"auto")) {
        // the last headset seen: its [resolutions] entry if there is one, else its auto size
        GetPrivateProfileStringW(L"settings", L"headset", L"", g_launchHeadset, 64, ini);
        wchar_t det[64];
        GetPrivateProfileStringW(L"settings", L"auto_detected", L"", det, 64, ini);
        // ...unless the headset connected right now is another one seen before (module swap):
        // asked through a helper process (xrhook XrProbeHeadset; gh3vr.ini probe_headset=0 = off)
        unsigned pw = 0, ph = 0;
        if (!g_safeMode && GetPrivateProfileIntW(L"settings", L"probe_headset", 1, ini) && XrProbeHeadset(&pw, &ph)) {
            wchar_t now[64];
            if (!XrHeadsetByShape(ini, pw, ph, now, 64)) {
                // a headset not seen before: its own recommended size for this start, so the picture and the upscaler are
                // right from the first start on (new install of the FH6 mod, 2026-10-11: the game's flat-screen size, no
                // DLSS). The canted image is narrower; how much is known once VR runs - the exact size applies next start.
                g_launchHeadset[0] = 0;
                XrCfgHeadset(L"");
                bool cant = GetPrivateProfileIntW(L"settings", L"per_eye", 0, ini) != 0 && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0;
                if (pw >= 640 && ph >= 640) {
                    int fw = cant && pw > ph * 9 / 10 ? int(ph * 9 / 10) : int(pw), fh = int(ph);
                    {   // a pixel budget: headsets recommend far more than a first start should try (Crystal Super: 32 MP per eye,
                    // 58 of 72 pairs/s on an RTX 5090 in FH5, 2026-10-11). 18 MP per eye with an upscaler, 9 MP without.
                    wchar_t up0[16], card0[128];
                    GetPrivateProfileStringW(L"settings", L"upscale", L"off", up0, 16, ini);
                    GetPrivateProfileStringW(L"settings", L"gpu_card", L"", card0, 128, ini);
                    bool upOn = !_wcsicmp(up0, L"fsr") || !_wcsicmp(up0, L"dlss");   // (FH4: any other card than an RTX gets FSR)
                        (void)card0;
                    double px = double(fw) * double(fh), cap = upOn ? 18e6 : 9e6;
                    if (px > cap) {
                        double k = sqrt(cap / px);
                        fw = int(fw * k), fh = int(fh * k);
                    }
                }
                    swprintf_s(det, L"%dx%d", fw, fh);
                } else det[0] = 0;
                Log("config: this headset (%ux%u per eye) has not been seen in VR yet - first start at %ls (the exact size for "
                    "its field of view applies at the next start)", pw, ph, det[0] ? det : L"the game's own size");
            } else if (wcscmp(now, g_launchHeadset)) {
                Log("config: headset now %ls (last session: %ls)", now, g_launchHeadset[0] ? g_launchHeadset : L"none");
                wcscpy_s(g_launchHeadset, now);
                XrCfgHeadset(now);
                int aw = 0, ah = 0;
                det[0] = 0;
                if (XrAutoSizeFor(ini, now, ph, &aw, &ah)) swprintf_s(det, L"%dx%d", aw, ah);
            }
        }
        if (!g_safeMode) {   // the headset found now may have its own rate choice (or an old half_rate to move to auto)
            bool h = XrHalfRateFor(ini, g_launchHeadset);
            if (h != g_halfRate) {
                g_halfRate = h;
                g_halfPace = h;
                Log("config: half_rate=%d for headset %ls", h ? 1 : 0, g_launchHeadset);
            }
        }
        XrStartPlan(ini, g_launchHeadset);   // learning mode starts by itself here when the headset has no size of its own
        if (LookupResolution(ini, g_launchHeadset, &resW, &resH)) {
            Log("config: resolution table: headset %ls -> %dx%d", g_launchHeadset, resW, resH);
        } else if (const char* fullMode = nullptr; XrAutoFull(ini, g_launchHeadset, &resW, &resH, &fullMode, &autoScale)) {
            Log("config: resolution auto -> %dx%d (headset '%ls', %s)", resW, resH, g_launchHeadset, fullMode);
        } else if (swscanf_s(det, L"%dx%d", &resW, &resH) != 2) {
            resW = resH = 0;
            Log("config: resolution=auto, nothing detected yet (VR measures it, then sizes change live)");
        } else {
            XrGpuScale(ini, &resW, &resH);
        }
    } else if (_wcsicmp(rbuf, L"off") && swscanf_s(rbuf, L"%dx%d", &resW, &resH) != 2) {
        resW = resH = 0;
        Log("config: resolution '%ls' not understood - left alone", rbuf);
    }
    else if (_wcsicmp(rbuf, L"off"))
        XrFixShape(ini, &resW, &resH);
    {
        // upscale=dlss: FH4 renders at upscale_scale of the headset size, DLSS rebuilds it
        // every size a multiple of 8 (the game's SSAO left a comb of dark pixels along edges at 2766x3122 and 4130x4660)
        if (resW > 0 && resH > 0) resH = XrTrimHeight(ini, resH);   // trim_top / trim_bottom (canted mode)
        if (resW > 0 && resH > 0) resW = XrTrimWidth(ini, resW);    // trim_inner / trim_outer (canted mode)
        g_wideScreen = !g_safeMode && GetPrivateProfileIntW(L"settings", L"wide_screen", 0, ini) != 0;
        if (g_wideScreen && resW > 0 && resH > 0) {
            int w0 = resW, h0 = resH;
            WideShape(&resW, &resH);
            Log("config: wide_screen=1 - headset images %dx%d made 16:9: %dx%d", w0, h0, resW, resH);
        }
        if (resW > 0 && resH > 0) resW = (resW + 4) & ~7, resH = (resH + 4) & ~7;
        // The game's settings file only takes a size of at least 640x480 (below that the write is skipped and the game
        // keeps its own, e.g. 3840x2160 - GitHub issue #25, FH3: a small WMR headset image on an RTX 2080 SUPER). The
        // headset image is brought up to that, keeping its shape.
        // 640 on BOTH sides (2026-11-26, GitHub #27 repro): a picture under 640 tall looks terrible anyway, and the mod's small-picture skip (DlssResources: under 640 = not the game's frame) then left the eye images empty
        if (resW > 0 && resH > 0 && (resW < 640 || resH < 640)) {
            float k = fmaxf(640.f / float(resW), 640.f / float(resH));
            int w0 = resW, h0 = resH;
            resW = (int(ceilf(float(resW) * k)) + 7) & ~7, resH = (int(ceilf(float(resH) * k)) + 7) & ~7;
            Log("config: headset image %dx%d is below the 640x640 minimum - %dx%d", w0, h0, resW, resH);
        }
        wchar_t up[16], us[16];
        GetPrivateProfileStringW(L"settings", L"upscale", L"off", up, 16, ini);
        XrHsString(ini, L"upscale_scale", L"0.67", us, 16);   // per headset, else [settings]
        XrHsLog(ini);
        float sc = float(_wtof(us));
        if (sc < 0.33f || sc > 1.f) sc = 0.67f;
        if (autoScale <= 0.f) XrHsHalfScale(ini, &sc);   // a learned half-rate scale; Automatic's pick still wins
        g_iniScaleStart = IniRenderScale(ini);           // (live render scale: a change from this applies in a pause)
        if (autoScale > 0.f) {   // Automatic picks the render scale with the size (xrhook XrAutoFull)
            sc = autoScale;
            Log("config: render scale %.2f from Automatic (upscale_scale is for a size set by hand)", sc);
        }
        int mode = !_wcsicmp(up, L"dlss") ? 1 : !_wcsicmp(up, L"fsr") ? 2 : 0;
        if (g_safeMode) mode = 0;
        if (mode == 1) {   // DLSS needs an NVIDIA RTX card: any other gets AMD FSR (FSR 3.1.5 tested 2026-10-11)
            wchar_t card[128];
            GetPrivateProfileStringW(L"settings", L"gpu_card", L"", card, 128, ini);
            if (card[0] && !wcsstr(card, L"RTX")) {
                mode = 2;
                wcscpy_s(up, L"fsr");
                Log("config: upscale=dlss, but '%ls' is not an NVIDIA RTX card - AMD FSR instead", card);
            }
        }
        if (mode && resW > 0 && resH > 0) {
            int ow = resW, oh = resH;
            // multiples of 8: at 2766x3122 the game's SSAO (High) left a comb of dark pixels along edges (FH5, 2026-10-06)
            resW = int(float(ow) * sc + 4.f) & ~7;
            resH = int(float(oh) * sc + 4.f) & ~7;
            // the render size too: under 640x480 the game would keep its own size and the upscaler would get a
            // picture bigger than its output (black world, only the HUD - GitHub issue #25). Raise the scale until it fits.
            if (resW < 640 || resH < 640) {
                float sc0 = sc;
                while ((resW < 640 || resH < 640) && sc < 1.f) {
                    sc = fminf(1.f, sc + 0.01f);
                    resW = int(float(ow) * sc + 4.f) & ~7;
                    resH = int(float(oh) * sc + 4.f) & ~7;
                }
                Log("config: render size under the 640x640 minimum at scale %.2f - scale %.2f (%dx%d)", sc0, sc,
                    resW, resH);
            }
            DxSetUpscale(mode, unsigned(ow), unsigned(oh), sc);
            const wchar_t* js = mode == 2 ? L"fsr_jitter_sign" : L"dlss_jitter_sign";
            const wchar_t* ms = mode == 2 ? L"fsr_mv_sign" : L"dlss_mv_sign";
            DlssSetSigns(int(GetPrivateProfileIntW(L"settings", js, 1, ini)) < 0 ? -1.f : 1.f,
                         int(GetPrivateProfileIntW(L"settings", ms, 1, ini)) < 0 ? -1.f : 1.f);
            wchar_t pr[16];
            GetPrivateProfileStringW(L"settings", L"dlss_preset", L"auto", pr, 16, ini);
            int preset = (pr[0] && !pr[1] && towupper(pr[0]) >= L'A' && towupper(pr[0]) <= L'Z') ? towupper(pr[0]) - L'A' + 1
                         : !_wcsicmp(pr, L"auto") ? -1 : 0;   // auto: by GPU (dxhook AutoPreset)
            DlssSetPreset(preset, GetPrivateProfileIntW(L"settings", L"dlss_bench", 0, ini) != 0);
            Log("config: upscale=%ls: game renders %dx%d (%.2f), headset images %dx%d, dlss_preset %ls", up, resW, resH,
                sc, ow, oh, pr);
        } else if (mode) {
            Log("config: upscale=%ls needs a resolution (auto after one VR start, or WxH) - off", up);
        }
    }
    {   // live size: the values a change is measured from (LiveScaleTick)
        int uw = 0, uh = 0;
        HsOwnRes(ini, g_resStart, 32, &uw, &uh);
        g_resStartSet = true;
        if (g_iniScaleStart < 0.f) g_iniScaleStart = IniRenderScale(ini);   // (no upscaler: never used for the scale)
    }
    int kMirrorRes = int(GetPrivateProfileIntW(L"settings", L"mirror", 640, ini));
    g_markFix = GetPrivateProfileIntW(L"settings", L"mark_fix", 1, ini) != 0;
    g_stableCam = GetPrivateProfileIntW(L"settings", L"stable_camera", 1, ini) != 0;   // F12 toggles in game (FH3: car transform +0x30 confirmed 2026-10-28)
    {
        wchar_t nw[16];
        // menu_cinematic_view (2026-12-09, GrayHorizon): everything in 3D by default; =flat puts menus, announcements and
        // the cinematic camera back on the flat screen (the single keys menu_view, announce_view, cinematic_view can still
        // turn one off). The hood / bumper and chase cameras are always 3D (GrayHorizon 2026-12-09: no switch for them).
        GetPrivateProfileStringW(L"settings", L"menu_cinematic_view", L"3d", nw, 16, ini);
        bool menuCine3D = _wcsicmp(nw, L"flat") != 0;
        Log("config: menu_cinematic_view=%s (hood / bumper / chase cameras: always 3D)", menuCine3D ? "3d" : "flat");
        GetPrivateProfileStringW(L"settings", L"no_wheel_view", L"flat", nw, 16, ini);
        g_noWheel3D = !_wcsicmp(nw, L"3d");
        g_chase3D = true;   // always 3D (2026-12-09)
        GetPrivateProfileStringW(L"settings", L"drone_view", L"3d", nw, 16, ini);
        g_drone3D = _wcsicmp(nw, L"flat") != 0;
        GetPrivateProfileStringW(L"settings", L"cinematic_view", L"3d", nw, 16, ini);   // default 3d (2026-12-09); off with menu_cinematic_view=flat too
        g_cine3D = menuCine3D && _wcsicmp(nw, L"flat") != 0;
        g_cineBars = GetPrivateProfileIntW(L"settings", L"cine_letterbox", 0, ini) != 0;
        GetPrivateProfileStringW(L"settings", L"menu_view", L"3d", nw, 16, ini);   // always VR: menus (from FH4, 2026-12-09)
        g_menu3D = menuCine3D && _wcsicmp(nw, L"flat") != 0;
        g_menuFullRate = GetPrivateProfileIntW(L"settings", L"menu_full_rate", 0, ini) != 0;
        if (g_menuFullRate) Log("config: menu_full_rate=1 - 3D menus at full rate when half rate is on");
        GetPrivateProfileStringW(L"settings", L"menu_scale", L"1.0", nw, 16, ini);
        g_menuScale = float(_wtof(nw));
        if (!(g_menuScale >= 0.3f && g_menuScale <= 3.f)) g_menuScale = 1.f;
        Log("always VR: menu_view=%s cinematic_view=%s menu_scale %.2f", g_menu3D ? "3d" : "flat", g_cine3D ? "3d" : "flat", g_menuScale);
        g_hood3D = true;   // always 3D (2026-12-09)
        Log("config: hood_view=%s", g_hood3D ? "3d" : "flat");
        GetPrivateProfileStringW(L"settings", L"chase_floor_margin", L"0.03", nw, 16, ini);
        g_chaseFloor = float(_wtof(nw));
        if (!(g_chaseFloor >= -0.3f && g_chaseFloor <= 0.3f)) g_chaseFloor = 0.03f;
        g_chaseApron = GetPrivateProfileIntW(L"settings", L"chase_shadow_apron", 1, ini) != 0;
            {   // the apron's size (1 = 2 m beside the car, 4.1 m before / behind it, plus the fade; default 2 since 2026-12-11 -
                // GrayHorizon's FH4 setting, long low-sun shadows stay under the car)
                GetPrivateProfileStringW(L"settings", L"chase_apron_scale", L"2.0", nw, 16, ini);
                float as = float(_wtof(nw));
                if (!(as >= 0.5f && as <= 3.f)) as = 2.f;
                DxSetChaseApronScale(as);
                Log("config: chase_apron_scale %.2f (the warp's shadow apron round the car, chase view)", as);
            }
        Log("config: chase_view %s, chase_floor_margin %+.2f, chase_shadow_apron %d",
            g_chase3D ? "3d (the game's chase camera in the headset, its own pose)" : "flat", g_chaseFloor, int(g_chaseApron));
    }
    {   // how often the other-cars scan reads everything (s), default 6 (was fixed at 30: new cars were missed for up
        // to 30 s, and a car without its own motion flickers at half rate)
        int fs = int(GetPrivateProfileIntW(L"settings", L"other_cars_full", 6, ini));
        g_ocFullMs = ULONGLONG(fs < 2 ? 2 : fs > 120 ? 120 : fs) * 1000;
        Log("config: other cars - a full scan every %d s (other_cars_full)", int(g_ocFullMs / 1000));
    }
    g_stableDebugPick = int(GetPrivateProfileIntW(L"settings", L"stable_debug_pick", 0, ini));
    if (g_stableDebugPick)
        Log("config: stable_debug_pick=%d - the stable camera searches again 15 s into every lock while parked and locks the "
            "FARTHEST car first (testing)", g_stableDebugPick);
    // (2026-11-16: the eye timing warp is always on at full rate. 2026-11-20: at half rate it is frame generation,
    // frame_gen, default on - off shows the other eye's last picture as it was drawn)
    g_afrWarp = g_halfRate ? GetPrivateProfileIntW(L"settings", L"frame_gen", 1, ini) != 0
                           : GetPrivateProfileIntW(L"settings", L"warp_off", 0, ini) == 0;   // (1.5.0, 2026-11-22: hidden warp_off=1 = warp off at full rate, for crash hunting - GitHub #27; a new key, so an old afr_warp=0 from 1.4 Settings is not honoured)
    if (g_halfRate) Log("config: frame generation %s (frame_gen)", g_afrWarp ? "ON" : "off - half rate without it");
    else Log("config: eye timing warp %s", g_afrWarp ? "on" : "OFF (warp_off=1)");
    {
        // hud_layer: FH4's flat HUD is drawn into a transparent texture of ours (dxhook);
        // hud_layer_alpha: 0 additive, 1 the layer's alpha, 2 its square root;
        // hud_hide_panels: what the floating panels cover is taken out of the main view
        bool hudLayer = GetPrivateProfileIntW(L"settings", L"hud_layer", 1, ini) != 0 && !g_safeMode;
        // FH3: 0 (additive) by default - its HUD layer has only 2 bits of alpha (R10G10B10A2, dxhook DxHudLayerCreate)
        int hudAlpha = int(GetPrivateProfileIntW(L"settings", L"hud_layer_alpha", 0, ini));
        DxSetHudLayer(hudLayer, hudAlpha);
        XrSetHidePanels(GetPrivateProfileIntW(L"settings", L"hud_hide_panels", 1, ini) != 0);
        Log("config: hud_layer %d, hud_layer_alpha %d", int(hudLayer), hudAlpha);
    }
    {
        wchar_t hs[16];
        GetPrivateProfileStringW(L"settings", L"hud_shift", L"1.0", hs, 16, ini);
        float v = float(_wtof(hs));
        if (v >= 0.5f && v <= 2.f) g_hudShift = v;
    }
    g_perEye = GetPrivateProfileIntW(L"settings", L"per_eye", 0, ini) != 0 && !g_safeMode;   // F11 toggles in game
    {
        wchar_t df[32];
        GetPrivateProfileStringW(L"settings", L"detail_fov", L"auto", df, 32, ini);
        g_detailFovDeg = !_wcsicmp(df, L"auto") ? -1.f : float(_wtof(df));
        if (g_detailFovDeg > 0.f && g_detailFovDeg < 20.f) g_detailFovDeg = 20.f;
        if (g_safeMode) g_detailFovDeg = 0.f;
        Log("config: detail_fov %ls (the FOV the game's detail distances are worked out for; auto = the game's own, 0 = the headset's)", df);
    }
    g_menuFit = GetPrivateProfileIntW(L"settings", L"menu_fit", 0, ini) != 0;
    g_menuFitDiag = g_menuFit;
    g_flatFovFit = GetPrivateProfileIntW(L"settings", L"flat_fov_fit", 1, ini) != 0;
    if (!g_flatFovFit) Log("config: flat_fov_fit=0 - the flat-screen camera keeps the game's FOV (sides cut in the tall picture)");
    Log("config: menu_fit %d (%s)", int(g_menuFit), g_menuFit ? "menus fitted 16:9 into a picture narrower than that"
                                                              : "menus as the game lays them out");
    {
        int hudPanels = int(GetPrivateProfileIntW(L"settings", L"hud_panels", 0, ini)) & 3;
        XrSetPanelMode(hudPanels);
        Log("config: HUD elements %s (hud_panels=%d)", hudPanels == 3 ? "off - the game's flat HUD" : "on", hudPanels);
    }
    g_uiSceneOn = GetPrivateProfileIntW(L"settings", L"ui_scene", 0, ini) != 0;
    if (!g_uiSceneOn) Log("config: ui_scene=0 - the game's UI scene is not used (3D whenever the cockpit camera is on)");
    g_canted = GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0 && !g_safeMode;      // only with per-eye on
    if (g_perEye && g_canted) Log("config: canted per-eye rendering (each eye a symmetric frustum turned outward)");
    {
        wchar_t fv[8];
        XrHsString(ini, L"foveated", L"0", fv, 8);   // per headset, else [settings]
        g_foveated = g_safeMode ? 0 : _wtoi(fv) & 3;
    }
    //   // hotkey cycles
    LoadHotkeys(ini);
    {
        wchar_t fb[16];
        GetPrivateProfileStringW(L"settings", L"taa_feedback", L"0.9", fb, 16, ini);
        bool on = GetPrivateProfileIntW(L"settings", L"anti_aliasing", 0, ini) != 0 && !g_safeMode;
        TaaSet(on, float(_wtof(fb)));
        wchar_t sh[16];
        GetPrivateProfileStringW(L"settings", L"taa_sharpness", L"0.8", sh, 16, ini);
        TaaSetSharpness(float(_wtof(sh)));
        GetPrivateProfileStringW(L"settings", L"upscale_sharpness", L"auto", sh, 16, ini);
        UpSetSharpness((sh[0] >= L'0' && sh[0] <= L'9') || sh[0] == L'.' ? float(_wtof(sh)) : -1.f);
        GetPrivateProfileStringW(L"settings", L"taa_near", L"1.0", sh, 16, ini);   // 1.0: best balance in testing
        TaaSetNear(float(_wtof(sh)));
        wchar_t nd[16];
        GetPrivateProfileStringW(L"settings", L"taa_near_distance", L"1.5", nd, 16, ini);
        TaaSetNearDist(float(_wtof(nd)));
        Log("config: temporal anti-aliasing %s (taa_near %.2f within %.2f m)", on ? "on" : "off", float(_wtof(sh)),
            float(_wtof(nd)));
    }
    {
        wchar_t hd[16];
        GetPrivateProfileStringW(L"settings", L"hud_depth", L"1.0", hd, 16, ini);
        float v = float(_wtof(hd));
        g_hudDepth = v < 0.f ? 0.f : (v > 50.f ? 50.f : v);
        Log("config: HUD depth %.2f m%s", g_hudDepth, g_hudDepth > 0 ? "" : " (infinity)");
    }
    Log("config: per-eye rendering %s at start", g_perEye ? "on" : "off");
    Log("config: stable camera %s at start", g_stableCam ? "on" : "off");
    {   // auto_start=0: VR only when the VR key is pressed (the resolution stays the headset's)
        bool autoStart = GetPrivateProfileIntW(L"settings", L"auto_start", 1, ini) != 0;
        XrSetAutoStart(autoStart);
        Log("config: auto_start %d%s", int(autoStart), autoStart ? "" : " - VR starts on the VR key only");
    }
    wchar_t path[MAX_PATH];
    if (!GameConfigPath(ini, path)) return;
    FILE* f = _wfsopen(path, L"rb", _SH_DENYNO);
    if (!f) {
        Log("config: %ls not found", path);
        return;
    }
    std::vector<char> buf;
    char chunk[65536];
    for (size_t got; (got = fread(chunk, 1, sizeof(chunk), f)) > 0;) buf.insert(buf.end(), chunk, chunk + got);
    fclose(f);
    std::string s(buf.begin(), buf.end());
    std::string orig = s;
    if (resW >= 640 && resH >= 480 && resW <= 16384 && resH <= 16384) {
        int ow = SetXmlValue(s, "<ResolutionWidth ", resW), oh = SetXmlValue(s, "<ResolutionHeight ", resH);
        Log("config: resolution %dx%d -> %dx%d", ow, oh, resW, resH);
        XrSetBootTarget(UINT(resW), UINT(resH));
    }
    if (kMirrorRes > 0) {
        size_t tag = s.find("<MirrorResolution ");
        size_t v = tag == std::string::npos ? tag : s.find("value=\"", tag);
        int cur = v == std::string::npos ? -1 : atoi(s.c_str() + v + 7);
        if (cur >= 0 && cur < kMirrorRes) {
            SetXmlValue(s, "<MirrorResolution ", kMirrorRes);
            Log("config: MirrorResolution %d -> %d", cur, kMirrorRes);
        }
    }
    {
        // SSAO still on: switching per-eye rendering on in game brings the fringes (warned at the hotkey)
        size_t o = s.find("<option id=\"SSAO\" ");
        size_t v = o == std::string::npos ? o : s.find("value=\"", o);
        g_ssaoOn = v != std::string::npos && atoi(s.c_str() + v + 7) > 0;
    }
    // (Dynamic Optimization: set to 1 = Off with the other video options below since 2026-11-14. Its <option> entry is a menu INDEX where
    // 1 = Off in FH4: a build of 2026-10-03 wrote 0 there to "switch it off" and switched it ON at
    // every launch instead. It was never the cause of anything.)
    {
        // Motion blur: with it on, FH4 stops resolving the MSAA scene the plain way once the car
        // moves (the temporal AA / upscaler lose the scene: TAA dropped out seconds after pulling
        // away, 2026-10-03), and in alternate-eye stereo it blurs along the difference between
        // the eyes anyway. Off in VR; motion_blur=1 in the ini leaves the game's setting alone.
        if (GetPrivateProfileIntW(L"settings", L"motion_blur", 0, ini) == 0) {
            int was = SetXmlValue(s, "<option id=\"MotionBlurAmount\" ", 0);
            if (was > 0) Log("config: MotionBlurAmount %d -> 0 (motion blur off in VR; motion_blur=1 keeps the game's setting)", was);
        }
    }
    // The game's video options VR needs (2026-11-14, the README's step 3): players left V-Sync, frame gen, DLSS, HDR etc. on
    // and then reported the problems they cause. Set at every start, before the game reads the file. The values are MENU
    // INDEXES and differ per game (unlocked frame rate is 7 in FH3, 4 in FH4-6; Dynamic Optimization 1 = Off), taken from
    // settings files set the README's way. gh3vr.ini game_settings=0 leaves them all alone.
    if (GetPrivateProfileIntW(L"settings", L"game_settings", 1, ini) != 0) {
        static const struct { const char* id; int v; const char* what; } kOpt[] = {
            {"FrameRate", 7, "frame rate unlocked"},
            {"VSync", 0, "V-Sync off"},
            {"FXAA", 0, "FXAA off"},
            {"UseDynamicOptimization", 1, "Dynamic Optimization off (1 = Off)"},
            {"MSAA", 0, "MSAA off"},   // (2026-11-14: costly at VR sizes, DLSS / FSR / TAA anti-alias already; FH4's exposure meter flipped with it on)
        };
        std::string changed;
        for (const auto& o : kOpt) {
            std::string tag = std::string("<option id=\"") + o.id + "\" ";
            int was = SetXmlValue(s, tag.c_str(), o.v);
            if (was < 0 || was == o.v) continue;
            char b[160];
            sprintf_s(b, "%s%s (%s %d -> %d)", changed.empty() ? "" : ", ", o.what, o.id, was, o.v);
            changed += b;
        }
        if (changed.empty()) Log("config: game video settings already as VR needs them (game_settings=0 leaves them alone)");
        else Log("config: game video settings set for VR: %s", changed.c_str());
    }
    if (s == orig) {
        Log("config: nothing to change");
        return;
    }
    f = _wfsopen(path, L"wb", _SH_DENYWR);
    if (!f) {
        Log("config: cannot write %ls", path);
        return;
    }
    fwrite(s.data(), 1, s.size(), f);
    fclose(f);
}

#include "ghcrash.inc"   // the crash logger

// vr=0 in gh3vr.ini (GrayHorizon Settings: "VR" unticked, e.g. for someone playing on the monitor): the game runs as
// it is. Nothing is hooked - no VR, no hotkeys, no status window. Two things only: a resolution the mod set for the
// headset (one the monitor has no mode for) goes back to the monitor's own, so the game opens at a normal size.
bool IsMonitorMode(int w, int h)
{
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++)
        if (int(dm.dmPelsWidth) == w && int(dm.dmPelsHeight) == h) return true;
    return false;
}

int GetXmlValue(const std::string& s, const char* tag)
{
    size_t t = s.find(tag);
    size_t v = t == std::string::npos ? t : s.find("value=\"", t);
    return v == std::string::npos ? -1 : atoi(s.c_str() + v + 7);
}

void VrOffStart(const wchar_t* ini)
{
    Log("VR is OFF (gh3vr.ini vr=0 / GrayHorizon Settings \"VR\"): the game runs as it is, on the monitor - nothing hooked");
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    wchar_t path[MAX_PATH];
    if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm) && GameConfigPath(ini, path)) {
        FILE* f = _wfsopen(path, L"rb", _SH_DENYNO);
        std::string s;
        if (f) {
            char chunk[65536];
            for (size_t got; (got = fread(chunk, 1, sizeof(chunk), f)) > 0;) s.append(chunk, got);
            fclose(f);
        }
        int w = GetXmlValue(s, "<ResolutionWidth "), h = GetXmlValue(s, "<ResolutionHeight ");
        int mw = int(dm.dmPelsWidth), mh = int(dm.dmPelsHeight);
        if (!f) {
            Log("config: %ls not found - resolution left to the game", path);
        } else if (w <= 0 || h <= 0 || IsMonitorMode(w, h)) {
            Log("config: resolution %dx%d is one of the monitor's - left as it is", w, h);
        } else {
            SetXmlValue(s, "<ResolutionWidth ", mw);
            SetXmlValue(s, "<ResolutionHeight ", mh);
            f = _wfsopen(path, L"wb", _SH_DENYWR);
            if (f) {
                fwrite(s.data(), 1, s.size(), f);
                fclose(f);
                Log("config: resolution %dx%d (the headset's) -> %dx%d, the monitor's", w, h, mw, mh);
            } else {
                Log("config: cannot write %ls", path);
            }
        }
    }
}


// ReShade in VR ([settings] reshade=1): loaded before the game makes its D3D12 device (ghreshade.inc)
#define GH_RESHADE_LOADER
#define GH_RESHADE_SANDBOX   // FH3: the app sandbox (copy in the game folder, effect listing from Settings)
#include "ghreshade.inc"

void StartCamHooks(HMODULE self)
{
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    XrSetModule(self);
    wchar_t path[MAX_PATH];
    XrDataFile(path, L"gh3vr.log");                     // FH3: the package's LocalState (XrDataDir)
    {
        // keep the last three sessions (gh3vr.prev1.log = the one before this): intermittent
        // problems were reported after a relaunch had already overwritten their log (as FH5 / FH6)
        wchar_t p1[MAX_PATH], p2[MAX_PATH], p3[MAX_PATH];
        wcscpy_s(p1, path), wcscpy_s(p2, path), wcscpy_s(p3, path);
        wcscpy_s(wcsrchr(p1, L'\\') + 1, 32, L"gh3vr.prev1.log");
        wcscpy_s(wcsrchr(p2, L'\\') + 1, 32, L"gh3vr.prev2.log");
        wcscpy_s(wcsrchr(p3, L'\\') + 1, 32, L"gh3vr.prev3.log");
        MoveFileExW(p2, p3, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(p1, p2, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(path, p1, MOVEFILE_REPLACE_EXISTING);
    }
    // binary, CRLF written by hand: a text-mode write goes through the C runtime's 5 KB stack buffer, too much for the
    // small stacks some game threads run on (GitHub issue #3)
    g_log = _wfsopen(path, L"wb", _SH_DENYNO);
    Log("GrayHorizon gh3vr proxy loaded, exe base %p", (void*)g_base);
    {   // translations (ghlang.h): [settings] language=, else Windows' display language
        wchar_t lini[MAX_PATH];
        XrSettingsPath(lini);
        std::string linfo;
        GhLangInit(lini, &linfo);
        if (!linfo.empty()) Log("%s", linfo.c_str());
    }
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        // FH3: the settings shipped beside the DLL go into the data folder (LocalState) on the first run - never over
        // one already there (as the Store builds' Documents folder does in ghdata.h)
        wchar_t shipped[MAX_PATH];
        XrModulePath(shipped, L"gh3vr.ini");
        if (GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(shipped) != INVALID_FILE_ATTRIBUTES)
            Log("config: first run - the shipped gh3vr.ini copied to %ls: %s", ini, CopyFileW(shipped, ini, TRUE) ? "OK" : "FAILED");
        GhCrashInstall(self, g_log, "gh3vr " FH3VR_VERSION, ini);
        g_logDetail = GetPrivateProfileIntW(L"settings", L"log_detail", 0, ini);
        Log("log: %s (log_detail=%d)", g_logDetail ? "every line" : "events; the main status every 30 s, the detail with log_detail=1 in the ini", g_logDetail);
        ghc::g_ghCrashExtra = [] { DxDredReport("crash"); };
        ghc::g_ghDeviceTest = DxRemoveDeviceTest;
        if (!GetPrivateProfileIntW(L"settings", L"vr", 1, ini)) {
            VrOffStart(ini);
            return;
        }
        GhReShadeLoad(ini);
    }
    ApplyConfigOverrides();
    CloseHandle(CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr));
}

// dxhook / xrhook: the frame being built is a 3D eye frame with the HUD layer in use (not paused, not flat view)
bool UiRedirectWanted()
{
    return g_xrEnabled && DxHudLayerLive() && g_frameEye.eye >= 0 && !g_flatView && !UiSceneFlat();
}

// --- particle size fix (11-19) ------------------------------------------------------------------
// Blue road flares, fireworks and other distant particles showed in one eye only. Each emitter has a
// "big enough on screen" test (exe 0x233e760: (half diagonal, 0, distance, 1) times the matrix at
// FXParticleManager+0x270, x/w * 1080 >= 20 px). The per-view render function (exe 0x233f3ab) copies
// the view's projection there, and the VR eye projections are off-centre (row 2 x/y ~ -0.077 / -0.067):
// x/w gains ~ +-0.08 = +-86 px, so distant emitters always pass in one eye and always fail in the other.
// Zeroing row 2 x/y of that copy (+0x290, +0x294) gives the test a centred projection. Data only (FH3
// checksums its code): from a private vtable copy on every effect group (slot 1 is called by the cull
// job per view, exe 0x234cbca) and from a 1 ms thread as a backstop.
namespace {
struct FxSzClass { uintptr_t orig; uintptr_t* copy; };
FxSzClass g_fxSzCls[24];
int g_fxSzN;
const int kFxSzSlots = 40;

inline void FxSizeFixProj()
{
    uintptr_t pm = g_fxPm;
    if (!pm) return;
    float* r2 = reinterpret_cast<float*>(pm + 0x290);
    if (r2[0] != 0.f) r2[0] = 0.f;
    if (r2[1] != 0.f) r2[1] = 0.f;
}

bool __fastcall Hook_FxGroupSlot1(uint8_t* g)
{
    uintptr_t* vt = *reinterpret_cast<uintptr_t**>(g);
    auto orig = reinterpret_cast<bool(__fastcall*)(uint8_t*)>(reinterpret_cast<uintptr_t*>(vt[-2])[1]);
    __try { FxSizeFixProj(); } __except (EXCEPTION_EXECUTE_HANDLER) {}
    return orig(g);
}

DWORD WINAPI FxSizeFixThread(void*)
{
    for (unsigned tick = 0;; tick++) {
        Sleep(1);
        uintptr_t pm = g_fxPm;
        if (!pm) continue;
        __try {
            FxSizeFixProj();
            if (tick % 8) continue;   // new effect groups: every ~8 ms
            uintptr_t ab = *reinterpret_cast<uintptr_t*>(pm + 0x90), ae = *reinterpret_cast<uintptr_t*>(pm + 0x98);
            size_t na = ae > ab ? (ae - ab) / 16 : 0;
            for (size_t i = 0; i < na && i < 4096; i++) {
                uint8_t* g = *reinterpret_cast<uint8_t**>(ab + i * 16);
                if (!g) continue;
                uintptr_t v = *reinterpret_cast<uintptr_t*>(g);
                int k = 0;
                bool ours = false;
                for (; k < g_fxSzN; k++) {
                    if (v == reinterpret_cast<uintptr_t>(g_fxSzCls[k].copy + 2)) { ours = true; break; }
                    if (v == g_fxSzCls[k].orig) break;
                }
                if (ours) continue;
                if (k == g_fxSzN) {
                    if (g_fxSzN >= 24) continue;
                    const uintptr_t* ov = reinterpret_cast<const uintptr_t*>(v);
                    uintptr_t* c = static_cast<uintptr_t*>(VirtualAlloc(nullptr, (kFxSzSlots + 2) * 8, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
                    if (!c) continue;
                    c[0] = v;          // the game's table (the hook calls through it)
                    c[1] = ov[-1];     // RTTI locator stays in front of the slots
                    for (int sl = 0; sl < kFxSzSlots; sl++) c[2 + sl] = ov[sl];
                    c[2 + 1] = reinterpret_cast<uintptr_t>(&Hook_FxGroupSlot1);
                    g_fxSzCls[k] = { v, c };
                    g_fxSzN++;
                    Log("particle size fix: effect group class %d hooked", k);
                }
                InterlockedCompareExchange64(reinterpret_cast<volatile LONG64*>(g), LONG64(reinterpret_cast<uintptr_t>(g_fxSzCls[k].copy + 2)), LONG64(v));
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
#pragma warning(suppress: 4702)
    return 0;
}
}  // namespace

void FxSizeFixStart()
{
    static LONG started;
    if (InterlockedExchange(&started, 1)) return;
    if (HANDLE h = CreateThread(nullptr, 0, FxSizeFixThread, nullptr, 0, nullptr)) CloseHandle(h);
}
