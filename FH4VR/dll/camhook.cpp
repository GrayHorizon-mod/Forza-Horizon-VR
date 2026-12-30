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
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xrshared.h"
#include "ghlang.h"   // translations: the headset menu and the toasts (2026-11-26)

void DxEnableDred();         // dxhook.cpp: [debug] dred=1, D3D12 breadcrumbs, before the game makes its device
void DxDredReport(const char* why);   // dxhook.cpp: GPU device lost: the reason, and what DRED saw, into the log
void DxRemoveDeviceTest();   // dxhook.cpp: crash_test=4
bool InstallDxHooks();       // dxhook.cpp: dummies + device / command-list hooks
bool InstallDxHooksLate();   // dxhook.cpp: Present / ResizeBuffers / ExecuteCommandLists
void DxSkyEarly();           // dxhook.cpp: the graphics PSO hook before the game's device (sky colour test)
bool DxDepthClamp();         // dxhook.cpp (ghdepthclamp.inc): graphics PSOs made without depth clip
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

// --- this build's map (see memory notes / findings doc) ---------------------------
constexpr DWORD kStableDelayMs = 3000;                     // a new car lock drives the camera after this (HookBody_SetView)
constexpr uintptr_t RVA_DEFERRED_VTABLE = 0x5B7D358;    // TRefCountedObjectThreadSafe<CPresentationCameraDeferred>
constexpr size_t SLOT_SET_IN_COCKPIT = 0xE8 / 8;
constexpr size_t SLOT_SET_VIEW = 0x168 / 8;
constexpr size_t SLOT_SET_REVDEPTH_PROJ = 0x188 / 8;
constexpr uintptr_t RVA_EXPECT_IN_COCKPIT = 0x3973290;
constexpr uintptr_t RVA_EXPECT_SET_VIEW = 0x397D980;
constexpr uintptr_t RVA_EXPECT_REVDEPTH = 0x397A550;
constexpr uintptr_t RVA_TEXT_END = 0x4BB9000;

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

constexpr size_t SLOT_SET_FOV = 0x080 / 8;
constexpr size_t SLOT_SET_POS_LO = 0x170 / 8;
constexpr size_t SLOT_SET_POS_HI = 0x178 / 8;
constexpr uintptr_t RVA_EXPECT_FOV = 0x3976010;
constexpr uintptr_t RVA_EXPECT_POS_LO = 0x3979440;
constexpr uintptr_t RVA_EXPECT_POS_HI = 0x39793B0;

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
bool g_chase3D;              // gh4vr.ini chase_view=3d (port of FH6, 2026-11-24)
float g_chaseFloor = 0.03f;  // gh4vr.ini chase_floor_margin: car box bottom above the measured road, chase view (m)
bool g_chaseApron = true;    // gh4vr.ini chase_shadow_apron: the warp moves the road round the car with it
volatile bool g_noWheelView;                // the driver view with no wheel or body (flat screen)
bool g_noWheel3D;                           // gh4vr.ini no_wheel_view=3d: that view stays in 3D
float g_eyeShift;                     // metres along camera right, decided per SetViewTransform
float g_right[3];                     // camera right axis in world, from the last view matrix
uint32_t g_afrFrame;
double g_rawHi[4];                    // last SetPositionHighPrecision payload, as 4 doubles
float g_frameRot[9];                  // the rotation this frame is rendered with (set with the view; other cars)
float g_rawLo[4];                     // last SetPositionLowPrecision payload
float g_lastView[16];                 // last main-camera view matrix (unmodified)
volatile float g_near = 0.1f, g_far = 50000.f;   // main camera z clip (SetZClip)
volatile float g_nearClip = 0.f;     // gh4vr.ini near_clip: default the game's own with depth_clamp, else 1 cm (HookBody_SetZClip)
volatile LONG g_nearSet;          // 5 s report

bool Active(void* self) { return self == g_mainCam && ((g_inCockpit && !g_noWheelView) || g_inChase); }

// Feedback tones. Windows' Beep() can stick to the audio device that was the default when
// the game started (switching soundbar -> earbuds lost them), so play a short generated sine
// through the waveform API instead, which follows the current default device. Synchronous,
// like Beep(); only ever called from the hotkey thread.
void Tone(DWORD freq, DWORD ms)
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

// Game paused (map, pause menu, photo mode...): the same flag RuleSystem::GamePaused reads
// (exe+0x2966250: byte [[[exe+0x7F85460]+0x98]+0x28]); telemetry output stops on it too.
// The map keeps SetCameraInCockpit(1), so without this it rendered stereo with head
// tracking instead of the flat screen the menus get. Found 2026-09-23.
constexpr uintptr_t RVA_PAUSE_GLOBAL = 0x7F85460;
constexpr size_t PAUSE_OBJ = 0x98, PAUSE_FLAG = 0x28;
// --- the game's UI scene ---------------------------------------------------------------------------
// FH4 keeps a crash-report annotation "UI_SCENE" in its static data, like FH5 / FH6: the key as a std::string
// (8 characters, 8 zero bytes, size 8, capacity 15), the value string 0x28 after it. The value names the UI scene
// on screen: "Hud" while driving, "PauseMenuTiled", "MapScene", "CarSelectCareerGarage", ... (read live
// 2026-10-08). 3D only in "Hud": the game leaves the cockpit camera on behind some menus.
uintptr_t g_uiSceneKey;        // address of the key's characters (0 = not found)
bool g_uiSceneOn = true;       // gh4vr.ini ui_scene

bool SceneRead(const void* p, void* out, size_t n)
{
    __try {
        memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int ScanUiSceneRegion(uintptr_t lo, uintptr_t hi, uintptr_t* found)
{
    static const uint8_t pat[32] = {'U', 'I', '_', 'S', 'C', 'E', 'N', 'E', 0, 0, 0, 0, 0, 0, 0, 0,
                                    8,   0,   0,   0,   0,   0,   0,   0,   15, 0, 0, 0, 0, 0, 0, 0};
    int n = 0;
    __try {
        for (uintptr_t a = lo; a + 0x48 <= hi; a += 8)
            if (*reinterpret_cast<const uint64_t*>(a) == 0x454E4543535F4955ull && !memcmp(reinterpret_cast<void*>(a), pat, 32)) {
                *found = a;
                n++;
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

void FindUiScene()
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uintptr_t end = g_base + nt->OptionalHeader.SizeOfImage;
    int n = 0;
    uintptr_t found = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = g_base; a < end && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)); a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
        DWORD pr = mbi.Protect & 0xFF;
        // (any readable page: the protected exe's data sections are not all plain read-write - with read-write /
        // write-copy only, nothing was found, 2026-10-08)
        if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) || pr == PAGE_NOACCESS || pr == 0) continue;
        uintptr_t lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress), hi = lo + mbi.RegionSize;
        n += ScanUiSceneRegion(lo, hi < end ? hi : end, &found);
    }
    g_uiSceneKey = n == 1 ? found : 0;
    static int tries;
    // (the game creates the annotation during its start-up: looked for again until it is there)
    if (g_uiSceneKey || tries++ == 0 || tries == 12)
        Log("UI scene annotation: %d match(es) -> %s%llx%s", n, g_uiSceneKey ? "exe+0x" : "none ", (unsigned long long)(g_uiSceneKey ? g_uiSceneKey - g_base : 0),
            g_uiSceneKey ? " (3D only in the driving scene 'Hud')" : " - the cockpit camera alone decides until it is found");
}

// The game's current UI scene as text. False if the annotation wasn't found or can't be read right now.
bool ReadUiScene(char* out, size_t cap)
{
    if (!g_uiSceneKey || cap < 2) return false;
    struct { uintptr_t data; uintptr_t pad; uint64_t size, capacity; } v;   // MSVC std::string
    if (!SceneRead(reinterpret_cast<void*>(g_uiSceneKey + 0x28), &v, sizeof(v))) return false;
    if (v.size == 0 || v.size >= cap || v.size > 63 || v.capacity < v.size) return false;
    const void* src = v.capacity > 15 ? reinterpret_cast<const void*>(v.data) : reinterpret_cast<const void*>(g_uiSceneKey + 0x28);
    if (!SceneRead(src, out, size_t(v.size))) return false;
    out[v.size] = 0;
    for (size_t i = 0; i < v.size; i++)
        if (out[i] < 32 || out[i] > 126) return false;   // caught mid-change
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
// UI scene 'CopterHud'; FH4's names are not seen yet, so anything with "Copter" or "Drone" in it counts.
// gh4vr.ini drone_view=flat keeps it on the flat screen.
bool g_drone3D = true;
bool DroneName(const char* n) { return n && (strstr(n, "Copter") || strstr(n, "Drone") || strstr(n, "copter") || strstr(n, "drone")); }
// Cinematic view (2026-12-06, GrayHorizon: the beauty spot fly-by): the game's CinematicGameCamera in the headset like the chase
// view, on the screens without a menu ('EmptyScene', 'EmptySceneWithContinue'). The camera moves and cuts by itself, so
// it is off by default: gh4vr.ini cinematic_view=3d turns it on. g_cineCam: that camera is the active one (ChaseCamActive).
bool g_cine3D;
bool g_hood3D;   // hood_view=3d: CCamHood / CCamBumper* as the chase view (2026-12-08)
volatile bool g_hoodCam;   // that camera is the active one (ChaseCamActive): the chase view's pose, the cockpit's motion
volatile int g_hoodKind;   // 1 hood, 2 bumper (no car in view)
volatile bool g_followCam;   // the active camera is a CCamFollow* (the chase view proper): the stable camera there too
volatile bool g_stableSnap;   // the camera changed: the stable camera takes its new place in the car at once
volatile bool g_cineCam;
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
    if (g_cine3D && g_cineCam && (!strcmp(sc, "EmptyScene") || !strcmp(sc, "EmptySceneWithContinue"))) return false;   // cinematic view: 3D (g_cine3D)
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
bool UiSceneMenu()
{
    if (!g_uiSceneOn) return false;
    char sc[64];
    return UiSceneIsMenu(sc, sizeof(sc));
}

// Always VR (2026-12-08, GrayHorizon: "could we practically keep the game in VR the entire time?" - "let's try it all"):
// - announce_view=3d: 'InGameAnnouncement' (the big message mid-drive, 4 s) stays 3D, its text in the HUD layer; the
//   HUD elements (map, speedo) are off meanwhile.
// - menu_view=3d: menus with the 3D world behind them (pause menu, festival, shops, garage, Forzavista, car reveals...)
//   stay 3D: the game's camera behind the menu with the head on top (as the chase view), the menu in the HUD layer.
//   Videos, the map (a 2D picture), loading / black / spinner screens and Splash stay on the flat screen, and so does
//   everything while a resolution change runs (g_prBusy: the game is resized only on the flat screen).
// UiSceneMenu still says "a menu is up" (resizes, learning mode, ...); UiSceneFlat says "it belongs on the flat screen".
bool g_menu3D, g_announce3D;
float g_menuScale = 1.f;   // menu_scale: a 3D menu screen's size, x the flat screen's (2026-12-08: its own screen)
volatile bool g_menuQuadNow;
bool g_menuFullRate = true;   // menu_full_rate (default 1): drone and 3D menus at full rate when half rate is on   // a menu (not an announcement) in 3D: on its own screen
volatile LONG g_uiMenu3DFit;
volatile bool g_uiCamNow;   // the active camera is a UICam* (ChaseCamActive)
volatile bool g_vistaNow;   // Forzavista (the main camera's hook): no other cars (SendOtherCars)
volatile bool g_menuIn3D;   // a menu / announcement is up and shown in 3D (UiSceneFlat, the last answer)
volatile bool g_resizeFlat;   // a resolution change is under way (PausedResizeThread): menus on the flat screen meanwhile
extern volatile LONG g_prBusy;
bool Scene3DOk(const char* sc)
{
    if (!strcmp(sc, "InGameAnnouncement")) return g_announce3D;
    if (!g_menu3D || g_prBusy) return false;
    // (the spinner screens stay 3D - GrayHorizon 2026-12-08: "for most of those I think we could stay in VR"; photo mode flat)
    return !(strstr(sc, "FMV") || strstr(sc, "Loading") || strstr(sc, "Black") || strstr(sc, "PhotoMode") ||
             strstr(sc, "Splash") || !strcmp(sc, "MapScene") || !strcmp(sc, "ReturnToGame") || !sc[0]);
    // ('ReturnToGame', the first screen after loading, flat - GrayHorizon 2026-12-17: "30fps with heavy flicker until you exit
    // the first menu": the game holds that screen at 30 fps itself - its thread sleeps 3/4 of the time - so in 3D each
    // eye was new 15 times a second)
}
bool UiSceneFlat()
{
    char sc[64] = {};
    bool menu = g_uiSceneOn && UiSceneIsMenu(sc, sizeof(sc));
    // (not during a resolution change, GrayHorizon 2026-12-10: the headset images are rebuilt - the pause on the flat screen)
    bool ok = menu && Scene3DOk(sc) && !g_resizeFlat;
    if (ok != g_menuIn3D) {
        static int n;
        if (n++ < 200) Log("always VR: '%s' %s", sc, ok ? "in 3D (menu_view / announce_view)" : "back to the flat screen rules");
    }
    g_menuIn3D = ok;
    // drone mode (GrayHorizon 2026-12-09: "make drone mode like the menu and forzavista"): its HUD ('CopterHud', not a menu -
    // UiSceneIsMenu) on the menu's own screen too, the HUD elements off
    bool drone = g_menu3D && g_drone3D && !menu && DroneName(sc);
    g_menuQuadNow = (ok && strcmp(sc, "InGameAnnouncement") != 0) || drone;
    // cinematic view (a user 2026-12-16: the map and speedo backgrounds - dark circles - stayed in the fly-by): the HUD
    // elements stay on, without their backgrounds (GrayHorizon 2026-12-28; 1.7.0 switched the elements off there)
    bool cine = g_cine3D && g_cineCam && (!strcmp(sc, "EmptyScene") || !strcmp(sc, "EmptySceneWithContinue"));
    XrSetScenePanelsOff(ok || drone);
    XrSetSceneNoBacking(cine);
    XrSetMenuQuad(g_menuQuadNow, g_menuScale);
    XrRequestFullPace(g_menuFullRate && g_menuQuadNow);   // drone / 3D menu: full rate (menu_full_rate)
    XrSetPerfMenu(g_menuQuadNow);   // learning mode / perf: not driving
    return menu && !ok;
}

// A video is playing: FH4's video scenes have "FMV" in their names ("FMVLoading", "InitialDriveSeasonTransitionFMV").
// (xrhook's flat screen asks: UiSceneVideo, outside the namespace)
bool UiSceneVideoNow()
{
    char sc[64];
    return g_uiSceneOn && ReadUiScene(sc, sizeof(sc)) && strstr(sc, "FMV") != nullptr;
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
constexpr size_t SLOT_SET_ASPECT = 0x098 / 8;
constexpr uintptr_t RVA_EXPECT_ASPECT = 0x39729E0;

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
constexpr uintptr_t RVA_MULTICAM_VTABLE = 0x5306AA0;     // Camera::ForzaMultiCam
constexpr uintptr_t RVA_MULTICAM_VTABLE2 = 0x5306DF8;    // its second base, at +0x250
constexpr size_t MC_FWD = 0x310, MC_UP = 0x320, MC_VIEW = 0x330, MC_FOV = 0x370;
constexpr size_t MC_SLOT_GET_VIEW = 0x60 / 8, MC_SLOT_GET_FOV = 0x98 / 8;
constexpr uintptr_t RVA_EXPECT_MC_GET_VIEW = 0x3150680, RVA_EXPECT_MC_GET_FOV = 0x3150390;
constexpr float kCullFovPad = 1.10f;                      // tan margin on the headset FOV (1.05 still
                                                          // dropped objects at the top edge, 2026-10-01)
uintptr_t* volatile g_multiCam;
volatile bool g_cullFov = true, g_cullView = true;        // F9 / F10
volatile bool g_cullFovScene = true;                       // TEST: cull_fov 3 / 2 split (the scene camera block)
volatile LONG g_cullWrites, g_fovGets, g_fovOverrides;
volatile float g_wideFov;                                  // radians; 0 = not in VR cockpit
constexpr float kCullMarginRad = 3.f * 0.01745329f;        // 3 deg more, past the pad above (see WidenCullCamera)
volatile float g_sceneTanV;                                // the eye picture's own vertical half-FOV (tan), for the scene camera block
volatile float g_sceneFovOut, g_sceneAspectOut;            // what the block last carried (report)
std::vector<uintptr_t> g_mcVtcopy;                         // [COL][slot0]...
uintptr_t* g_mcNewvt;

using GetFovFn = float(__fastcall*)(void* self);
GetFovFn o_McGetFov;

// TEST 2026-11-06 (FH4 water reflections differ per eye): who asks for the wide FOV. Callers (exe RVAs) of the FOV getter
// (kind 0) and of the scene camera block (kind 1), counted per 5 s; gh4vr.ini cull_skip=<hex RVA>,... gives the listed
// callers the game's own FOV while everything else keeps the wide one.
// key = rva << 8 | view type (the caller's rsi, low byte; 0xFF = not small): 305da02's function keeps the view type in
// rsi, so the main view and the water reflection come through the same call site (disassembly 2026-11-06)
struct CullCaller { volatile LONG64 rva; volatile LONG n; volatile LONG overridden; };
CullCaller g_cullCallers[2][40];
volatile LONG64 g_cullSkip[16];      // rva << 8 | type, or rva << 8 | 0xFFF... (any type): see CullIniTick
volatile LONG g_cullSkipN;
volatile LONG g_cullSkipMode;
// Water reflections (2026-11-07): the planar reflection's camera component asks the gameplay camera for its FOV from here
// (exe+0x315435f, FH4 Steam 1.478.564.0) and builds the reflection view from it. Given the wide cull FOV, the reflection
// sat in a different place in each eye; given the game's own FOV it was nearly right but cut off at the lens edges. The
// eye's own vertical FOV is right in both eyes and covers the view (GrayHorizon: "mode 1 is it"). gh4vr.ini water_fix=0: off.
constexpr uintptr_t RVA_REFLECT_FOV_CALL = 0x315435F;
volatile bool g_waterFix = true;
volatile float g_reflFovDeg;    // the vertical FOV last handed to the reflection (degrees; its scene block is told by it)
volatile LONG g_reflWidened;    // 5 s report: reflection scene blocks given the eye's width
volatile LONG g_waterFixed;   // 5 s report        // what a skipped caller gets: 0 the game's FOV, 1 the eye's vertical FOV, 2 its horizontal
inline LONG64 CullKey(uintptr_t rva, uintptr_t rsi) { return LONG64(rva) << 8 | LONG64(rsi < 0xFF ? rsi : 0xFF); }
bool CullSkipped(uintptr_t rva, uintptr_t rsi = ~uintptr_t(0))
{
    LONG n = g_cullSkipN;
    LONG64 k = CullKey(rva, rsi);
    for (LONG i = 0; i < n && i < 16; i++) {
        LONG64 sk = g_cullSkip[i];
        if (sk < 0 ? (sk & 0x7FFFFFFFFFFFFF00LL) == (k & 0x7FFFFFFFFFFFFF00LL) : sk == k) return true;
    }
    return false;
}
CullCaller* CullNote(int kind, uintptr_t rva, uintptr_t rsi = 0xFF)
{
    LONG64 key = CullKey(rva, rsi);
    for (auto& c : g_cullCallers[kind]) {
        if (c.rva == key) return &c;
        if (!c.rva && !InterlockedCompareExchange64(&c.rva, key, 0)) return &c;
        if (c.rva == key) return &c;
    }
    return nullptr;
}

__declspec(noinline) float __fastcall HookBody_McGetFov(void* self, uintptr_t caller, uintptr_t rsi)
{
    float fov = o_McGetFov(self);
    InterlockedIncrement(&g_fovGets);
    if (fov > 0.2f && fov < 3.f) g_gameFovDeg = fov * 57.29578f;   // the game's own FOV for this view (detail_fov=auto)
    float w = g_wideFov;
    uintptr_t rva = caller - g_base;
    CullCaller* cc = CullNote(0, rva, rsi);
    if (cc) InterlockedIncrement(&cc->n);
    if (g_waterFix && rva == RVA_REFLECT_FOV_CALL && w > 0.f) {
        EyeRender e = g_frameEye;
        float t = fmaxf(e.tanU, e.tanD);
        if (e.eye >= 0 && t > 0.05f && t < 20.f) {
            InterlockedIncrement(&g_waterFixed);
            g_reflFovDeg = 2.f * atanf(t) * 57.29578f;
            return 2.f * atanf(t);
        }
    }
    if (g_cullFov && w > 0.f && CullSkipped(rva, rsi)) {
        LONG m = g_cullSkipMode;
        EyeRender e = g_frameEye;
        if (m && e.eye >= 0) {
            float t = m == 1 ? fmaxf(e.tanU, e.tanD) : fmaxf(e.tanL, e.tanR);
            if (t > 0.05f && t < 20.f) return 2.f * atanf(t);
        }
        return fov;
    }
    if (g_cullFov && w > fov) {
        InterlockedIncrement(&g_fovOverrides);
        if (cc) InterlockedIncrement(&cc->overridden);
        return w;
    }
    return fov;
}

// entered from the thunk below: rdx = the caller's rsi, r8 = the return address into the game
float __fastcall Hook_McGetFovR(void* self, uintptr_t rsi, uintptr_t caller)
{
    static GhStackSlot slot = {"McGetFov", kGhStackNeed};
    if (GhStackLow(slot)) return o_McGetFov(self);
    return HookBody_McGetFov(self, caller, rsi);
}
float __fastcall Hook_McGetFov(void* self)   // (no thunk: no view type)
{
    uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    static GhStackSlot slot = {"McGetFov", kGhStackNeed};
    if (GhStackLow(slot)) return o_McGetFov(self);
    return HookBody_McGetFov(self, caller, ~uintptr_t(0));
}
// mov rdx, rsi / mov r8, [rsp] / mov rax, Hook_McGetFovR / jmp rax - the game's rsi is untouched at the vtable call
void* MakeGetFovThunk()
{
    auto* t = static_cast<uint8_t*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return nullptr;
    const uint8_t pre[] = {0x48, 0x89, 0xF2, 0x4C, 0x8B, 0x04, 0x24, 0x48, 0xB8};
    memcpy(t, pre, sizeof(pre));
    uintptr_t target = reinterpret_cast<uintptr_t>(&Hook_McGetFovR);
    memcpy(t + sizeof(pre), &target, 8);
    t[sizeof(pre) + 8] = 0xFF, t[sizeof(pre) + 9] = 0xE0;
    FlushInstructionCache(GetCurrentProcess(), t, 64);
    return t;
}

bool BuildMultiCamVtable();   // defined after InText

// --- the view's scene camera block ----------------------------------------------------------------
// SplitView (vtable exe+0x52f88f0) slot 0x78 fills the block the world code works with: view matrix, FOV (degrees,
// +0x78), aspect (+0x7c), near, far. That one vertical FOV drives the cull frustum AND the distances far scenery
// comes in at. It arrives as the gameplay camera's stored FOV, i.e. our wide cull FOV - 142 deg in canted mode,
// because the block's aspect (the settings resolution's) is too narrow for the eye pictures sideways. Far
// buildings then came in several times later than on the flat screen (2026-10-08). The block gets the vertical
// FOV the eye picture needs and its width through the aspect instead.
constexpr uintptr_t RVA_SPLITVIEW_VTABLE = 0x52F88F0, RVA_EXPECT_SV_SCENECAM = 0x316F580;
constexpr size_t SV_SLOT_SCENECAM = 0x78 / 8;
using ViewSceneCamFn = void*(__fastcall*)(void* self, void* out, float fov);
ViewSceneCamFn o_ViewSceneCam;
std::vector<uintptr_t> g_svVtcopy;
uintptr_t* g_svNewvt;
// As for the UIRenderer (GitHub #7): the object the scan finds is a copy on a thread stack, rebuilt all the time, so the
// per-object swap never ran the hook ("scene camera: 0.0 deg" in every log, 2026-10-30) and far scenery stayed late. The
// hook goes into the game's own vtable; the per-object swap is left for when that cannot be written.
volatile bool g_svPatched;

__declspec(noinline) void* __fastcall HookBody_ViewSceneCam(void* self, void* out, float fov, uintptr_t caller)
{
    void* r = o_ViewSceneCam(self, out, fov);
    float w = g_wideFov;
    float* f = reinterpret_cast<float*>(static_cast<uint8_t*>(out) + 0x78);   // FOV (degrees), aspect, near, far
    uintptr_t rva = caller - g_base;
    CullCaller* cc = CullNote(1, rva, 0xFF);
    if (cc) InterlockedIncrement(&cc->n);
    // (every view comes here now: only the one carrying our wide cull FOV, not mirrors or cube maps)
    if (w > 0.f && g_cullFovScene && f[0] > 0.9f * w * 57.29578f && !CullSkipped(rva)) {
        if (cc) InterlockedIncrement(&cc->overridden);
        float tanWide = tanf(0.5f * w), tanV = g_sceneTanV * kCullFovPad;
        if (tanV > 0.2f && tanV < tanWide && f[1] > 0.2f) {
            f[1] *= tanWide / tanV;
            f[0] = 2.f * atanf(tanV) * 57.29578f;
        }
        g_sceneFovOut = f[0];
        g_sceneAspectOut = f[1];
    } else if (g_waterFix && g_reflFovDeg > 1.f && fabsf(f[0] - g_reflFovDeg) < 0.5f && f[1] > 0.2f) {
        // Water reflections at the sides (GrayHorizon 2026-12-09, a beauty spot over water: cut off at the left / right edges):
        // the reflection's view has the eye's vertical FOV (water_fix) but the settings' aspect, narrower than an eye's
        // outer side in canted mode (67 deg against ~59). Its width is opened to the eye's widest side (+5%).
        EyeRender e = g_frameEye;
        float tv = tanf(0.5f * f[0] * 0.01745329f), th = fmaxf(e.tanL, e.tanR) * 1.05f;
        if (e.eye >= 0 && tv > 0.05f && th / tv > f[1]) {
            f[1] = th / tv;
            InterlockedIncrement(&g_reflWidened);
        }
    }
    return r;
}

void* __fastcall Hook_ViewSceneCam(void* self, void* out, float fov)
{
    uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    static GhStackSlot slot = {"ViewSceneCam", kGhStackNeed};
    if (GhStackLow(slot)) return o_ViewSceneCam(self, out, fov);
    return HookBody_ViewSceneCam(self, out, fov, caller);
}

bool BuildSplitViewVtable();   // defined after InText

bool MultiCamAlive(uintptr_t* mc)
{
    __try {
        float fov = *reinterpret_cast<float*>(reinterpret_cast<uint8_t*>(mc) + MC_FOV);
        return (mc[0] == g_base + RVA_MULTICAM_VTABLE || (g_mcNewvt && mc[0] == uintptr_t(g_mcNewvt)))
               && mc[0x250 / 8] == g_base + RVA_MULTICAM_VTABLE2 && fov > 0.2f && fov < 3.0f;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// TEST 2026-11-06 (water reflections differ per eye in FH4): gh4vr.ini cull_fov / cull_view, re-read every 5 s, default 1.
// The old F9 / F10 toggles for these lost their keys long ago.
void CullIniTick()
{
    static ULONGLONG last;
    ULONGLONG now = GetTickCount64();
    if (now - last < 5000) return;
    last = now;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    // cull_fov: 1 both, 0 neither, 2 the FOV getter only, 3 the scene camera block only
    int c = int(GetPrivateProfileIntW(L"settings", L"cull_fov", 1, ini));
    bool f = c == 1 || c == 2, fs = c == 1 || c == 3, v = GetPrivateProfileIntW(L"settings", L"cull_view", 1, ini) != 0;
    if (f != g_cullFov || fs != g_cullFovScene)
        Log("cull camera: cull_fov=%d - FOV getter %s, scene camera block %s", c, f ? "wide" : "the game's", fs ? "wide" : "the game's");
    if (v != g_cullView) Log("cull camera: follows head %s (cull_view)", v ? "on" : "OFF - the game's own view");
    g_cullFov = f, g_cullFovScene = fs, g_cullView = v;
    {
        wchar_t nb[32];
        GetPrivateProfileStringW(L"settings", L"near_clip", DxDepthClamp() ? L"0" : L"0.01", nb, 32, ini);   /* depth_clamp: the game's own */   // 1 cm: GrayHorizon, 2026-11-07
        float nc = float(_wtof(nb));
        if (nc < 0.f || nc > 1.f) nc = 0.f;
        if (fabsf(nc - g_nearClip) > 1e-4f)
            Log("near plane: %s (near_clip)", nc > 0.005f ? "set from the ini" : "the game's own");
        if (nc > 0.005f && fabsf(nc - g_nearClip) > 1e-4f) Log("near plane: %.3f m in VR", nc);
        g_nearClip = nc;
    }
    bool wf = GetPrivateProfileIntW(L"settings", L"water_fix", 1, ini) != 0;
    if (wf != g_waterFix) Log("water reflections: %s (water_fix)", wf ? "the eye's own FOV" : "OFF - the cull camera's FOV");
    g_waterFix = wf;
    LONG sm = LONG(GetPrivateProfileIntW(L"settings", L"cull_skip_mode", 0, ini));
    if (sm != g_cullSkipMode) Log("cull camera: skipped callers get %s (cull_skip_mode=%ld)", sm == 1 ? "the eye's vertical FOV" : sm == 2 ? "the eye's horizontal FOV" : "the game's FOV", sm);
    g_cullSkipMode = sm;
    wchar_t sk[512];
    GetPrivateProfileStringW(L"settings", L"cull_skip", L"", sk, 512, ini);
    static wchar_t lastSk[512];
    if (wcscmp(sk, lastSk)) {
        wcscpy_s(lastSk, sk);
        LONG n = 0;
        for (wchar_t* p = sk; *p && n < 16;) {   // "rva" (every view type) or "rva:type", hex
            wchar_t* e = nullptr;
            unsigned long long v2 = wcstoull(p, &e, 16);
            if (e == p) { p++; continue; }
            p = e;
            if (*p == L':') {
                unsigned long long ty = wcstoull(p + 1, &e, 16);
                p = e;
                if (v2) g_cullSkip[n++] = CullKey(uintptr_t(v2), uintptr_t(ty));
            } else if (v2) {
                g_cullSkip[n++] = LONG64(v2) << 8 | LONG64(0x8000000000000000ULL);   // any type
            }
        }
        g_cullSkipN = n;
        Log("cull camera: cull_skip = %ld caller(s) get the game's own FOV ('%ls')", n, sk);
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
    if (!mc || !g_cullView || !MultiCamAlive(mc)) return;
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
constexpr uintptr_t RVA_CARPRES_VT1 = 0x5B7CD58, RVA_CARPRES_VT2 = 0x5B7CD68;
constexpr size_t CAR_XFORM = 0x30;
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
int g_stableDebugPick;                      // gh4vr.ini stable_debug_pick=1 (testing): lock the farthest car first, and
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

// far (the chase view, 2026-12-09): the camera metres behind the car - the car comes from ChaseCarTrack, no 3 m / drift
// checks, and its place in the car snaps only past 3 m (the chase camera's own lag moves it more than the cockpit's 0.5 m)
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

    // Chase view (farCam, GrayHorizon 2026-12-09: "slow down the yaw rate a little ... maybe just use the game's yaw value"): the
    // game's chase camera swings round the car with a lag in turns. Its yaw relative to the car (its forward in car space)
    // turns the pinned place and axes round the car's up axis - the game's swing, without its bumps, pitch or roll.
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
        Log("camera view: %s %p - %s", cls, (void*)p,
            !driver ? "not the cockpit camera: flat screen"
            : noWheel ? "the driver view without the wheel: flat screen (no_wheel_view=3d keeps it in 3D)"
                      : "cockpit: 3D");
    }
    g_noWheelView = noWheel;
}

// Chase view (chase_view=3d, port of FH6 2026-11-24): the active gameplay camera (multicam+0x2d8) is a CCamFollow*
// (CCamFollowLow / CCamFollowHigh) while the game is not in the cockpit. Read every main-camera frame.
bool ChaseCamActive()
{
    if ((!g_chase3D && !g_drone3D && !g_cine3D && !g_hood3D && !g_menu3D && !g_announce3D) || g_inCockpit) return g_uiCamNow = false, g_cineCam = false;
    uintptr_t* mc = g_multiCam;
    if (!mc || !MultiCamAlive(mc)) return g_uiCamNow = false, g_cineCam = false;
    uintptr_t p = 0;
    if (!SceneRead(reinterpret_cast<uint8_t*>(mc) + 0x2D8, &p, 8) || p < 0x10000) return g_uiCamNow = false, g_cineCam = false;
    static uintptr_t lastP;
    static bool lastChase, lastCine, lastHood, lastUi;
    if (p != lastP) {
        char cls[48];
        CamClassName(p, cls, sizeof cls);
        lastP = p;
        bool drone = g_drone3D && DroneName(cls);
        lastCine = g_cine3D && CineName(cls);
        bool hood = g_hood3D && (!strcmp(cls, "CCamHood") || !strncmp(cls, "CCamBumper", 10));   // hood_view=3d
        lastHood = hood;
        lastUi = !strncmp(cls, "UICam", 5);   // UICamFree: Forzavista (also with a menu over it)
        g_hoodKind = !hood ? 0 : !strncmp(cls, "CCamBumper", 10) ? 2 : 1;
        g_followCam = !strncmp(cls, "CCamFollow", 10);
        g_stableSnap = true;
        lastChase = drone || lastCine || hood || (g_chase3D && strncmp(cls, "CCamFollow", 10) == 0);
        if (lastChase) Log("camera view: %s %p - %s: 3D (the game's own camera)", cls, (void*)p,
                           drone ? "drone" : lastCine ? "cinematic view (cinematic_view=3d; screens without a menu)"
                           : hood ? "hood / bumper view (hood_view=3d)" : "chase view");
    }
    g_uiCamNow = lastUi;
    g_cineCam = lastCine;
    g_hoodCam = lastHood;
    if (!lastChase && (g_menu3D || g_announce3D) && g_uiSceneOn) {   // always VR: any camera behind a 3D menu
        char sc[64];
        if (UiSceneIsMenu(sc, sizeof(sc)) && Scene3DOk(sc)) return true;
    }
    return lastChase;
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

// --- the car's media name: the car id (2026-10-29) ------------------------------------------------------------
// The car's media name ("aud_rs4_06") is in the path of its ground shadow texture: car -> its CarPresentation ->
// DropShadow11 -> TextureResource11 -> "game:\media\cars\aud_rs4_06\textures\ao\ground_ao.swatchbin". Found in FH3
// (offsets 0x18 / 0x3b8 / 0x70 / 0xd0 there) by dumping the player car and everything around it: the only route that
// named the right car every time - other cars' media paths lie around it too (traffic, parked cars). FH4 is the same
// engine generation but its objects may be laid out differently, so the offsets are looked for by class name once and
// then kept (the log says which).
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

// the media name out of a ground shadow texture's path, lower case
bool MediaNameFromPath(uintptr_t s, char* out, size_t cap)
{
    char path[128] = {};
    if (s < 0x10000 || !SceneRead(reinterpret_cast<void*>(s), path, sizeof path - 1)) return false;
    for (char& c : path) c = char(tolower(c));
    const char* a = strstr(path, "\\cars\\");
    if (!a || !strstr(path, "ground_ao")) return false;
    a += 6;
    size_t n = 0;
    while (n + 1 < cap && (isalnum(uint8_t(a[n])) || a[n] == '_')) out[n] = a[n], n++;
    out[n] = 0;
    return n >= 4 && a[n] == '\\';
}

// (the classes are cut at 63 characters: the first reads ".?AV?$TRefCountedObjectThreadSafeWithDeletionInfo@VCarPresentat")
const char* const kCarNameCls[3] = {"@VCarPresentat", "DropShadow11", "TextureResource11"};
const uint32_t kCarNameSpan[4] = {0x400, 0x800, 0x200, 0x200};   // how far into each object the search looks
uint32_t g_carNameOff[4];   // the route, once found
bool g_carNameRoute;

// depth 0..2: an object of kCarNameCls[depth] is looked for in obj; depth 3: the path
bool CarNameSearch(uintptr_t obj, int depth, uint32_t* off, char* out, size_t cap)
{
    for (uint32_t o = 0; o < kCarNameSpan[depth]; o += 8) {
        uintptr_t p = 0;
        if (!SceneRead(reinterpret_cast<void*>(obj + o), &p, 8) || p < 0x10000 || (p & 7)) continue;
        off[depth] = o;
        if (depth == 3) {
            if (MediaNameFromPath(p, out, cap)) return true;
            continue;
        }
        char cls[64];
        ObjClassName(p, cls, sizeof cls);
        if (strstr(cls, kCarNameCls[depth]) && CarNameSearch(p, depth + 1, off, out, cap)) return true;
    }
    return false;
}

bool CarMediaName(uintptr_t car, char* out, size_t cap)
{
    if (g_carNameRoute) {
        uintptr_t p = car;
        bool ok = true;
        for (int d = 0; d < 3 && ok; d++) {
            char cls[64];
            ok = SceneRead(reinterpret_cast<void*>(p + g_carNameOff[d]), &p, 8) && p >= 0x10000;
            if (ok) ObjClassName(p, cls, sizeof cls);
            ok = ok && strstr(cls, kCarNameCls[d]);
        }
        uintptr_t s = 0;
        if (ok && SceneRead(reinterpret_cast<void*>(p + g_carNameOff[3]), &s, 8) && MediaNameFromPath(s, out, cap)) return true;
    }
    uint32_t off[4];
    if (!CarNameSearch(car, 0, off, out, cap)) return false;
    if (!g_carNameRoute || memcmp(off, g_carNameOff, sizeof off)) {
        memcpy(g_carNameOff, off, sizeof off);
        g_carNameRoute = true;
        Log("car: media name found at car +0x%x > +0x%x > +0x%x > +0x%x", off[0], off[1], off[2], off[3]);
    }
    return true;
}

// Game thread: the player car's name, looked for again every second until found (the car may still be loading)
const char* PlayerCarName()
{
    static uintptr_t* car;
    static char name[48];
    static ULONGLONG nextMs;
    static int misses;
    ULONGLONG now = GetTickCount64();
    if (g_playerCar != car) car = g_playerCar, name[0] = 0, nextMs = 0, misses = 0;
    if (car && !name[0] && now >= nextMs) {
        nextMs = now + 1000;
        if (CarMediaName(reinterpret_cast<uintptr_t>(car), name, sizeof name))
            Log("car: %s (media name - this car's seat and HUD layout are kept under it)", name);
        else if (++misses == 10)
            Log("car: no media name found for this car - the seat position tells it apart");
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
        g_dxCineFull = chase && g_cineCam;   // the cinematic camera in 3D: the upscaler takes the finished frame (no letterbox)
        g_inChase = chase;
        static uintptr_t* lastCar;   // dxhook measures the player vehicle and the road round it in the chase view
        // hood / bumper (GrayHorizon 2026-12-09: white spots all over the road and plants, frame generation off too): the chase
        // view's motion model - the car box and the road apron round it moving with the car, the rest with the world - is
        // for a camera behind the car. On the hood the camera is fixed to the car, as in the cockpit: dxhook gets the cockpit
        // model (no car box / apron), the pose stays the game's own (g_inChase).
        // Forzavista (GrayHorizon 2026-12-09: "needs all depth smoothing, etc. disabled"): the car parked, the camera moving round
        // and into it - nothing of the chase view's car handling fits (the car's measured box, the road apron, the car box
        // in DLSS / FSR / TAA / the warp): plain world motion, the game's exposure (DxSetOutsideCam 3)
        char vsc[64] = {};
        bool vista = g_uiSceneOn && UiSceneIsMenu(vsc, sizeof(vsc)) && strstr(vsc, "Autovista");
        g_vistaNow = vista || g_uiCamNow;   // (a menu over Forzavista: another scene, the same camera - GrayHorizon 2026-12-10)
        {
            static bool lastVista;
            if (vista != lastVista) Log("forzavista: %s", vista ? "plain world motion (no car box, apron or car measuring)" : "off");
            lastVista = vista;
        }
        DxSetChase(chase && !g_hoodCam && !vista, g_playerCar != lastCar, g_chaseFloor, g_chaseApron);
        // hood_car_box (re-read every 5 s, 2026-12-09 A/B: white dots flashing in the trees on the hood cam only, warp off
        // too; the bumper, without the car box, is clean): 0 = the hood as the bumper (everything moves with the world)
        static ULONGLONG hbAt;
        static int hbBox = 1;
        if (!hbAt || GetTickCount64() - hbAt >= 5000) {
            hbAt = GetTickCount64();
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            int v = GetPrivateProfileIntW(L"settings", L"hood_car_box", 1, ini) != 0;
            static bool said;
            if (v != hbBox || !said) said = true, Log("hood view: car box %s (hood_car_box)", v ? "on" : "OFF - as the bumper");
            hbBox = v;
        }
        int ok = chase && g_hoodCam ? g_hoodKind : 0;
        if (ok == 1 && !hbBox) ok = 2;
        if (chase && vista) ok = 3;
        DxSetOutsideCam(ok);   // ... the game's own exposure; the bumper: no car box
        lastCar = g_playerCar;
    }
    if (self == g_mainCam && g_xrEnabled)
        // (menu_view=3d: paused is no reason for the flat screen by itself - UiSceneFlat says which screens are. The short
        // 'EmptyScene' on the way into and out of the pause menu, paused and not a menu, gave ~1 s of flat screen each
        // time - GrayHorizon 2026-12-09, 87 + 69 mono frames)
        g_frameEye = XrBeginGameFrame(Active(self) && XrStereoReady() && !g_flatView && !UiSceneFlat() && (!GamePaused() || g_menu3D));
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
        // Hood view (GrayHorizon 2026-12-09: the hood jumped, with the bump smoothing and before it - the game's hood camera rides
        // a spring of its own on the car body): the cockpit's stable camera, the eye pinned to the car at its filtered
        // place in it. The hood stays still in view; bumps come through the body as in the cockpit. (The bumper, no car
        // in view, keeps the game's pose with its height smoothed - HoodSmoothY.)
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
                // the stable camera in the chase view too (GrayHorizon 2026-12-09, after the hood's: "can we apply that to the
                // chase and bumper cams too?"): the camera pinned behind the car at its filtered place relative to it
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
    // Forzavista (GrayHorizon 2026-12-10): a parked car in a showroom - the warp / TAA / DLSS moved 600 - 970 "other car" regions
    // per 5 s there by their own motion; none: the whole picture as world
    // ... and any 3D menu with no driving camera behind it (ForzaEventsShop with the cinematic camera, GrayHorizon 2026-12-10:
    // tearing there too); a menu / announcement over the cockpit, chase or hood view keeps them
    bool showroom = g_vistaNow || (g_menuIn3D && !g_inCockpit && !g_followCam && !g_hoodCam);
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
// Hood / bumper view, bumps (GrayHorizon 2026-12-09: "keep an average height of the last 1/10 a second or so"): the game's
// camera there is fixed to the car body, every bump moved the whole view. The camera's height (world y) goes to a line
// fitted through its heights over the last 0.1 s, taken at this moment - bumps flatten, a steady climb or drop is
// followed without lag (a plain average sat up to ~15 cm low on a fast climb: into the hood). At most 6 cm off the
// game's height; restarted after a gap or a jump. Returns the offset to add (0 outside those views).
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
        Log("hood view: bump smoothing - height held up to %.1f cm off the game's over %ld frames (5s)", maxDy * 100.0, frames);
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
    // bumper: the bumps smoothed (HoodSmoothY) - in the base too, for the warp. Only while the stable camera has no lock
    // (2026-12-09: the bumper has the stable camera now, as the hood)
    if (head && g_inChase && g_hoodCam && g_hoodKind == 2 && !g_lockValid) {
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
constexpr size_t SLOT_INIT_PERSP = 0x68 / 8, SLOT_SET_PROJ_T = 0x180 / 8, SLOT_SET_ZCLIP = 0x1C8 / 8;
constexpr uintptr_t RVA_EXPECT_INIT_PERSP = 0x394F370, RVA_EXPECT_SET_PROJ_T = 0x3979D00,
                    RVA_EXPECT_SET_ZCLIP = 0x397E250;
using InitCamFn = void(__fastcall*)(void* self, int arg);
using SetZClipFn = void(__fastcall*)(void* self, float n, float f);
InitCamFn o_InitPersp;
SetMatrixFn o_SetProjT;
SetZClipFn o_SetZClip;
volatile LONG g_obliqueFrames;

// near_clip (gh4vr.ini, metres, re-read every 5 s): the main camera's near plane in VR. The game's 0.20 m sliced the car
// body off when the head came close to a pillar or the door; 0.01 m (default) shows no flicker anywhere (GrayHorizon, 2026-11-07). Set here, where the game sets it, so
// everything that reads depth (fog, AO, the upscaler's motion vectors) agrees. 0 = the game's own.
__declspec(noinline) void __fastcall HookBody_SetZClip(void* self, float n, float f)
{
    if (self == g_mainCam && g_xrEnabled && g_frameEye.eye >= 0) {
        float nc = g_nearClip;
        if (nc > 0.005f && nc < n) {
            n = nc;
            InterlockedIncrement(&g_nearSet);
        }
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
constexpr uintptr_t RVA_FXPM_VTABLE = 0x5B5FE38;
constexpr size_t FXPM_VIEW = 0x910, FXPM_PREV_VIEW = 0xA10;
uintptr_t volatile g_fxPm;                 // the game's FXParticleManager (found by the object scan)
volatile LONG g_snowFix = 1;               // gh4vr.ini snow_fix
volatile LONG g_snowBusy, g_snowWrites, g_snowCuts, g_snowFrames;

constexpr size_t FXPM_PREV_MAP_HEAD = 0xA3280;   // std list head of the per-view map: node = next, prev, id (+0x10), view (+0x20)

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
            uintptr_t head = *reinterpret_cast<uintptr_t*>(pm + FXPM_PREV_MAP_HEAD);
            int guard = 0;
            for (uintptr_t n = head ? *reinterpret_cast<uintptr_t*>(head) : 0; n && n != head && guard < 16; n = *reinterpret_cast<uintptr_t*>(n), guard++) {
                float* v = reinterpret_cast<float*>(n + 0x20);
                unsigned key = *reinterpret_cast<unsigned*>(n + 0x10);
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
constexpr uintptr_t RVA_UIRENDERER_VTABLE = 0x5C7ED70;
constexpr size_t UI_SLOT_SET_PERSP = 0x60 / 8;
constexpr uintptr_t RVA_EXPECT_UI_SET_PERSP = 0x3E0A390;
using UiSetPerspFn = void(__fastcall*)(void* self, float a, float b, float c, float d);
UiSetPerspFn o_UiSetPersp;
std::vector<uintptr_t> g_uiVtcopy;
uintptr_t* g_uiNewvt;
uintptr_t* volatile g_uiRenderer;
// gh4vr.ini hud_vtable_patch (default 1): the hook goes into the game's own UIRenderer vtable, so every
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
// gh4vr.ini hud_shift. Old note: shift 1.12 was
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
// gh4vr.ini menu_fit (default 0 since the same day). 2026-12-04: the wide flat-screen camera (flat_fov_fit) alone made the
// wheelspins, super wheelspin and post-race screens whole - GrayHorizon: menu_fit is not needed at all.
constexpr float kMenuAspect = 16.f / 9.f;
volatile LONG g_uiMenuFit;
bool g_menuFit;


__declspec(noinline) void __fastcall HookPost_UiSetPersp(void* self, float a, float b, float c, float d)
{
    DxMarkUi(a, b);
    InterlockedIncrement(&g_uiCalls);
    float screenAspect = XrScreenAspect();
    if (screenAspect > 0.f && fabsf(a - screenAspect) > 0.01f * screenAspect) {
        g_uiOtherAspect = a;
        InterlockedIncrement(&g_uiSkipped);
        SdNoteUi(self, a, b, false);
        return;
    }
    if (g_menuFit && b < 1.f && screenAspect > 0.2f && screenAspect < kMenuAspect * 0.99f && UiSceneMenu() && !g_menuIn3D) {   // a menu in a picture narrower than 16:9
        float k = screenAspect / kMenuAspect;
        auto* mb = reinterpret_cast<uint8_t*>(self);
        for (size_t off : {size_t(0x3A0), size_t(0x430)}) {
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
        for (size_t off : {size_t(0x3A0), size_t(0x430)}) {
            float* m = reinterpret_cast<float*>(mb + off);
            for (int r = 0; r < 4; r++) m[r * 4 + 0] *= k, m[r * 4 + 1] *= k;
        }
        InterlockedIncrement(&g_uiMenu3DFit);
    }
    // hud_layer: the flat HUD (fov 0.5) goes into our own texture unshifted; the shift is applied
    // when that is laid over the eye image (xrhook). The world-space UI (fov 2.3) is shifted here.
    if (b < 1.f && DxHudLayerLive() && UiRedirectWanted()) return;
    // canted: the world-space UI (markers, name tags) is placed by the game with this eye's own
    // camera and field of view - any shift would pull the two eyes' copies apart (FH5, 2026-10-05)
    // It does need scaling: the game works out where a marker goes with its gameplay camera, whose
    // FOV is the wide cull FOV at the settings aspect - drawn as it is, a marker sat at 0.70 of its
    // true angle from the eye's axis and slid over the scene as the head turned (capture
    // 2026-10-05 22:38: a far marker's two eye directions agree only at scale 0.70 = tanH /
    // (tanWide * aspect)).
    if (b >= 1.f && g_perEye && g_canted) {
        EyeRender ce = g_frameEye;
        float wide = g_wideFov;
        if (ce.eye < 0 || !g_cullFov || wide <= 0.f || ce.tanL <= 0.f || ce.tanU + ce.tanD <= 0.f) return;
        float tw = tanf(0.5f * wide), ax = tw * screenAspect / (0.5f * (ce.tanL + ce.tanR)), ay = tw / (0.5f * (ce.tanU + ce.tanD));
        float by = (ce.tanD - ce.tanU) / (ce.tanU + ce.tanD);   // trim_top / trim_bottom: an off-centre picture
        float bx = (ce.tanL - ce.tanR) / (ce.tanL + ce.tanR);   // trim_inner / trim_outer: off-centre sideways (0 untrimmed)
        auto* ub = reinterpret_cast<uint8_t*>(self);
        for (size_t off : {size_t(0x3A0), size_t(0x430)}) {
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
    AdjustUiMatrix(reinterpret_cast<float*>(base + 0x3A0), e.hudA, e.hudB);
    AdjustUiMatrix(reinterpret_cast<float*>(base + 0x430), e.hudA, e.hudB);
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
    void* th = MakeGetFovThunk();
    g_mcNewvt[MC_SLOT_GET_FOV] = th ? reinterpret_cast<uintptr_t>(th) : reinterpret_cast<uintptr_t>(&Hook_McGetFov);
    Log("ForzaMultiCam FOV getter: %s", th ? "through the view-type thunk (logs the caller's rsi)" : "plain hook (thunk FAILED)");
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
                if (p[i] == wantMc && i + 0x250 / 8 < count && p[i + 0x250 / 8] == wantMc2
                    && g_multiCam != &p[i]) {
                    g_multiCam = &p[i];
                    if (g_mcNewvt) InterlockedExchangePointer(reinterpret_cast<void**>(&p[i]), g_mcNewvt);
                    Log("ForzaMultiCam at %p (cull camera)%s", &p[i], g_mcNewvt ? ", FOV getter hooked" : "");
                }
                if (p[i] == wantFx && i + (FXPM_PREV_VIEW + 0x40) / 8 < count && g_fxPm != reinterpret_cast<uintptr_t>(&p[i])) {
                    // the particle manager: a view-like matrix at +0x910 (rows of unit length, w column 0 0 0 1)
                    const float* v = reinterpret_cast<const float*>(reinterpret_cast<uint8_t*>(&p[i]) + FXPM_VIEW);
                    float l0 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
                    if (fabsf(l0 - 1.f) < 0.01f && v[3] == 0.f && v[7] == 0.f && v[11] == 0.f && v[15] == 1.f) {
                        g_fxPm = reinterpret_cast<uintptr_t>(&p[i]);
                        Log("FXParticleManager at %p (weather particles: previous view)", &p[i]);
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
        ReportF( "   near plane: %.3f m now (near_clip %.3f), set %ld times/5s\r\n", g_near, g_nearClip, InterlockedExchange(&g_nearSet, 0));
        ReportF( "   water reflections: reflection views widened to the eye's sides %ld/5s\r\n", (LONG)InterlockedExchange(&g_reflWidened, 0));
        ReportF( "   water reflections: %s, %ld reflection FOV calls given the eye's FOV/5s\r\n",
                g_waterFix ? "fixed (water_fix)" : "off", InterlockedExchange(&g_waterFixed, 0));
        for (int k = 0; k < 2 && g_cullSkipN > 0; k++) {   // TEST (only while a cull_skip test runs): who asks
            char line[1024];
            int len = sprintf_s(line, "   %s callers:", k ? "scene block" : "FOV getter");
            for (auto& c : g_cullCallers[k]) {
                if (!c.rva) break;
                LONG n = InterlockedExchange(&c.n, 0), o = InterlockedExchange(&c.overridden, 0);
                if (len < 960) len += sprintf_s(line + len, sizeof(line) - len, " %llx:%llx=%ld/%ld", (unsigned long long)(c.rva >> 8),
                                               (unsigned long long)(c.rva & 0xFF), n, o);
            }
            ReportF( "%s\r\n", line);
        }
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

bool OurWindowFocused()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// Button boxes often send instant key taps (down+up within microseconds), which the
// 30 ms GetAsyncKeyState poll misses. A low-level keyboard hook sees every event,
// injected or physical, and runs ahead of RegisterHotKey (SimHub). It never swallows keys.
// Seat keys and the rest are configurable: see LoadHotkeys (gh4vr.ini [hotkeys]).
volatile LONG g_seatPresses[4];
volatile LONG g_panelPresses;   // HUD panels cycle
// Panel calibration (Ctrl+Shift+F8). While on, the calibration keys are swallowed so the
// game doesn't also steer / change camera: Tab picks the panel, arrows move the capture
// rect (Shift x10), Ctrl+arrows resize it, Alt+arrows move the panel in the cockpit,
// Alt+PgUp/PgDn nearer/farther, +/- panel size. Leaving saves gh4vr_panels.ini.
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
volatile LONG g_capEvents;          // HUD layer snapshot (gh4vr_hud_<n>.raw)
volatile LONG g_shotEvents;         // screenshot hotkey
volatile LONG g_warpEvents;         // afr_warp hotkey
volatile LONG g_fpsEvents;          // fps readout in the headset on / off
volatile LONG g_hudDefEvents;
volatile LONG g_perfEvents;         // performance summary in the headset
bool g_fpsOsd;
volatile LONG g_taaEvents;         // temporal anti-aliasing on / off
volatile LONG g_sharpEvents[2];    // sharpening up / down
volatile LONG g_resTestEvents;     // render_size_test

// Configurable hotkeys: gh4vr.ini [hotkeys], action = combo[, combo...], e.g.
// "foveated = Ctrl+Shift+F7, Alt+F17". Modifiers must match exactly. "none" unbinds.
// The panel calibration keys (Tab, arrows...) are fixed; they only apply while calibrating.
enum HotAction {
    HK_VR, HK_RECENTER, HK_SEAT_FWD, HK_SEAT_BACK, HK_SEAT_UP, HK_SEAT_DOWN, HK_STABLE,
    HK_PANELS, HK_FOVEATED,
    HK_CALIB, HK_FLAT, HK_CONSOLE, HK_TAA, HK_TAA_SHARPER, HK_TAA_SOFTER, HK_FPS, HK_CAPTURE, HK_PERF, HK_HUD_DEFAULT, HK_SHOT, HK_WARP, HK_HIDE_HUD,
    HK_RES_TEST,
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
    // the menu: its controls only act (and only stop reaching the game) while it is open; "XInput" = any Xbox-style pad
    {L"menu", L"F12"},   // easy to find by touch with a headset on (stable camera had it; that is in the menu now)
    {L"menu_up", L"Up, XInput:HatUp"},
    {L"menu_down", L"Down, XInput:HatDown"},
    {L"menu_left", L"Left, XInput:HatLeft"},
    {L"menu_right", L"Right, XInput:HatRight"},
    {L"menu_enter", L"Enter, XInput:B1"},
    {L"menu_back", L"Esc, XInput:B2"},
    // the wheel as a pad (ghwheelpad.inc): controller buttons that are the virtual pad's buttons, hidden from the game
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
    // the wheel pad's own controls, only in the drone / photo mode / Forzavista (hidden from the game only then): the
    // d-pad's four directions (up / down = right stick up / down, left / right = left stick) and up / down (the
    // triggers, wheel_pad_paddles). Unset: the wheel's own d-pad and shift paddles as Windows reports them.
    {L"mode_up", L""},
    {L"mode_down", L""},
    {L"mode_left", L""},
    {L"mode_right", L""},
    {L"mode_rise", L""},
    {L"mode_lower", L""},
    {L"mode_hide_ui", L""},   // View / Back: hide the user interface (all three)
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
#define GH_MENU_OPEN() g_ghMenuOpen
#define GH_MENU_USED() g_ghMenuUsed
#define GH_MENU_NAV(a) ((a) >= HK_MENU_UP && (a) <= HK_MENU_BACK)
#define GH_PAD_MODE_ACT(a) ((a) >= HK_MODE_UP && (a) <= HK_MODE_RB)
#define GH_MENU_HIDE(a) ((a) == HK_MENU || ((a) >= HK_PAD_A && (a) <= HK_PAD_RIGHT) ? 1 : GH_MENU_NAV(a) ? 2 : GH_PAD_MODE_ACT(a) ? 3 : 0)
// the wheel as a pad (ghwheelpad.inc, below)
extern bool g_wpOn;
extern volatile LONG g_wpMode;
#define GH_PAD_ACTIVE() (g_wpMode != 0)
void WheelPadHeld(int a, bool down);
void WheelPadRaw(void* self, USHORT vid, USHORT pid, UINT32 nb, void* b, UINT32 ns, void* sw, UINT32 na, DOUBLE* a);
DWORD WheelPadXi(DWORD user, void* state, DWORD r, bool real);
bool WheelPadEnabled();
bool WheelPadCaps(DWORD user, void* caps);
#define GH_PAD_CHAIN() WheelPadEnabled()
#define GH_PAD_CAPS(i, c) WheelPadCaps(i, c)
#define GH_JOY_HELD(a, down) WheelPadHeld(a, down)
#define GH_PAD_HOOK() g_wpOn
#define GH_PAD_RAW(self, vid, pid, nb, b, ns, s, na, a) WheelPadRaw(self, vid, pid, nb, b, ns, s, na, a)
// FH4 reads its wheel through DirectInput: the same freeze there
bool WheelPadDiDev(USHORT vid, USHORT pid);
void WheelPadDi(void* self, USHORT vid, USHORT pid, BYTE* d, DWORD cb, const DWORD* axisOfs, int nAxes, const DWORD* btnOfs, DWORD povOfs);
bool WheelPadDiEvent(USHORT vid, USHORT pid, DWORD ofs, const DWORD* axisOfs, int nAxes, const DWORD* btnOfs, DWORD povOfs);
#define GH_PAD_DI_DEV(vid, pid) WheelPadDiDev(vid, pid)
#define GH_PAD_DI(self, vid, pid, d, cb, axisOfs, nAxes, btnOfs, povOfs) WheelPadDi(self, vid, pid, d, cb, axisOfs, nAxes, btnOfs, povOfs)
#define GH_PAD_DI_EVENT(vid, pid, ofs, axisOfs, nAxes, btnOfs, povOfs) WheelPadDiEvent(vid, pid, ofs, axisOfs, nAxes, btnOfs, povOfs)
#define GH_PAD_XI(i, s, r, real) WheelPadXi(i, s, r, real)
#include "ghjoy.inc"   // joystick / button-box buttons as hotkeys
#include "ghwheelpad.inc"   // the wheel as an Xbox pad (drone / photo mode / Forzavista, pad buttons)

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
    Log("config: hotkeys loaded (gh4vr.ini [hotkeys])");
    WheelPadLoad(ini);   // before JoyStart: the wheel pad may need the joystick thread
    JoyStart(ini);
}

const char* HotText(HotAction a) { return g_hotText[a].c_str(); }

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
                    if (OurWindowFocused() && g_heldCount < 6) {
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

#define GH_MENU_GAME "FH4"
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
bool WelcomeReady()
{
    char sc[64];
    return ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "Hud") && (OurWindowFocused() || XrHeadsetFocused());
}
#define GH_MENU_WELCOME_READY() WelcomeReady()
#define GH_MENU_FULL_OUT_OF_REACH() XrFullRateOutOfReach()   // (the summary: no full-rate choice then)
#define GH_MENU_LEARN_DONE // learning mode's summary page, at the pause after it ends (2026-12-06)
bool LearnDoneReady()   // the game's pause menu, the game in front (the sizes apply in this pause too)
{
    char sc[64];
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
bool PrScene(char* sc, size_t cap) { return g_uiSceneOn && ReadUiScene(sc, cap); }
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
void PrEsc()
{
    for (int t = 0; t < 100 && (g_modCtrl || g_modShift || g_modAlt); t++) Sleep(20);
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
void PrDone()   // the change is over, whichever way: menus back to their 3D rules, the next change may start
{
    g_resizeFlat = false;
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
    } else if (!known || !UiSceneMenu()) {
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
void HsTrimmed(int uw, int uh, UINT* ow, UINT* oh, const float* tr = nullptr)
{
    float t = 0.f, b = 0.f, in = 0.f, out = 0.f;
    XrTrim(&t, &b);
    XrTrimSides(&in, &out);
    if (tr) t = tr[0], b = tr[1], in = tr[2], out = tr[3];
    int w = int(float(uw) * (1.f - in - out) + 0.5f), h = int(float(uh) * (1.f - t - b) + 0.5f);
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
    if (sizeChg || tl.chg) {
        UINT fw = 0, fh = 0;
        if (sizeChg) fw = UINT(uw), fh = UINT(uh);
        else XrFullNow(&fw, &fh);
        HsTrimmed(int(fw), int(fh), ow, oh, tl.t);
        tl.fw = (fw + 4) & ~7u, tl.fh = (fh + 4) & ~7u;
    } else
        *ow = co, *oh = coh;
    // (learning mode: its size is the untrimmed one, rounded - within 16 px of the size in use is that size, as TuneTick counts it)
    if (tune && !tl.chg && abs(int(*ow) - int(co)) <= 16 && abs(int(*oh) - int(coh)) <= 16) *ow = co, *oh = coh;
    tl.full = sizeChg && !tl.chg && (*ow != co || *oh != coh);   // (the headset images change: their untrimmed size given exactly)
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
    bool menu = UiSceneMenu() || g_ghMenuOpen;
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
    ULONGLONG now = GetTickCount64();
    if (now - last < 1000 || g_iniScaleStart < 0.f || !g_resStartSet || !g_xrEnabled) return;
    last = now;
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh)) return;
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
    if (!UiSceneMenu()) {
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
    UINT ow = 0, oh = 0, rw = 0, rh = 0;   // (and what the trim leaves of it: the headset images Apply makes)
    if (ResMenuSizes(&ow, &oh, &rw, &rh))
        Log("menu: headset resolution %d%% - %dx%d untrimmed, headset images %ux%u after the trim, render %ux%u", pct, w, h, ow, oh, rw, rh);
    else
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
                void DxRequestCapture();   // dxhook: the next two stereo frames into gh4vr_frames.log
                DxRequestCapture();
            }
            Log("hotkey: HUD layer snapshot requested (gh4vr_hud_<n>.raw; the panels must be on)");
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
        // temporal anti-aliasing on / off (saved to gh4vr.ini)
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
        // sharpening, 0.1 steps (saved to gh4vr.ini): of the upscaler's image while one is on,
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
                        "(per_eye=1 in gh4vr.ini switches SSAO off at the next start)");
                    XrToast("Per-eye ON: turn SSAO off (edges fringe)");
                }
                Tone(*keys[i].flag ? 1500 : 700, 120);
            }
        }
    }
}

// --- status window ----------------------------------------------------------------------
// A console window with live status and the hotkey list (gh4vr.ini console=1, default on;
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
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FhvrLive), L"Local\\FHVR_live_gh4vr");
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

// "GrayHorizon Settings.exe --live" from the game's folder. Started as a child of the desktop shell: a
// child of the game would count as the game for Steam ("still running" after the game has gone).
bool LiveStartProgram()
{
    wchar_t exe[MAX_PATH];
    XrSettingsPath(exe);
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
    SetConsoleTitleW(L"GrayHorizon FH4 VR - status (the console hotkey hides this window)");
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
        Line(s, " GrayHorizon FH4 VR mod %s  -  status%s", FH4VR_VERSION,
             g_safeMode ? "      SAFE MODE (gh4vr.ini safe_mode=1)" : "");
        Line(s, " == VR ========================================================================");
        if (st.failed) Line(s, " VR:        FAILED to start (see gh4vr.log)");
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
             g_headsetRestart[0] ? "   << headset changed: restart FH4 to switch resolution" : "");
        if (g_headsetRestart[0]) Line(s, "            this headset wants %ls (gh4vr.ini [resolutions] / auto)", g_headsetRestart);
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
        Line(s, " Render:    %ux%u   gh4vr.ini resolution=%ls  (auto would use %ls)", st.w, st.h, wres, wdet);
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
        Line(s, " == HOTKEYS (work while the game window has focus; change them in gh4vr.ini [hotkeys]) ==");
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
        hk(HK_PERF, "live performance display in the headset on / off (last 30 s; also in gh4vr_stats.txt)");
        hk(HK_CAPTURE, "HUD layer snapshot into gh4vr_hud_<n>.raw (diagnostics)");
        Line(s, " ------------------------------------------------------------------------------");
        Line(s, " Settings: gh4vr.ini (resolution, scale, mirror, stable_camera, console) and");
        Line(s, " gh4vr_panels.ini next to the game. Log: gh4vr.log");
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
    DxEnableDred();   // first, before the game makes its device (DxDredReport)
    DxSkyEarly();     // then the graphics PSO hook, before it makes its post-process PSOs (sky colour test)
    Sleep(5000);
    if (!BuildVtable()) return 0;
    BuildMultiCamVtable();
    BuildUiVtable();
    BuildSplitViewVtable();
    CloseHandle(CreateThread(nullptr, 0, Hotkeys, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, KeyHookThread, nullptr, 0, nullptr));
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        // (always: the status is published for GrayHorizon Settings also with console=0)
        CloseHandle(CreateThread(nullptr, 0, StatusThread, LPVOID(INT_PTR(GetPrivateProfileIntW(L"settings", L"console", 1, ini))), 0,
                                 nullptr));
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
            CullIniTick();   // TEST: cull_fov / cull_view
            LiveScaleTick();   // a new render scale in the ini applies at the next pause
            LearnBlinkTick();  // learning mode: "Learning mode active" every 30 s and after a pause
            TrimPreviewTick(); // the Trim page's black edges: on while it is open
            if (dx && g_xrEnabled && g_frameEye.eye >= 0) {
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
            if (ReadUiScene(sc, sizeof(sc)) && strcmp(sc, lastScene)) {
                static ULONGLONG sceneAt;
                if (sceneAt) SdDump(lastScene, now - sceneAt);
                sceneAt = now;
                Log("ui scene: '%s' -> '%s'%s", lastScene, sc, !g_uiSceneOn ? "" : strcmp(sc, "Hud") ? " (flat screen)" : " (3D in the cockpit)");
                strcpy_s(lastScene, sc);
                XrSetupNagScene(sc);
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

bool UiSceneVideo() { return UiSceneVideoNow(); }
float CamGameFov() { return g_gameFovDeg; }

// xinput_proxy.cpp's way into ghjoy.inc (inside the namespace above)
void JoyXInputFilter(DWORD user, void* state) { JoyXiFilter(user, state); }
bool JoyXInputKeyHidden(WORD vk) { return JoyXiKeyHidden(vk); }
DWORD JoyXInputPad(DWORD user, void* state, DWORD r) { return WheelPadXi(user, state, r, true); }   // the virtual pad
bool JoyXInputPadSlot(DWORD user) { return WheelPadSlot(user); }
bool JoyXInputPadCaps(DWORD user, void* caps) { return WheelPadCaps(user, caps); }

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
// The game's settings file (UserConfigSelections): Steam, Store or Game Pass.
bool GameConfigPath(const wchar_t* ini, wchar_t (&path)[MAX_PATH])
{
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    wcscat_s(path, L"\\ForzaHorizon4\\User_PCLocalStorageDirectory\\ConnectedStorage\\"
                   L"ForzaUserConfigSelections\\UserConfigSelections");
    (void)ini;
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

// gh4vr.ini [settings]:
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
            fputs("; FH4 VR settings, applied every launch before the game reads its own config.\n"
                  "; resolution: auto (match the headset, detected in VR, used from the next launch),\n"
                  ";             WIDTHxHEIGHT (e.g. 3722x3456), or off (keep FH4's own setting)\n"
                  "; scale: with auto, multiplies the headset's recommended height (0.25 - 3)\n"
                  "; mirror: minimum mirror resolution (FH4's menu caps it at 320; 0 = leave alone)\n"
                  "; stable_camera: 1 removes the game's simulated head motion in VR (F12 toggles in game)\n"
                  "; per_eye: 1 renders each eye's own off-centre view (~29% fewer pixels, faster, but FH4\n"
                  ";   can't fully handle the skewed view: grass flashes in the right eye, SSAO edge,\n"
                  ";   stretched HUD), 0 = one wide view for both eyes (default; F11 toggles in game)\n"
                  "; hud_depth: metres at which the HUD appears (0 = infinity, as the game draws it)\n"
                  "; hud_shift: per-eye on: HUD placement (1.0 = distant names and markers line up;\n"
                  ";   leave at 1.0 unless your headset reports its FOV or IPD wrongly)\n"
                  "; foveated: 0 off, 1 quality, 2 balanced, 3 performance - sharp centre, coarser edges,\n"
                  ";   ~14% more fps at 2 when GPU-bound (its hotkey cycles in game)\n"
                  "; anti_aliasing: 1 = temporal anti-aliasing, no shimmer on trees and fences (works with MSAA\n"
                  ";   off in FH4's video menu too - the fastest); taa_sharpness: 0 (off) - 1.0 (standard) - 2.0 (strongest)\n"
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
    Log("FH4 VR %s%s", FH4VR_VERSION, g_safeMode ? " - SAFE MODE: upscaling, foveated rendering, anti-aliasing, "
                                                 "per-eye rendering and OpenXR API layers off (gh4vr.ini safe_mode)" : "");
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
        // asked through a helper process (xrhook XrProbeHeadset; gh4vr.ini probe_headset=0 = off)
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
        if (resW > 0 && resH > 0) resW = (resW + 4) & ~7, resH = (resH + 4) & ~7;
        // The game's settings file only takes a size of at least 640x480 (below that the write is skipped and the game
        // keeps its own, e.g. 3840x2160 - GitHub issue #25, FH4: a small WMR headset image on an RTX 2080 SUPER). The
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
    g_stableCam = GetPrivateProfileIntW(L"settings", L"stable_camera", 1, ini) != 0;   // F12 toggles in game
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
        g_hood3D = true;   // always 3D (2026-12-09)
        GetPrivateProfileStringW(L"settings", L"menu_view", L"3d", nw, 16, ini);   // always VR: menus (2026-12-08)
        g_menu3D = menuCine3D && _wcsicmp(nw, L"flat") != 0;
        GetPrivateProfileStringW(L"settings", L"announce_view", L"3d", nw, 16, ini);   // always VR: announcements
        g_announce3D = menuCine3D && _wcsicmp(nw, L"flat") != 0;
        g_menuFullRate = GetPrivateProfileIntW(L"settings", L"menu_full_rate", 1, ini) != 0;
        GetPrivateProfileStringW(L"settings", L"menu_scale", L"1.0", nw, 16, ini);
        g_menuScale = float(_wtof(nw));
        if (!(g_menuScale >= 0.3f && g_menuScale <= 3.f)) g_menuScale = 1.f;
        Log("always VR: menu_view=%s announce_view=%s hood_view=%s cinematic_view=%s", g_menu3D ? "3d" : "flat",
            g_announce3D ? "3d" : "flat", g_hood3D ? "3d" : "flat", g_cine3D ? "3d" : "flat");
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
        int hudAlpha = int(GetPrivateProfileIntW(L"settings", L"hud_layer_alpha", 1, ini));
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
    g_uiSceneOn = GetPrivateProfileIntW(L"settings", L"ui_scene", 1, ini) != 0;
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
    // settings files set the README's way. gh4vr.ini game_settings=0 leaves them all alone.
    if (GetPrivateProfileIntW(L"settings", L"game_settings", 1, ini) != 0) {
        static const struct { const char* id; int v; const char* what; } kOpt[] = {
            {"FrameRate", 4, "frame rate unlocked"},
            {"VSync", 0, "V-Sync off"},
            {"EnableHDR", 0, "HDR off"},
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

// vr=0 in gh4vr.ini (GrayHorizon Settings: "VR" unticked, e.g. for someone playing on the monitor): the game runs as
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
    Log("VR is OFF (gh4vr.ini vr=0 / GrayHorizon Settings \"VR\"): the game runs as it is, on the monitor - nothing hooked");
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
#include "ghreshade.inc"

void GhProxyLog(const char* text, unsigned long n) { Log(text, n); }   // for xinput_proxy.cpp
void StartCamHooks(HMODULE self)
{
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    XrSetModule(self);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    wcscpy_s(wcsrchr(path, L'\\') + 1, 32, L"gh4vr.log");
    {
        // keep the last three sessions (gh4vr.prev1.log = the one before this): intermittent
        // problems were reported after a relaunch had already overwritten their log (as FH5 / FH6)
        wchar_t p1[MAX_PATH], p2[MAX_PATH], p3[MAX_PATH];
        wcscpy_s(p1, path), wcscpy_s(p2, path), wcscpy_s(p3, path);
        wcscpy_s(wcsrchr(p1, L'\\') + 1, 32, L"gh4vr.prev1.log");
        wcscpy_s(wcsrchr(p2, L'\\') + 1, 32, L"gh4vr.prev2.log");
        wcscpy_s(wcsrchr(p3, L'\\') + 1, 32, L"gh4vr.prev3.log");
        MoveFileExW(p2, p3, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(p1, p2, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(path, p1, MOVEFILE_REPLACE_EXISTING);
    }
    // binary, CRLF written by hand: a text-mode write goes through the C runtime's 5 KB stack buffer, too much for the
    // small stacks some game threads run on (GitHub issue #3)
    g_log = _wfsopen(path, L"wb", _SH_DENYNO);
    Log("GrayHorizon gh4vr proxy loaded, exe base %p", (void*)g_base);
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
        ghc::g_ghCrashExtra = [] { DxDredReport("crash"); };
        ghc::g_ghDeviceTest = DxRemoveDeviceTest;
        GhCrashInstall(self, g_log, "gh4vr " FH4VR_VERSION, ini);
        g_logDetail = GetPrivateProfileIntW(L"settings", L"log_detail", 0, ini);
        Log("log: %s (log_detail=%d)", g_logDetail ? "every line" : "events; the main status every 30 s, the detail with log_detail=1 in the ini", g_logDetail);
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
    return g_xrEnabled && DxHudLayerLive() && g_frameEye.eye >= 0 && !g_flatView && !UiSceneFlat() && (!GamePaused() || g_menu3D);
}
