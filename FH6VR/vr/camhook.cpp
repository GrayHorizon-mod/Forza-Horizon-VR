// Camera hooks for Forza Horizon 6 (forzahorizon6.exe, any build: addresses resolved at runtime).
// Ported from the FH5 mod (same engine and camera classes).
//
// FH6's own class names are stripped, but its camera objects are make_shared'd, so they are
// found through std::_Ref_count_obj2<Camera::X> (object = control block + 0x10).
// Camera::ForzaMultiCam hands the active camera to the renderer. We give the live object a
// private copy of its vtable (heap write only; game code and .rdata are untouched) and patch
// its outputs right after its per-frame Update (slot 0x20):
//   view matrix +0x650 (world->eye, row vectors)  -> rotation the scene is rendered with
//   eye position, doubles +0x698                   -> where the world is placed
// The float position (+0x5E0) and the view matrix translation are ignored by the renderer,
// like FH4 (write tests 2026-09-30).
#include <windows.h>
#include <appmodel.h>   // GetCurrentPackageFamilyName (Game Pass)
#include <tlhelp32.h>
#include <unordered_map>
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winmm.lib")
#include <mmsystem.h>
#include <share.h>
#include <cstdarg>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <mutex>
#include <string>
#include <algorithm>
#include <vector>

#include "xrshared.h"
#include "ghlang.h"   // translations: the headset menu and the toasts (2026-11-26)

void DxEnableDred();         // dxhook.cpp: [debug] dred=1, D3D12 breadcrumbs, before the game makes its device
void DxCarExpoEarly();       // dxhook.cpp: per-car exposure's PSO hooks, before the game makes its device
bool DxDepthClamp();         // dxhook.cpp (ghdepthclamp.inc): graphics PSOs made without depth clip
void DxDredReport(const char* why);   // dxhook.cpp: GPU device lost: the reason, and what DRED saw, into the log
void DxRemoveDeviceTest();   // dxhook.cpp: crash_test=4
bool InstallDxHooks();       // dxhook.cpp: dummies + device/command-list hooks (at launch)
bool InstallDxHooksLate();   // dxhook.cpp: Present / ResizeBuffers / ExecuteCommandLists
long long DxPresentCount();   // dxhook.cpp: frames presented so far
bool DxPresentHookedByOthers();   // dxhook.cpp: the Steam overlay (etc.) has hooked Present
void ReportDx();
void TaaSet(bool on, float feedback);   // dxhook.cpp (temporal AA)
void TaaSetSharpness(float v);
float TaaSharpness();
void UpSetSharpness(float v);
float UpSharpness();
const char* TaaStatusText();
void XrOnResize();       // xrhook.cpp: lets OpenXR auto-start
long long TotalPresents();   // dxhook.cpp
void DlssSetSigns(float jit, float mv);       // dxhook.cpp (upscaling)
void DlssSetPreset(int preset, bool bench);
const char* DlssStatusText();

namespace {

// --- addresses: resolved at runtime, nothing hard-coded (FH6 is still being patched) --------
// FH6 scrambles the RTTI names of its own classes (each becomes a number padded to the length
// of the real name, different in every build), but make_shared'd cameras keep real names on
// their std::_Ref_count_obj2<Camera::X> control blocks: object = control block + 0x10, so the
// object vtables are read off the live objects. Objects without a control block are matched by
// shape: scrambled-name length + vtable slot count (FH5 values, FH6 static check 2026-10-02:
// car 0x6EA2D10/20 1+188 slots, presentation camera 0x6EA3330 72, UI renderer 0x6DE0180 84).
// The member offsets below are FH5's: MultiCamLooksRight() checks them before anything is hooked.
constexpr size_t MC_ACTIVE = 0x5C8;                    // -> active camera object
constexpr size_t MC_VIEW = 0x650;                      // float4x4 world->eye
constexpr size_t MC_FOV = 0x690;                       // float, radians (vertical)
constexpr size_t MC_ASPECT = 0x520;                    // float, width / height (= render resolution)
constexpr size_t MC_POS_D = 0x698;                     // double x, y, z
constexpr size_t MC_POS_F = 0x5E0;                     // float4 eye position (copy)
constexpr size_t MC_FWD = 0x600, MC_UP = 0x610;        // float4 camera forward / up in world
constexpr size_t MC_QUAT = 0x620;                      // float4 camera orientation
constexpr size_t MC_SLOT_UPDATE = 0x20 / 8;
constexpr size_t MAX_SLOTS = 400;

const char* const kCamClasses[] = {"CCamDriver", "CCamHood", "CCamBumperHigh", "CCamFollowHigh", "CCamWheel"};
constexpr int kNumCams = int(sizeof(kCamClasses) / sizeof(kCamClasses[0]));   // [0] = cockpit

uintptr_t g_base, g_textLo, g_textHi, g_rdataLo, g_rdataHi, g_dataLo, g_dataHi;
uintptr_t g_ctrlPopcorn;                   // _Ref_count_obj2<ParticlesMediumPopcorn> vtable (snow_fix)
uintptr_t g_ctrlMultiCam;                 // control-block vtables (by name, at launch)
uintptr_t g_ctrlCams[kNumCams];
uintptr_t g_vtMultiCam;                   // object vtables (read off the live objects)
uintptr_t g_vtCams[kNumCams];
uintptr_t g_vtCarPres0, g_vtCarPres1;     // by shape (0 = not found)
uintptr_t g_vtPresCam, g_vtUiRenderer;
std::vector<uintptr_t> g_uiCands;        // UI renderer shape matches; the live object decides
bool g_mcRejected;                        // the FH5 member offsets do not fit: never hook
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

bool InText(uintptr_t p) { return p >= g_textLo && p < g_textHi; }

bool SafeRead(const void* p, void* out, size_t n)
{
    __try {
        memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The class of a camera object, for the log ("CCamDriver", "CCamWheel", ...): the games make_shared their cameras,
// so the object sits 0x10 into a std::_Ref_count_obj2<Camera::X> control block, whose RTTI name is kept even where
// the class's own name is scrambled. Every read is guarded; "?" when it is not such an object.
void CamClassName(uintptr_t obj, char* out, size_t cap)
{
    snprintf(out, cap, "?");
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    uintptr_t lo = g_base, hi = g_base + nt->OptionalHeader.SizeOfImage, cvt = 0, colp = 0;
    uint32_t col[6] = {};
    char name[96] = {};
    if (!obj || !SafeRead(reinterpret_cast<void*>(obj - 0x10), &cvt, 8) || cvt < lo + 8 || cvt >= hi) return;
    if (!SafeRead(reinterpret_cast<void*>(cvt - 8), &colp, 8) || colp < lo || colp >= hi) return;
    if (!SafeRead(reinterpret_cast<void*>(colp), col, sizeof(col)) || col[0] != 1) return;
    uintptr_t td = g_base + col[3];
    if (td < lo || td + 0x10 + sizeof(name) >= hi || !SafeRead(reinterpret_cast<void*>(td + 0x10), name, sizeof(name) - 1)) return;
    const char* a = strstr(name, "_Ref_count_obj2@V");
    const char* e = a ? strchr(a + 17, '@') : nullptr;
    if (e) snprintf(out, cap, "%.*s", int(e - (a + 17)), a + 17);
}

// --- RTTI resolver ---------------------------------------------------------------------------
// Every vtable in .rdata: the qword before it points at a CompleteObjectLocator (signature 1,
// pSelf = its own RVA) whose TypeDescriptor name is either real or a scrambled placeholder.
struct VtInfo { uintptr_t vt, col; uint32_t nameLen, slots; };
std::vector<VtInfo> g_vts;

bool InRdata(uintptr_t p) { return p >= g_rdataLo && p < g_rdataHi; }

const char* ColName(uintptr_t col)
{
    const auto* c = reinterpret_cast<const uint32_t*>(col);
    if (c[0] != 1 || c[5] != uint32_t(col - g_base)) return nullptr;
    uintptr_t td = g_base + c[3];
    bool inData = td >= g_dataLo && td + 0x18 < g_dataHi;
    if (!inData && !(InRdata(td) && td + 0x18 < g_rdataHi)) return nullptr;
    return reinterpret_cast<const char*>(td + 0x10);
}

uint32_t SlotCount(uintptr_t vt)
{
    const auto* v = reinterpret_cast<const uintptr_t*>(vt);
    uint32_t n = 0;
    while (n < MAX_SLOTS && vt + (n + 1) * 8 <= g_rdataHi && InText(v[n])) n++;
    return n;
}

void FindSections()
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        uintptr_t lo = g_base + sec[i].VirtualAddress, hi = lo + sec[i].Misc.VirtualSize;
        if (!memcmp(sec[i].Name, ".text", 6)) g_textLo = lo, g_textHi = hi;
        else if (!memcmp(sec[i].Name, ".rdata", 7)) g_rdataLo = lo, g_rdataHi = hi;
        else if (!memcmp(sec[i].Name, ".data", 6)) g_dataLo = lo, g_dataHi = hi;
    }
}

void IndexVtables()
{
    __try {
        for (uintptr_t a = g_rdataLo; a + 16 <= g_rdataHi; a += 8) {
            uintptr_t col = *reinterpret_cast<const uintptr_t*>(a);
            if ((col & 3) || !InRdata(col) || col + 24 > g_rdataHi) continue;
            const char* nm = ColName(col);
            if (!nm) continue;
            g_vts.push_back({a + 8, col, uint32_t(strnlen(nm, 1024)), SlotCount(a + 8)});
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("resolver: fault while indexing vtables (%zu so far)", g_vts.size());
    }
}

// The one vtable whose locator carries this (real) name; 0 if none or ambiguous.
uintptr_t VtableByName(const char* name)
{
    uintptr_t found = 0;
    int n = 0;
    for (const VtInfo& v : g_vts)
        if (!strcmp(ColName(v.col), name)) found = v.vt, n++;
    if (n != 1) Log("resolver: %d vtable(s) named %s", n, name);
    return n == 1 ? found : 0;
}

// Vtables by shape: scrambled-name length and slot count range. `pair`: two vtables 0x10 apart
// with the same TypeDescriptor, the first with one slot, the range applying to the second
// (returns the first). `nearTo`: several matches -> the one closest to it.
uintptr_t VtableByShape(const char* what, uint32_t nameLen, uint32_t lo, uint32_t hi, bool pair, uintptr_t nearTo = 0,
                        std::vector<uintptr_t>* all = nullptr)
{
    std::vector<uintptr_t> hits;
    for (size_t i = 0; i < g_vts.size(); i++) {
        const VtInfo& v = g_vts[i];
        if (v.nameLen != nameLen) continue;
        if (pair) {
            if (v.slots != 1 || i + 1 >= g_vts.size()) continue;
            const VtInfo& w = g_vts[i + 1];
            if (w.vt != v.vt + 0x10 || ColName(w.col) != ColName(v.col) || w.slots < lo || w.slots > hi) continue;
        } else if (v.slots < lo || v.slots > hi) {
            continue;
        }
        hits.push_back(v.vt);
    }
    uintptr_t pick = hits.size() == 1 ? hits[0] : 0;
    if (hits.size() > 1 && nearTo) {
        auto dist = [&](uintptr_t a) { return a > nearTo ? a - nearTo : nearTo - a; };
        pick = *std::min_element(hits.begin(), hits.end(), [&](uintptr_t a, uintptr_t b) { return dist(a) < dist(b); });
        if (dist(pick) > 0x10000) pick = 0;
    }
    std::string list;
    for (size_t i = 0; i < hits.size() && i < 8; i++) {
        char b[48];
        snprintf(b, sizeof(b), " exe+0x%llx(%u)", (unsigned long long)(hits[i] - g_base),
                 SlotCount(hits[i] + (pair ? 0x10 : 0)));
        list += b;
    }
    Log("resolver: %s: %zu shape match(es)%s -> %s%llx", what, hits.size(), list.c_str(), pick ? "exe+0x" : "none ",
        (unsigned long long)(pick ? pick - g_base : 0));
    if (all) *all = hits;
    return pick;
}

// FH6 keeps a crash-report annotation "UI_SCENE" in its static data (it's what ShutdownReport.xml
// prints): { vtable, std::string key, int64 -1, std::string value }. The value names the UI
// scene on screen - "Hud" while driving, "PauseMenuTiled" in the pause menu, "Splash" at boot
// (read live 2026-10-03, exe+0x8f78e58 in build 440853). That is the menu flag: the game's own
// state, independent of resolution, aspect and graphics settings. Found by its key (an SSO
// std::string: the 8 characters, 8 zero bytes, size 8, capacity 15), never by address.
uintptr_t g_uiSceneKey;   // address of the key's characters; the value string sits 0x28 after it

void FindUiScene()
{
    static const uint8_t pat[32] = {'U', 'I', '_', 'S', 'C', 'E', 'N', 'E', 0, 0, 0, 0, 0, 0, 0, 0,
                                    8,   0,   0,   0,   0,   0,   0,   0,   15, 0, 0, 0, 0, 0, 0, 0};
    int n = 0;
    uintptr_t found = 0;
    __try {
        for (uintptr_t a = g_dataLo; a + 0x48 <= g_dataHi; a += 8)
            if (*reinterpret_cast<const uint64_t*>(a) == 0x454E4543535F4955ull && !memcmp(reinterpret_cast<void*>(a), pat, 32)) {
                found = a;
                n++;
            }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_uiSceneKey = n == 1 ? found : 0;
    Log("resolver: UI_SCENE annotation: %d match(es) -> %s%llx", n, g_uiSceneKey ? "exe+0x" : "none ",
        (unsigned long long)(g_uiSceneKey ? g_uiSceneKey - g_base : 0));
}

// At launch: everything that can be found in the exe image alone. False = no point going on.
bool ResolveStatic()
{
    ULONGLONG t0 = GetTickCount64();
    FindSections();
    if (!g_textLo || !g_rdataLo || !g_dataLo) {
        Log("resolver: .text/.rdata/.data not found");
        return false;
    }
    IndexVtables();
    Log("resolver: %zu vtables indexed in %llu ms", g_vts.size(), GetTickCount64() - t0);
    g_ctrlMultiCam = VtableByName(".?AV?$_Ref_count_obj2@VForzaMultiCam@Camera@@@std@@");
    int cams = 0;
    for (int i = 0; i < kNumCams; i++) {
        std::string n = std::string(".?AV?$_Ref_count_obj2@V") + kCamClasses[i] + "@Camera@@@std@@";
        g_ctrlCams[i] = VtableByName(n.c_str());
        cams += g_ctrlCams[i] != 0;
    }
    Log("resolver: control blocks: ForzaMultiCam %s, cameras %d/%d", g_ctrlMultiCam ? "found" : "MISSING", cams, kNumCams);
    g_ctrlPopcorn = VtableByName(".?AV?$_Ref_count_obj2@VParticlesMediumPopcorn@Particles@@@std@@");
    g_vtCarPres0 = VtableByShape("car presentation", 97, 150, 260, true);
    if (g_vtCarPres0) g_vtCarPres1 = g_vtCarPres0 + 0x10;
    g_vtPresCam = VtableByShape("presentation camera", 66, 66, 80, false, g_vtCarPres0);
    g_vtUiRenderer = VtableByShape("UI renderer", 16, 78, 92, false, 0, &g_uiCands);   // several: UiHookCheck picks
    FindUiScene();
    return g_ctrlMultiCam && g_ctrlCams[0];
}

// The game's current UI scene as text: "Hud" while driving, "PauseMenuTiled", "Splash", ...
// False if the annotation wasn't found or can't be read right now.
bool ReadUiScene(char* out, size_t cap)
{
    if (!g_uiSceneKey || cap < 2) return false;
    struct { uintptr_t data; uintptr_t pad; uint64_t size, capacity; } v;   // MSVC std::string
    if (!SafeRead(reinterpret_cast<void*>(g_uiSceneKey + 0x28), &v, sizeof(v))) return false;
    if (v.size == 0 || v.size >= cap || v.size > 63 || v.capacity < v.size) return false;
    const void* src = v.capacity > 15 ? reinterpret_cast<const void*>(v.data)
                                      : reinterpret_cast<const void*>(g_uiSceneKey + 0x28);
    if (!SafeRead(src, out, size_t(v.size))) return false;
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
// event jumps hide the HUD and take control for 2.7 s with the cockpit view running (FH6 12:38:39, 2026-10-18 -
// the 1.5 s hold sent it to the flat screen). Menus and cinematic shots switch the camera away from the cockpit.
// false when the scene cannot be read (sc is then "").
constexpr ULONGLONG kSceneHoldMs = 1500;
extern volatile bool g_inCockpit;   // below
extern bool g_drone3D;   // (below: drone mode)
// Cinematic view (2026-12-06, from FH4 - GrayHorizon: the beauty spot fly-by): the game's CinematicGameCamera in the headset like
// the chase view, on the screens without a menu ('EmptyScene', 'EmptySceneWithContinue'; behind menus it stays flat). The
// camera moves and cuts by itself, so it is off by default: gh6vr.ini cinematic_view=3d turns it on.
bool g_cine3D;
volatile bool g_cineCam;   // that camera is the active one (and cinematic_view=3d)
// Hood / bumper views (from FH4, 2026-12-08/09): CCamHood / CCamBumper* in the headset as the chase view (hood_view=3d),
// with the cockpit's stable camera - the eye pinned to the car at its filtered place in it.
bool g_hood3D;              // hood_view=3d
volatile bool g_hoodCam;    // that camera is the active one, in 3D
volatile int g_hoodKind;    // 1 hood, 2 bumper (no car in view)
volatile bool g_followCam;  // the active camera is a CCamFollow* (the chase view proper): the stable camera there too
volatile bool g_stableSnap; // the camera changed: the stable camera takes its new place in the car at once
// Announcements (from FH4 always VR, 2026-12-08): 'InGameAnnouncement' (the big message mid-drive) stays 3D with
// announce_view=3d, its text in the HUD layer, the HUD elements (map, speedo) off meanwhile.
bool g_announce3D;
bool g_menuFullRate = true;   // menu_full_rate (default 1): the drone at full rate when half rate is on
bool UiSceneIsMenu(char* sc, size_t cap)
{
    static volatile ULONGLONG emptySince;   // when "EmptyScene" followed "Hud"; 0 = not in such a gap
    static volatile bool wasHud;
    if (!ReadUiScene(sc, cap)) {
        if (cap) sc[0] = 0;
        return false;
    }
    if (g_drone3D && !strcmp(sc, "CopterHud")) return false;   // drone mode: 3D (g_drone3D)
    if (g_cine3D && g_cineCam && (!strcmp(sc, "EmptyScene") || !strcmp(sc, "EmptySceneWithContinue"))) return false;   // cinematic view: 3D
    if (g_announce3D && !strcmp(sc, "InGameAnnouncement")) return false;   // announce_view=3d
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

bool IsCamVtable(uintptr_t v)
{
    for (uintptr_t c : g_vtCams)
        if (c && v == c) return true;
    return false;
}

// Feedback tones through the waveform API (follows the current default audio device).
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
    DWORD fade = rate / 200;
    for (DWORD i = 0; i < n; i++) {
        float env = 1.f;
        if (i < fade) env = float(i) / fade;
        else if (n - i < fade) env = float(n - i) / fade;
        int16_t v = int16_t(9000.f * env * sinf(6.2831853f * float(freq) * float(i) / float(rate)));
        put16(44 + size_t(i) * 2, uint16_t(v));
    }
    PlaySoundW(reinterpret_cast<LPCWSTR>(wav.data()), nullptr, SND_MEMORY | SND_SYNC | SND_NODEFAULT);
}

// --- head pose -> FH6 camera (same math as FH4) -------------------------------------------
// View `m` is world->eye, row vectors, D3D left-handed (x right, y up, z forward):
// rows 0-2 of the 3x3 are A = C^T, where C's rows are the camera's right/up/forward in
// world. The OpenXR pose is right-handed (-z forward); mirroring z converts it:
// position (x, y, -z), quaternion (-x, -y, z, w). With M the head rotation in camera space,
// A' = A * M; the eye moves by p_cam * C in world.
void ApplyHeadPose(const float* m, const EyeRender& e, float* out, double* delta)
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

    float c0[3];
    for (int j = 0; j < 3; j++) c0[j] = -(m[12] * A[j][0] + m[13] * A[j][1] + m[14] * A[j][2]);

    float p[3] = {e.px, e.py, -e.pz};
    for (int j = 0; j < 3; j++) delta[j] = double(p[0] * C[0][j] + p[1] * C[1][j] + p[2] * C[2][j]);

    memcpy(out, m, 16 * sizeof(float));
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) out[r * 4 + c] = An[r][c];
    for (int c = 0; c < 3; c++) out[12 + c] = -(c0[0] * An[0][c] + c0[1] * An[1][c] + c0[2] * An[2][c]);
}


// Quaternion (x, y, z, w) of a rotation whose ROWS are the camera's right/up/forward in world.
void QuatFromRows(const float R[3][3], float* q)
{
    float t = R[0][0] + R[1][1] + R[2][2];
    if (t > 0.f) {
        float s = sqrtf(t + 1.f) * 2.f;
        q[3] = 0.25f * s;
        q[0] = (R[1][2] - R[2][1]) / s;
        q[1] = (R[2][0] - R[0][2]) / s;
        q[2] = (R[0][1] - R[1][0]) / s;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        float s = sqrtf(1.f + R[0][0] - R[1][1] - R[2][2]) * 2.f;
        q[3] = (R[1][2] - R[2][1]) / s;
        q[0] = 0.25f * s;
        q[1] = (R[1][0] + R[0][1]) / s;
        q[2] = (R[2][0] + R[0][2]) / s;
    } else if (R[1][1] > R[2][2]) {
        float s = sqrtf(1.f + R[1][1] - R[0][0] - R[2][2]) * 2.f;
        q[3] = (R[2][0] - R[0][2]) / s;
        q[0] = (R[1][0] + R[0][1]) / s;
        q[1] = 0.25f * s;
        q[2] = (R[2][1] + R[1][2]) / s;
    } else {
        float s = sqrtf(1.f + R[2][2] - R[0][0] - R[1][1]) * 2.f;
        q[3] = (R[0][1] - R[1][0]) / s;
        q[0] = (R[2][0] + R[0][2]) / s;
        q[1] = (R[2][1] + R[1][2]) / s;
        q[2] = 0.25f * s;
    }
}

// Camera rows (right/up/forward in world) of a world->eye view: the columns of its 3x3.
void CamRows(const float* m, float R[3][3])
{
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) R[r][c] = m[c * 4 + r];
}

// Which convention the game's quaternion at +0x620 uses, learnt from its own values:
// 0 unknown, 1 = QuatFromRows, 2 = its conjugate, -1 = neither (leave it alone).
volatile int g_quatMode;
volatile LONG g_quatTries;

void LearnQuat(const float* view, const float* gq)
{
    float R[3][3], q[4];
    CamRows(view, R);
    QuatFromRows(R, q);
    float d1 = fabsf(q[0] * gq[0] + q[1] * gq[1] + q[2] * gq[2] + q[3] * gq[3]);
    float d2 = fabsf(-q[0] * gq[0] - q[1] * gq[1] - q[2] * gq[2] + q[3] * gq[3]);
    if (d1 > 0.999f || d2 > 0.999f) {
        g_quatMode = d1 > 0.999f ? 1 : 2;
        Log("camera quaternion convention: %s (match %.4f / %.4f)", g_quatMode == 1 ? "rows" : "conjugate", d1, d2);
    } else if (InterlockedIncrement(&g_quatTries) == 120) {
        g_quatMode = -1;
        Log("camera quaternion convention not recognised (%.3f / %.3f; game %.3f %.3f %.3f %.3f) - not updated",
            d1, d2, gq[0], gq[1], gq[2], gq[3]);
    }
}

// --- ForzaMultiCam hook -------------------------------------------------------------------
using UpdateFn = void(__fastcall*)(void* self, float dt, uint8_t a, uint8_t b);
UpdateFn o_Update;
uintptr_t volatile g_mc;                 // hooked ForzaMultiCam object
std::vector<uintptr_t> g_vtcopy;         // [COL][slot0]...
uintptr_t* g_newvt;
volatile bool g_inCockpit;              // a view that goes to the headset (the cockpit, or the chase view with chase_view=3d)
volatile bool g_inChase;                // ...and it is the game's chase camera: its own pose, no stable camera, no car search
bool g_chase3D;                          // gh6vr.ini chase_view=3d (test, 2026-11-24)
// Drone mode (2026-12-06, from FH5 - GrayHorizon: "it works amazingly well"): the game's drone (CamCopter, UI scene 'CopterHud')
// in the headset like the chase view - the game's own camera pose with the head on top; the car stays parked.
// gh6vr.ini drone_view=flat keeps it on the flat screen.
bool g_drone3D = true;
volatile bool g_flatView;
volatile bool g_fpsOsd;
volatile bool g_taaWanted;               // gh6vr.ini anti_aliasing, Ctrl+Shift+F12
float g_taaFeedback = 0.9f;
volatile float g_taaNear = 0.1f;         // gh6vr.ini taa_near: near plane of FH6's reverse-Z projection (unverified)
volatile bool g_syncCopies = true;       // gh6vr.ini sync_copies (bring-up): update the float/vector/quaternion copies too
volatile LONG g_stereoTotal;
volatile LONG g_updates, g_stereoFrames;
// CPU report (2026-10-03, city frame-rate below 72/s with the GPU at 70-87%): the camera update
// runs on FH6's game thread, so its interval is the game-thread frame time
volatile DWORD g_gameTid;
volatile ULONGLONG g_lastUpdateMs;         // tick of the last camera update (FH6 stops them in the pause menu)
double g_updMsSum, g_updMsMax;
LONG g_updN;
volatile float g_gameFov;                // radians, as the game computed it (last frame)
// camera probe (FH6 bring-up): the game's own camera values, right after its Update, before
// any of our writes - checks the FH5 offsets the stereo writes rely on (logged in the report)
struct CamProbe { float view[16], fpos[4], fwd[4], up[4], quat[4], fov, aspect; double dpos[3]; int cockpit; };
CamProbe g_probe;
volatile LONG g_probeSeq;
float g_fovLimitV;                       // gh6vr.ini fov_limit: cap on the vertical FOV we set (radians, 0 = none; diagnostics)
volatile float g_gameAspect;             // as the game set it (last frame)
float g_cullAspect;                      // gh6vr.ini cull_aspect: camera aspect we hand the game in per-eye mode (0 = the mod's own)
volatile float g_aspectWritten;          // the aspect last written to the game camera (0 = none)
volatile bool g_menuOpen;   // pause menu / map seen (flat screen)
EyeRender g_frameEye{-1};


// --- stable cockpit camera (ported from FH4, F12) --------------------------------------------
// FH6's cockpit camera simulates the driver's head: it bobs, leans with g-forces and jolts on
// impacts. In VR the real head (and a motion rig) already do that. With the stable camera on,
// the eye is re-derived from the player car's body transform: the game camera's pose relative
// to the car is low-passed over several seconds (keeps the seat position and slow changes,
// drops the wobble), yaw and roll relative to the car are pinned to 0, then head tracking is
// applied on top as usual.
// FH6 keeps the car's world matrix in data buffers, not a named object (2026-09-30), so the car
// is found by behaviour: a heap scan (worker thread) lists 4x4 matrices within 3 m of the eye;
// the game thread then keeps the one that holds the eye at a constant offset (sd < 3 cm) while
// the car travels >= 1.5 m. Lost (car change, reset, travel) -> searched again.
constexpr float kStableTau = 6.f;          // seconds, eye position in the car
constexpr float kStableRotTau = 20.f;      // seconds, eye pitch (yaw and roll are pinned to the car)
constexpr DWORD kStableDelayMs = 3000;      // a new car lock drives the camera after this (FH6 crash, see Hook_Update)
volatile bool g_stableCam = true;          // gh6vr.ini stable_camera, F12
bool g_noWheel3D;                           // gh6vr.ini no_wheel_view=3d: the driver view without the wheel stays in 3D

constexpr int kCarCand = 256;
uintptr_t g_presNext[32];                   // worker -> game thread: presentation object matrices
volatile LONG g_presReady;                  // > 0: g_presNext holds this many; -1: none found
volatile bool g_carViaPres;                 // the lock is a presentation object
volatile LONG g_presRejects;                // presentation objects found but none had the eye in it, in a row
uintptr_t g_candNext[kCarCand];            // worker -> game thread
volatile LONG g_candReady;                 // > 0: g_candNext holds this many
volatile bool g_carScanReq = true;
volatile double g_scanEye[3];              // game eye (before the head pose) for the worker's scan
volatile float g_scanFwd[3];               // game camera forward (world): the car faces about the same way
uintptr_t volatile g_car;                  // verified car matrix (float4x4: rows right/up/forward, pos)
volatile LONG g_carFinds, g_carLosses;
float g_carX[16];                          // the car matrix this frame (game thread)
// Several presentation objects with the eye inside them: cars spawned on top of each other (a house
// in online free roam puts other players' cars right through yours). The nearest is locked for now
// and all of them are watched; once anything moves only the player's own car keeps the eye where it
// was, the others are dropped, and the lock moves on if it was one of them (2026-10-21).
constexpr int kAmbigMax = 16;
constexpr float kAmbigDrop = 0.10f;        // m the eye may move in a watched car beyond the steadiest one before it is dropped
constexpr double kAmbigTravel = 30.0;      // m: still several after this much driving - they move as one, stop watching
struct AmbigCand { uintptr_t a; float o0[3]; };
AmbigCand g_amb[kAmbigMax];
int g_ambN;                                // >= 2: the lock is provisional (game thread)
double g_ambEye0[3];                       // world eye when the watch started
// gh6vr.ini stable_debug_pick (testing): 1 = lock the farthest candidate first, 2 = the normal pick; both search again 15 s into every lock while parked, so parking next to
// a car is enough
int g_stableDebugPick;

bool ReadCarMatrix(uintptr_t a, float* X)
{
    if (!SafeRead(reinterpret_cast<void*>(a), X, 64)) return false;
    if (X[15] != 1.f || X[3] != 0.f || X[7] != 0.f || X[11] != 0.f) return false;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            float d = X[i * 4] * X[j * 4] + X[i * 4 + 1] * X[j * 4 + 1] + X[i * 4 + 2] * X[j * 4 + 2];
            if (fabsf(d - (i == j ? 1.f : 0.f)) > 0.01f) return false;
        }
    // right-handed rows as the camera's (det > 0)
    float det = X[0] * (X[5] * X[10] - X[6] * X[9]) - X[1] * (X[4] * X[10] - X[6] * X[8]) +
                X[2] * (X[4] * X[9] - X[5] * X[8]);
    return det > 0.9f;
}

void EyeInCar(const float* X, const double* eye, float* o)
{
    for (int j = 0; j < 3; j++)
        o[j] = float((eye[0] - X[12]) * X[j * 4] + (eye[1] - X[13]) * X[j * 4 + 1] + (eye[2] - X[14]) * X[j * 4 + 2]);
}

// Worker thread: matrices within 3 m of the eye (16-byte aligned, w row 0 0 0 1).
// Worker thread: car presentation objects (vtables) whose matrix is within 3 m of the eye.
int ScanCarPresentation(const double* eye, uintptr_t* out, int max, double radius = 3.0)
{
    int n = 0;
    const uintptr_t v0 = g_vtCarPres0, v1 = g_vtCarPres1;
    if (!v0) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull && n < max; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* q = static_cast<const uintptr_t*>(mbi.BaseAddress);
        size_t cnt = mbi.RegionSize / 8;
        __try {
            for (size_t i = 0; i + 14 <= cnt && n < max; i += 2) {   // 16-byte aligned objects
                if (q[i] != v0 || q[i + 2] != v1) continue;
                const float* X = reinterpret_cast<const float*>(q + i + 6);
                // against the eye as it is NOW: the scan takes a few hundred ms, and at 60 m/s the eye it
                // started with was 15 m back by the time it reached the player's car (log 2026-10-21)
                double ex = g_scanEye[0], ey = g_scanEye[1], ez = g_scanEye[2];
                if (ex == 0 && ey == 0 && ez == 0) ex = eye[0], ey = eye[1], ez = eye[2];
                if (fabs(X[12] - ex) > radius || fabs(X[13] - ey) > radius || fabs(X[14] - ez) > radius) continue;
                out[n++] = reinterpret_cast<uintptr_t>(q + i + 6);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return n;
}

// Other cars (motion vectors for the upscaler): every car presentation object within 400 m of the eye.
constexpr int kOcList = 96;
uintptr_t g_ocList[kOcList];               // matrix addresses (worker writes, game thread reads; under g_ocLock)
int g_ocListN;
SRWLOCK g_ocLock = SRWLOCK_INIT;
volatile LONG g_ocTracked, g_ocSent;       // report
#ifndef GH_OC_SCAN_DEFAULT
#define GH_OC_SCAN_DEFAULT 1
#endif
// gh6vr.ini other_cars_scan=0: no memory scan for the other cars (their motion vectors for the upscaler go too).
// Issue #15 (2026-11-05): the scan walks all of the game's memory every 2 s and ran ~40% of a core on an i7-12700KF.
bool g_ocScan = GH_OC_SCAN_DEFAULT != 0;

#define GH_OC_ALIGN 16
#include "ghocscan.inc"   // the other-cars scan (shared)
#define GH_CPU_IN3D (g_frameEye.eye >= 0 && !g_menuOpen && !g_flatView)   // driving in 3D (ghcpu.inc notes only then)
#include "ghcpu.inc"      // which cores the busy threads run on (shared)

// Game thread, each stereo frame: the nearest other cars go into the frame record.
volatile bool g_menuIn3D;     // a menu is up and shown in 3D (UiSceneFlat, the last answer)
volatile bool g_drivingCam;   // the camera is a driving one (not only made 3D by the menu)
void SendOtherCars(const double* camPos, const float* rot)
{
    uintptr_t list[kOcList];
    int n = 0;
    // a 3D menu with no driving camera behind it - Forzavista (also with a menu over it), showrooms (FH4, GrayHorizon 2026-12-10:
    // the white box's lines tore - the warp moved "other car" regions by their own motion; FH5 / FH6 tore now and then
    // too): no other cars, the whole picture as world. A popup over driving keeps them.
    bool showroom = g_menuIn3D && !g_drivingCam;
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
    const uintptr_t own = g_car, v0 = g_vtCarPres0, v1 = g_vtCarPres1;
    const bool haveOwnX = g_car != 0;   // g_carX holds the player's car this frame
    for (int i = 0; i < n; i++) {
        uintptr_t a = list[i];
        if (a == own) continue;
        struct { uintptr_t vt0, pad0, vt1, pad1[3]; float X[16]; } o;
        if (!SafeRead(reinterpret_cast<void*>(a - 0x30), &o, sizeof(o)) || o.vt0 != v0 || o.vt1 != v1) continue;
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

int ScanCarCandidates(const double* eye, const float* fwd, uintptr_t* out, int max)
{
    int n = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull && n < max; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* f = static_cast<const float*>(mbi.BaseAddress);
        size_t cnt = mbi.RegionSize / 4;
        __try {
            for (size_t i = 0; i + 16 <= cnt && n < max; i += 4) {
                if (f[i + 15] != 1.f || f[i + 3] != 0.f || f[i + 7] != 0.f || f[i + 11] != 0.f) continue;
                if (fabs(f[i + 12] - eye[0]) > 3.0 || fabs(f[i + 13] - eye[1]) > 3.0 || fabs(f[i + 14] - eye[2]) > 3.0)
                    continue;
                float X[16];
                uintptr_t addr = reinterpret_cast<uintptr_t>(f + i);
                if (ReadCarMatrix(addr, X) && X[8] * fwd[0] + X[9] * fwd[1] + X[10] * fwd[2] > 0.7f) out[n++] = addr;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return n;
}

// Game thread: verify candidates by behaviour, then keep the winner.
struct CandStat { uintptr_t a; double s[3], ss[3]; int n; bool dead; };
CandStat g_cs[kCarCand];
int g_csN;
double g_csStartEye[3];
int g_csFrames;

bool g_carFresh;                          // a new lock: the tracker starts over (no jump from the last car)

uintptr_t FindCameraDirector(uintptr_t mc, uintptr_t imgHi)
{
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* q = static_cast<const uintptr_t*>(mbi.BaseAddress);
        size_t cnt = mbi.RegionSize / 8;
        __try {
            for (size_t i = 0x15; i + 0x20 < cnt; i++) {   // field +0xA8 = qword 0x15
                if (q[i] != mc) continue;
                const uintptr_t* d = q + i - 0x15;
                uintptr_t pc = d[0xF0 / 8], vt0 = d[0], pcvt = 0;
                if (vt0 < g_base || vt0 >= imgHi || !pc) continue;
                if (!SafeRead(reinterpret_cast<void*>(pc), &pcvt, 8) || pcvt < g_base || pcvt >= imgHi) continue;
                // FH6: other objects also point at the multicam at +0xA8 with a big object at +0xF0
                // (2026-10-03 09:57: "director" vtable exe+0xa7d9a70 -> exe+0x6dfe6d8, 79 slots, found
                // first and retried forever: no per-eye projection, both eyes angled). Only the
                // resolver's presentation camera vtable counts; keep scanning past look-alikes.
                if (g_vtPresCam && pcvt != g_vtPresCam) {
                    static int skipped;
                    if (skipped++ < 4)
                        Log("presentation camera: skipping look-alike %p (+0xF0 vtable exe+0x%llx, not exe+0x%llx)", (void*)d,
                            (unsigned long long)(pcvt - g_base), (unsigned long long)(g_vtPresCam - g_base));
                    continue;
                }
                // the push calls slots up to 0x220 on it, and it lives on the heap (a static
                // 26-slot placeholder inside the exe was picked first, 19:39)
                size_t ns = 0;
                uintptr_t sv;
                while (ns < 400 && SafeRead(reinterpret_cast<uintptr_t*>(pcvt) + ns, &sv, 8) && sv >= g_base && sv < imgHi) ns++;
                bool heap = pc < g_base || pc >= imgHi;
                static int logged;
                if (logged++ < 12)
                    Log("presentation camera: candidate director %p (vtable exe+0x%llx) +0xF0 -> %p (vtable exe+0x%llx, %zu slots%s)",
                        (void*)d, (unsigned long long)(vt0 - g_base), (void*)pc, (unsigned long long)(pcvt - g_base), ns,
                        heap ? "" : ", inside the exe");
                if (!heap || ns < 70) continue;
                return reinterpret_cast<uintptr_t>(d);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return 0;
}


// --- presentation camera: per-eye frustum + temporal AA jitter ---------------------------------
// FH5 pushes the camera to the renderer once per frame (FH5 exe+0x59A570) through a "camera
// director" (+0xA8 = our ForzaMultiCam, +0xF0 = the presentation camera, FH5 vtable exe+0x68D8388)
// with FH4's setter layout (found 2026-10-02 by caller census + census of the camera):
//   0x68  InitPerspectiveCamera(int)   - the game builds its symmetric projection
//   0x80  SetFOV, 0x98 SetAspectRatio, 0x188 view, 0x1E8 SetZClip(near, far)
//   0x1A0 SetProjectionTransform (normal depth), 0x1A8 SetReverseDepthProjectionTransform
// Each setter queues a plain copy for the render side, so right after the game's
// InitPerspectiveCamera we queue our own matrices (FH4's per-eye trick): the eye's exact
// off-centre frustum (per_eye=1) and/or a sub-pixel Halton jitter for our TAA (taa_jitter=1).
// The camera object gets a private vtable copy - data only, no game code patched.
constexpr size_t PC_SLOT_INIT_PERSP = 0x68 / 8, PC_SLOT_PROJ_T = 0x1A0 / 8, PC_SLOT_PROJ_REV = 0x1A8 / 8,
                 PC_SLOT_ZCLIP = 0x1E8 / 8;
using PcInitFn = void(__fastcall*)(void* self, int arg);
using PcMatFn = void(__fastcall*)(void* self, const float* m);
using PcZClipFn = void(__fastcall*)(void* self, float n, float f);
PcInitFn o_PcInit;
PcMatFn o_PcProjT, o_PcProjRev;
PcZClipFn o_PcZClip;
uintptr_t g_pcObj;                 // the hooked presentation camera
std::vector<uintptr_t> g_pcVtCopy;
volatile float g_pcNear = 0.1f, g_pcFar = 10000.f;
volatile float g_nearClip = 0.f;     // gh6vr.ini near_clip: default the game's own with depth_clamp, else 1 cm (HookBody_PcZClip)
volatile LONG g_pcFrames;          // matrices queued (per-eye / jitter), for the log
bool g_taaJitter;                  // gh6vr.ini taa_jitter

float Halton(int i, int b)
{
    float f = 1.f, r = 0.f;
    for (; i > 0; i /= b) {
        f /= float(b);
        r += f * float(i % b);
    }
    return r;
}

// near_clip (gh6vr.ini, metres, re-read every 5 s): the camera's near plane in VR. The game's 0.20 m sliced the car body off
// when the head came close to a pillar or the door; 0.01 m showed no flicker anywhere (GrayHorizon, 2026-11-07, FH3 / FH4 first).
// Set where the game sets it, so everything that reads depth agrees. 0 = the game's own.
// 2026-11-17: 1 cm cost far depth precision (shadow stripes on distant rock, FH5); with depth_clamp (ghdepthclamp.inc) the
// car body is clamped instead of sliced, so the default is then the game's own near plane.
__declspec(noinline) void __fastcall HookBody_PcZClip(void* self, float n, float f)
{
    if (reinterpret_cast<uintptr_t>(self) == g_pcObj && g_xrEnabled && g_frameEye.eye >= 0) {
        float nc = g_nearClip;
        if (nc > 0.005f && nc < n) n = nc;
    }
    if (reinterpret_cast<uintptr_t>(self) == g_pcObj && n > 0.f && f > n) g_pcNear = n, g_pcFar = f;
    o_PcZClip(self, n, f);
}

void __fastcall Hook_PcZClip(void* self, float n, float f)
{
    static GhStackSlot slot = {"PcZClip", kGhStackNeed};
    if (GhStackLow(slot)) return o_PcZClip(self, n, f);
    return HookBody_PcZClip(self, n, f);
}

// eye split: this frame's eye position left out of the multicam (game thread, see QueueEyeSplit). Dx / Dz stay 0 unless
// mark_fix is on.
volatile float g_eyeSplitDy, g_eyeSplitDx, g_eyeSplitDz;
// mark_fix (default on, 2026-11-11): tyre marks and the racing line are drawn displaced by (multicam position - the game's
// own camera position), so with the eye in the multicam they followed the head sideways and sat a little below the road
// (each eye's half of the eye spacing). On: the multicam keeps the game camera's WHOLE position and the render camera
// gets the whole eye offset. 0 = the height only, as before.
volatile bool g_markFix = true;
void QueueEyeSplit(void* self);
void QueueEyeTag(void* self, const EyeRender& e);

__declspec(noinline) void __fastcall HookPost_PcInit(void* self, int arg)
{
    bool dlss = DlssActive();             // the upscaler always needs the jitter
    bool jitter = (g_taaJitter && g_taaWanted) || dlss;
    if (reinterpret_cast<uintptr_t>(self) != g_pcObj || !(g_perEye || jitter) || g_frameEye.eye < 0) return;
    const EyeRender& e = g_frameEye;
    float n = g_pcNear, f = g_pcFar;
    float w = e.tanL + e.tanR, h = e.tanU + e.tanD;
    // D3D row vectors, w_clip = z; the off-centre terms sit in row 2
    alignas(16) float P[16] = {};
    P[0] = 2.f / w;
    P[5] = 2.f / h;
    P[8] = (e.tanL - e.tanR) / w;
    P[9] = (e.tanD - e.tanU) / h;
    if (jitter) {
        static int seq[2];
        int i = (seq[e.eye & 1]++ % (dlss ? 32 : 8)) + 1;   // the upscaler wants more phases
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
    N[10] = f / (f - n);   // normal depth
    N[14] = -n * f / (f - n);
    P[14] = n;             // reverse depth, infinite far (what FH6 renders with)
    o_PcProjT(self, N);
    o_PcProjRev(self, P);
    InterlockedIncrement(&g_pcFrames);
    if (g_eyeSplitDy != 0.f) QueueEyeSplit(self);
    QueueEyeTag(self, e);
}

void __fastcall Hook_PcInit(void* self, int arg)
{
    o_PcInit(self, arg);   // the driver with only this small frame under it
    static GhStackSlot slot = {"PcInit", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_PcInit(self, arg);
}

// --- render camera: the zoom factor behind the game's detail distances --------------------------
// The scene set-up asks the render camera (presentation camera + 8) for its zoom relative to a 60 deg view,
// tan(ref / 2) / tan(fov / 2) (vtable slot 0x90, FOV in degrees at +0x1C4), and scales detail distances by it.
// At the headset's 115 deg that is 0.37 against 1.18 on the monitor: other cars went to their simple, dithered
// models about three times closer (2026-10-07; held at 1.18 from outside the game they kept their detail).
// The camera gets a private vtable copy whose zoom method answers for detail_fov instead - data only.
constexpr size_t RC_SLOT_ZOOM = 0x90 / 8, RC_FOV_DEG = 0x1C4;
using RcZoomFn = float(__fastcall*)(void* self, float refDeg);
RcZoomFn o_RcZoom;
uintptr_t g_rcObj, g_rcVtOrig;
std::vector<uintptr_t> g_rcVtCopy;
float g_detailFovDeg = -1.f;       // gh6vr.ini detail_fov: -1 = auto (the game's own FOV for the view), 0 = off, else degrees
volatile LONG g_rcZoomCalls;
volatile float g_rcZoomLast, g_rcZoomGame;

// --- weather particles: the previous view (FH4's snow_fix, found for FH6 2026-11-22) -----------------------------
// PopcornFX particles (snow, rain) are stretched by the camera's turn since the previous frame. The previous view
// comes from a per-view-id std::unordered_map inside Particles::ParticlesMediumPopcorn (object +0x90: head pointer
// +0x98, node = next, prev, id +0x10, 4x4 view +0x20). In canted VR the previous frame is the other eye (~22 deg):
// every flake becomes a streak. Pinning the node proved it feeds ParticleConstantParameterVS +0x100 (prev view).
// Fix as in FH4: per node keep the views the game stored; for a view alternating between two directions write the
// coming eye's own last view, moved on half a step (snow_fix=1), or as is (snow_fix=2); 0 = off. Live ini key.
constexpr size_t POPC_MAP_HEAD = 0x98, POPC_MAP_MASK = 0xC0;
extern uintptr_t g_ctrlPopcorn;
uintptr_t volatile g_popcorn, g_popcornVt; // the object (control block + 0x10) and its own vtable
volatile LONG g_snowFix = 1;               // gh6vr.ini snow_fix
volatile LONG g_snowBusy, g_snowWrites, g_snowCuts, g_snowFrames;

struct SnowView {
    uintptr_t node;
    unsigned key;
    int have;
    float h[4][16];
    float wrote[16];
};

void SnowFix()
{
    uintptr_t pm = g_popcorn;
    LONG mode = g_snowFix;
    if (!pm || !mode || !g_xrEnabled || InterlockedExchange(&g_snowBusy, 1)) return;
    __try {
        if (*reinterpret_cast<uintptr_t*>(pm) != g_popcornVt || *reinterpret_cast<uintptr_t*>(pm - 0x10) != g_ctrlPopcorn) {
            g_popcorn = 0;
        } else {
            static SnowView sv[4];
            uintptr_t head = *reinterpret_cast<uintptr_t*>(pm + POPC_MAP_HEAD);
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
        g_popcorn = 0;
    }
    InterlockedExchange(&g_snowBusy, 0);
}

// --- the cinematic camera's black bars (2026-12-29) -------------------------------------------------------------------
// GrayHorizon: a black bar at the top (and one at the bottom) whenever the cinematic camera is on. They are not drawn over the
// picture: the game renders only the part between them. CinematicGameCamera holds the edges in screen coordinates (left,
// top, right, bottom: -2 -0.75 2 0.75, sliding in; -1.1 / 1.1 = no bars) and hands them out through a virtual getter
// (Steam: slot 33, +0x3B0). That one object gets a copy of its vtable (as RenderCamHookCheck) with our getter: in 3D the
// top and bottom are never nearer than the picture's edge. The slot is found by the getter's code and the values it reads.
bool g_cineFullOn = true;    // gh6vr.ini cine_fullheight (0 = keep the bars)
volatile bool g_cineFull;    // that camera is on, in 3D
std::vector<uintptr_t> g_cineVtCopy;
uintptr_t g_cineVtOrig;
uint32_t g_cineBarOff;
volatile LONG g_cineBarCut;
float* __fastcall Hook_CineBars(void* self, float* out)
{
    memcpy(out, static_cast<uint8_t*>(self) + g_cineBarOff, 16);
    if (g_cineFull && (out[1] > -1.f || out[3] < 1.f)) {
        if (out[1] > -1.1f) out[1] = -1.1f;
        if (out[3] < 1.1f) out[3] = 1.1f;
        if (InterlockedIncrement(&g_cineBarCut) == 1) Log("cinematic bars: the game's bars kept outside the picture");
    }
    return out;
}

void CineBarsHook(uintptr_t cam, uintptr_t v)   // v: its own vtable
{
    uintptr_t now = 0;
    if (!cam || !SafeRead(reinterpret_cast<void*>(cam), &now, 8)) return;
    if (!g_cineVtCopy.empty() && now == reinterpret_cast<uintptr_t>(&g_cineVtCopy[1])) return;   // already ours
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uintptr_t imgHi = g_base + nt->OptionalHeader.SizeOfImage;
    static uintptr_t bad;
    if (now != v || v == bad || v < g_base || v >= imgHi) return;
    auto* vt = reinterpret_cast<uintptr_t*>(v);
    if (g_cineVtCopy.empty()) {   // (once: a live object points into the copy, so it is never made again)
        size_t n = 0, slot = 0;
        uint32_t off = 0;
        while (n < 200 && vt[n] >= g_base && vt[n] < imgHi && InText(vt[n])) n++;
        for (size_t i = 0; i < n && !slot; i++) {
            // movups xmm0,[rcx+off] / mov rax,rdx / movaps [rdx],xmm0 / ret
            unsigned char c[14] = {};
            static const unsigned char tail[] = {0x48, 0x8B, 0xC2, 0x0F, 0x29, 0x02, 0xC3};
            float e[4] = {};
            if (!SafeRead(reinterpret_cast<void*>(vt[i]), c, sizeof(c)) || c[0] != 0x0F || c[1] != 0x10 || c[2] != 0x81 || memcmp(c + 7, tail, 7)) continue;
            memcpy(&off, c + 3, 4);
            if (off > 0x2000 || !SafeRead(reinterpret_cast<void*>(cam + off), e, sizeof(e))) continue;
            if (e[0] <= -1.f && e[0] > -10.f && fabsf(e[0] + e[2]) < 0.01f && e[1] < -0.3f && e[1] > -10.f && fabsf(e[1] + e[3]) < 0.01f) slot = i;
        }
        if (!slot) {
            static int tries;   // (a camera just made may not have its values yet)
            if (++tries < 600) return;
            bad = v;
            Log("cinematic bars: vtable exe+0x%llx: no border getter found (%zu slots) - the bars stay", (unsigned long long)(v - g_base), n);
            return;
        }
        g_cineBarOff = off;
        g_cineVtCopy.assign(vt - 1, vt + n);
        g_cineVtCopy[1 + slot] = reinterpret_cast<uintptr_t>(&Hook_CineBars);
        g_cineVtOrig = v;
        Log("cinematic bars: border getter found (slot %zu, +0x%x, %zu slots) - cine_fullheight=0 keeps the bars", slot, off, n);
    } else if (v != g_cineVtOrig) return;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(cam), LONG64(reinterpret_cast<uintptr_t>(&g_cineVtCopy[1])));
}

// Heap scan for the ParticlesMediumPopcorn control block; the map must look like an MSVC unordered_map
// (head sentinel linked both ways, bucket mask 2^n-1).
uintptr_t FindPopcorn()
{
    if (!g_ctrlPopcorn) return 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* q = static_cast<uintptr_t*>(mbi.BaseAddress);
        size_t n = mbi.RegionSize / 8;
        __try {
            for (size_t i = 0; i + 2 + POPC_MAP_MASK / 8 < n; i++) {
                if (q[i] != g_ctrlPopcorn || !InRdata(q[i + 2])) continue;
                uintptr_t obj = reinterpret_cast<uintptr_t>(&q[i + 2]), head = 0, nx = 0, pv = 0, mask = 0;
                if (!SafeRead(reinterpret_cast<void*>(obj + POPC_MAP_HEAD), &head, 8) || head < 0x10000 ||
                    !SafeRead(reinterpret_cast<void*>(head), &nx, 8) || !SafeRead(reinterpret_cast<void*>(head + 8), &pv, 8) ||
                    !SafeRead(reinterpret_cast<void*>(obj + POPC_MAP_MASK), &mask, 8) || !nx || !pv || (mask & (mask + 1)) || mask > 0xFFFF) {
                    Log("weather particles: ParticlesMediumPopcorn %p: map layout not as expected - snow_fix unavailable", (void*)obj);
                    continue;
                }
                g_popcornVt = q[i + 2];
                return obj;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return 0;
}

__declspec(noinline) float __fastcall HookBody_RcZoom(void* self, float refDeg)
{
    float z = o_RcZoom(self, refDeg);
    SnowFix();
    if (g_detailFovDeg == 0.f || !g_xrEnabled || g_frameEye.eye < 0) return z;
    float own = *reinterpret_cast<float*>(static_cast<uint8_t*>(self) + RC_FOV_DEG);
    float want = g_detailFovDeg > 0.f ? g_detailFovDeg : g_gameFov * 57.29578f;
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

void RenderCamHookCheck(uintptr_t pc)
{
    uintptr_t rc = 0, v = 0;
    if (!SafeRead(reinterpret_cast<void*>(pc + 8), &rc, 8) || rc < 0x10000 || !SafeRead(reinterpret_cast<void*>(rc), &v, 8)) return;
    if (!g_rcVtCopy.empty() && v == reinterpret_cast<uintptr_t>(&g_rcVtCopy[1])) return;   // already ours
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uintptr_t imgHi = g_base + nt->OptionalHeader.SizeOfImage;
    static uintptr_t warned;
    // the zoom method by its shape: sub rsp,48 / movaps [rsp+20],xmm8 / xorps xmm0,xmm0 / movss xmm8,[rcx+1C4]
    static const unsigned char sig[] = {0x48, 0x83, 0xEC, 0x48, 0x44, 0x0F, 0x29, 0x44, 0x24, 0x20, 0x0F, 0x57, 0xC0,
                                        0xF3, 0x44, 0x0F, 0x10, 0x81, 0xC4, 0x01, 0x00, 0x00};
    unsigned char code[sizeof(sig)] = {};
    uintptr_t fn = 0;
    bool ok = v >= g_base && v < imgHi && SafeRead(reinterpret_cast<void*>(v + RC_SLOT_ZOOM * 8), &fn, 8) && InText(fn)
              && SafeRead(reinterpret_cast<void*>(fn), code, sizeof(code)) && !memcmp(code, sig, sizeof(sig));
    if (!ok) {
        if (warned != rc) {
            warned = rc;
            Log("render camera %p: vtable exe+0x%llx / zoom method not as expected - detail_fov unavailable", (void*)rc,
                (unsigned long long)(v - g_base));
        }
        return;
    }
    auto* vt = reinterpret_cast<uintptr_t*>(v);
    if (g_rcVtCopy.empty() || g_rcVtOrig != v) {
        size_t n = 0;
        while (n < 400 && vt[n] >= g_base && vt[n] < imgHi) n++;
        g_rcVtCopy.assign(vt - 1, vt + n);
        g_rcVtOrig = v;
        o_RcZoom = reinterpret_cast<RcZoomFn>(fn);
        g_rcVtCopy[1 + RC_SLOT_ZOOM] = reinterpret_cast<uintptr_t>(&Hook_RcZoom);
    }
    g_rcObj = rc;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(rc), LONG64(reinterpret_cast<uintptr_t>(&g_rcVtCopy[1])));
    Log("render camera %p hooked (vtable exe+0x%llx, %zu slots): detail distances for %s", (void*)rc, (unsigned long long)(v - g_base),
        g_rcVtCopy.size() - 1, g_detailFovDeg == 0.f ? "the headset's FOV (detail_fov=0)" : g_detailFovDeg > 0.f ? "detail_fov degrees" : "the game's own FOV (detail_fov=auto)");
}

// --- eye height split: tyre marks (ported from FH5, 2026-10-25) --------------------------------
// FH5 and FH6 drop the tyre marks (and other ground decals) once the eye is ~4-5 cm under the game camera's own height -
// a seat set lower, or looking down (neck pivot). The game decides that from the multicam position, the picture is drawn
// from the render camera's own copy (double at +0x130, the view at +0x20, its inverse at +0xE0 with the position in row 3).
// So the multicam keeps the game's height and a render command moves the render camera alone by the rest (FH5: fixed,
// GrayHorizon 2026-10-24; FH6: fixed, 2026-10-25). The command goes through the game's own queue, as the presentation camera's setters do; its pieces
// (allocator, alloc, command vtable + size, queue) are read from one of those setters, SetViewVolume (slot 0xA8):
//   call allocator(proxy) / mov edx, size / call alloc / lea rcx, [command vtable] / ... / call queue
// where proxy = camera - 0x10 and the target (render camera) = [camera + 8].
constexpr size_t PC_SLOT_VIEW_VOLUME = 0xA8 / 8, RC_POS_D = 0x130, RC_VIEW = 0x20, RC_INV = 0xE0;
uintptr_t g_cmdAllocator, g_cmdAlloc, g_cmdQueue, g_cmdVt;
unsigned g_cmdSize;
struct EyeSplitCmd { float dy; double pos[3]; float dx, dz; float tol; };   // per queued command: the move, the multicam position, the match tolerance
EyeSplitCmd g_splitRing[64];
volatile double g_splitPosD[3];    // the multicam position this frame (game thread)
volatile LONG g_splitSeq, g_splitRuns, g_splitSkipped;
volatile float g_splitGapMax;   // largest render camera - multicam gap among the frames moved (per 720 frames)

void FindCmdQueue(const uintptr_t* vt)
{
    uintptr_t fn = vt[PC_SLOT_VIEW_VOLUME];
    unsigned char b[0x100];
    if (!InText(fn) || !SafeRead(reinterpret_cast<void*>(fn), b, sizeof(b))) return;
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
    bool ok = nc == 3 && InText(calls[0]) && InText(calls[1]) && InText(calls[2]) && size >= 0x10 && size <= 0x100 && lea &&
              SafeRead(reinterpret_cast<void*>(lea), &dtor, 8) && InText(dtor);
    if (!ok) {
        Log("eye split: the camera's view-volume setter (exe+0x%llx) is not as expected (%d calls, size 0x%x) - eye split off",
            (unsigned long long)(fn - g_base), nc, size);
        return;
    }
    g_cmdAllocator = calls[0], g_cmdAlloc = calls[1], g_cmdQueue = calls[2], g_cmdVt = lea, g_cmdSize = size;
    Log("eye split: render command queue found (allocator exe+0x%llx, alloc exe+0x%llx, queue exe+0x%llx, command exe+0x%llx size 0x%x)",
        (unsigned long long)(calls[0] - g_base), (unsigned long long)(calls[1] - g_base), (unsigned long long)(calls[2] - g_base),
        (unsigned long long)(lea - g_base), size);
}

void EyeSplitHandler(void* cam, void* cmd)   // render thread, called by the game's queue
{
    auto* c = reinterpret_cast<uint8_t*>(cam);
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(c);
    const EyeSplitCmd& sc = g_splitRing[*reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(cmd) + 8) & 63];
    float dy = sc.dy;
    if (vt != g_rcVtOrig && (g_rcVtCopy.empty() || vt != reinterpret_cast<uintptr_t>(&g_rcVtCopy[1]))) {
        InterlockedIncrement(&g_splitSkipped);
        return;
    }
    float* view = reinterpret_cast<float*>(c + RC_VIEW);
    float* inv = reinterpret_cast<float*>(c + RC_INV);
    double* rp = reinterpret_cast<double*>(c + RC_POS_D);
    // a view the game did not send again (repeat frames) already carries the move
    static float shifted[16];
    static uint8_t* shiftedCam;
    if (shiftedCam == c && !memcmp(view, shifted, sizeof(shifted))) return;
    // only the camera FH5 showed: its position copies where the multicam put the game camera
    const double* p = sc.pos;
    // Tolerance (2026-12-11, Discord: "mono VR and then back" at top speed in the Jesko, Valkyrie and F80, never in the
    // Elemento): the render camera is about a frame off the multicam position queued with this command, and at ~470 km/h
    // and 60 fps a frame is 2.2 m - past the fixed 2 m, so those frames kept the centre camera (no eye offset: flat).
    // 2 m plus two frames' travel of the multicam (QueueEyeSplit), so other cameras far off are still left alone.
    const double tol = sc.tol > 2.f ? sc.tol : 2.0;
    bool match = true;
    double gap = 0;
    for (int k = 0; k < 3; k++) {
        match &= fabs(rp[k] - p[k]) < tol && fabs(inv[12 + k] - p[k]) < tol;
        gap = fabs(rp[k] - p[k]) > gap ? fabs(rp[k] - p[k]) : gap;
        gap = fabs(inv[12 + k] - p[k]) > gap ? fabs(inv[12 + k] - p[k]) : gap;   // (the inverse is the one a frame behind)
    }
    if (match && gap > g_splitGapMax) g_splitGapMax = float(gap);
    if (!match) {
        static LONG said;
        if (InterlockedIncrement(&said) <= 3)
            Log("eye split: render camera %p position %.3f %.3f %.3f / %.3f %.3f %.3f is not the multicam's %.3f %.3f %.3f - left alone",
                cam, rp[0], rp[1], rp[2], inv[12], inv[13], inv[14], p[0], p[1], p[2]);
        InterlockedIncrement(&g_splitSkipped);
        return;
    }
    // The view's translation moves with the view's OWN rotation. The inverse matrix here is still the frame before's -
    // the other eye's, turned by twice the cant - and moving a sideways / forward offset with it put the tyre marks and
    // the racing line (which use this translation; the world uses the double position) at a different depth per eye:
    // they floated about a foot over the road (measured 2026-11-11: 11 - 17 px between the eyes, 0 with this).
    for (int j = 0; j < 3; j++) view[12 + j] -= sc.dx * view[j] + dy * view[4 + j] + sc.dz * view[8 + j];
    inv[12] += sc.dx;
    inv[13] += dy;
    inv[14] += sc.dz;
    rp[0] += sc.dx;
    rp[1] += dy;
    rp[2] += sc.dz;
    memcpy(shifted, view, sizeof(shifted));
    shiftedCam = c;
    InterlockedIncrement(&g_splitRuns);
    static LONG said;
    if (InterlockedIncrement(&said) <= 2)
        Log("eye split: render camera moved %+.3f %+.3f %+.3f m (the game camera keeps its %s)", sc.dx, dy, sc.dz, g_markFix ? "position" : "height");
}

void QueueEyeSplit(void* self)
{
    if (!g_cmdQueue) return;
    auto* s8 = reinterpret_cast<uint8_t*>(self);
    void* proxy = s8 - 0x10;
    void* target = *reinterpret_cast<void**>(s8 + 8);
    if (!target) return;
    LONG seq = InterlockedIncrement(&g_splitSeq);
    int i = int(seq) & 63;
    if (seq % 720 == 0)
    {
        float gm = g_splitGapMax;
        g_splitGapMax = 0.f;
        Log("eye split: %ld render cameras moved, %ld left alone (per 720 frames; largest camera gap %.2f m)", InterlockedExchange(&g_splitRuns, 0),
            InterlockedExchange(&g_splitSkipped, 0), gm);
    }
    g_splitRing[i].dy = g_eyeSplitDy;
    g_splitRing[i].dx = g_eyeSplitDx;
    g_splitRing[i].dz = g_eyeSplitDz;
    {
        static double lastPos[3];
        double step = 0;
        for (int k = 0; k < 3; k++) {
            g_splitRing[i].pos[k] = g_splitPosD[k];
            step += (g_splitPosD[k] - lastPos[k]) * (g_splitPosD[k] - lastPos[k]);
            lastPos[k] = g_splitPosD[k];
        }
        step = sqrt(step);
        if (step > 5.0) step = 5.0;   // a teleport: no wider than driving at 5 m a frame
        g_splitRing[i].tol = float(2.0 + 2.0 * step);
    }
    void* alloc = reinterpret_cast<void*(__fastcall*)(void*)>(g_cmdAllocator)(proxy);
    auto* cmd = reinterpret_cast<uintptr_t*>(reinterpret_cast<void*(__fastcall*)(void*, unsigned)>(g_cmdAlloc)(alloc, g_cmdSize));
    if (cmd) {
        memset(cmd + 1, 0, g_cmdSize - 8);
        *reinterpret_cast<int*>(cmd + 1) = i;
        cmd[0] = g_cmdVt;
    }
    reinterpret_cast<void(__fastcall*)(void*, void*, void*, unsigned, void*, unsigned char)>(g_cmdQueue)(
        proxy, reinterpret_cast<void*>(&EyeSplitHandler), target, g_cmdSize, cmd, 1);
}

void EyeTagHandler(void* cam, void* cmd)   // render thread, called by the game's queue
{
    (void)cam;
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

// Worker: find the presentation camera and give it the vtable copy (again after a world reload).
void PresCamHookCheck()
{
    if (!g_mc) return;
    if (g_pcObj) {
        uintptr_t v = 0;
        if (SafeRead(reinterpret_cast<void*>(g_pcObj), &v, 8) && v == reinterpret_cast<uintptr_t>(&g_pcVtCopy[1])) {
            RenderCamHookCheck(g_pcObj);
            return;
        }
        Log("presentation camera %p: our vtable is gone (world reload?) - looking again", (void*)g_pcObj);
        g_pcObj = 0;
    }
    static ULONGLONG lastTry;
    ULONGLONG now = GetTickCount64();
    if (now - lastTry < 5000) return;
    lastTry = now;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uintptr_t imgHi = g_base + nt->OptionalHeader.SizeOfImage;
    uintptr_t dir = FindCameraDirector(g_mc, imgHi);
    if (!dir) return;
    uintptr_t pc = *reinterpret_cast<uintptr_t*>(dir + 0xF0);
    auto* vt = *reinterpret_cast<uintptr_t**>(pc);
    if (!g_vtPresCam || reinterpret_cast<uintptr_t>(vt) != g_vtPresCam || !InText(vt[PC_SLOT_INIT_PERSP]) ||
        !InText(vt[PC_SLOT_PROJ_T]) || !InText(vt[PC_SLOT_PROJ_REV]) || !InText(vt[PC_SLOT_ZCLIP])) {
        static bool warned;
        if (!warned) {
            warned = true;
            Log("presentation camera %p: vtable exe+0x%llx / slots not as expected - per-eye / jitter unavailable", (void*)pc,
                (unsigned long long)(reinterpret_cast<uintptr_t>(vt) - g_base));
        }
        return;
    }
    if (g_pcVtCopy.empty()) {
        size_t n = 0;
        while (n < 400 && vt[n] >= g_base && vt[n] < imgHi) n++;
        g_pcVtCopy.assign(vt - 1, vt + n);
        uintptr_t* nv = &g_pcVtCopy[1];
        o_PcInit = reinterpret_cast<PcInitFn>(vt[PC_SLOT_INIT_PERSP]);
        o_PcProjT = reinterpret_cast<PcMatFn>(vt[PC_SLOT_PROJ_T]);
        o_PcProjRev = reinterpret_cast<PcMatFn>(vt[PC_SLOT_PROJ_REV]);
        o_PcZClip = reinterpret_cast<PcZClipFn>(vt[PC_SLOT_ZCLIP]);
        nv[PC_SLOT_INIT_PERSP] = reinterpret_cast<uintptr_t>(&Hook_PcInit);
        nv[PC_SLOT_ZCLIP] = reinterpret_cast<uintptr_t>(&Hook_PcZClip);
        FindCmdQueue(vt);
    }
    g_pcObj = pc;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(pc), LONG64(reinterpret_cast<uintptr_t>(&g_pcVtCopy[1])));
    Log("presentation camera %p hooked (director %p): per-eye %s, TAA jitter %s", (void*)pc, (void*)dir,
        g_perEye ? "ON" : "off", g_taaJitter ? "ON" : "off");
    RenderCamHookCheck(pc);
}

// --- per-eye HUD: the UI renderer -------------------------------------------------------------
// FH4's recipe (UIRenderer vslot 0x60 = SetPerspective(aspect, vFOV deg, near, far), everything
// on screen drawn relative to that base matrix), found in FH6 by shape (UI survey 2026-10-02):
// one object, FH5 vtable exe+0x697A580, slot 0x60 FH5 exe+0x1926B20 writes the matrix rows to +0x350
// .. +0x380 and a copy to +0x3E0 .. +0x410. Right after it builds them, a column operation
// x' = a*x + b*w (hudA/hudB of the eye being rendered, x hud_shift, plus the hud_depth shift)
// moves the whole HUD to the same angles in both eyes; it survives the later per-element
// multiplies. UI drawn at another aspect (in-car displays, FH4's Durango cluster) is left alone.
// FH6: the matrix rows go to +0x340..+0x370 and the copy to +0x3D0..+0x400 (read from exe+0x3f53930, 2026-10-03;
// FH5 had +0x350 / +0x3E0)
constexpr size_t UI_SLOT_SET_PERSP = 0x60 / 8, UI_MAT = 0x340, UI_MAT_COPY = 0x3D0;
using UiSetPerspFn = void(__fastcall*)(void* self, float aspect, float fovDeg, float n, float f);
UiSetPerspFn o_UiSetPersp;
std::vector<uintptr_t> g_uiVtCopy;
uintptr_t g_uiObj;
volatile LONG g_uiCalls, g_uiAdjusted, g_uiOther;

volatile float g_mcTanV;   // tan of half the vertical FOV last written to the game camera
void AdjustUiMatrix(float* m, float a, float b)
{
    for (int r = 0; r < 4; r++) m[r * 4 + 0] = a * m[r * 4 + 0] + b * m[r * 4 + 3];
}

__declspec(noinline) void __fastcall HookPost_UiSetPersp(void* self, float aspect, float fovDeg, float n, float f)
{
    InterlockedIncrement(&g_uiCalls);
    {
        void DxMarkUi(float aspect, float fovDeg);   // dxhook: a "UI" line in frame captures
        DxMarkUi(aspect, fovDeg);
    }
    float screen = XrScreenAspect();
    float camAsp = g_aspectWritten;
    if (camAsp > 0.f && fabsf(aspect - camAsp) <= 0.01f * camAsp) {
        static LONG said;
        if (InterlockedIncrement(&said) == 1) Log("ui: laid out with the camera aspect %.3f (fov %.2f)", aspect, fovDeg);
        screen = aspect;
    }
    if (screen > 0.f && fabsf(aspect - screen) > 0.01f * screen) {
        InterlockedIncrement(&g_uiOther);
        return;
    }
    EyeRender e = g_frameEye;
    if (e.eye < 0) return;
    // FH6's pause menu stops the camera updates, so g_frameEye stays the last driving frame's eye
    // and its shift squeezed the menu off the left edge (2026-10-03). Only a frame whose camera
    // just updated is a 3D frame; menus stay as the game laid them out.
    if (g_menuOpen || GetTickCount64() - g_lastUpdateMs > 100) return;
    // hud_layer: the UI goes into our own texture unshifted; the per-eye shift is applied when
    // that is laid over the eye image (dxhook)
    // (only the flat HUD, fov 0.5; the world-space UI, fov 2.3, stays in the game frame and is shifted here)
    if (fovDeg < 1.f && DxHudLayerLive() && UiRedirectWanted()) return;
    float a = 1.f, b = 0.f;
    if (g_perEye) a = e.hudA, b = e.hudB * g_hudShift;
    b += e.hudDepthB;                      // HUD depth (both modes)
    // canted: the world-space UI (markers, name tags) is placed by the game with this eye's own
    // camera - its axis, but the wide cull FOV at the settings aspect. Scale it to the eye image's
    // real field of view in x and y; no shift (FH5 / FH4 2026-10-05: shifted markers stood apart
    // between the eyes, unscaled ones slid over the scene as the head turned).
    float ay = 1.f, by = 0.f;
    float mcTan = g_mcTanV;
    if (fovDeg >= 1.f && g_canted && mcTan > 0.f && e.tanL + e.tanR > 0.f && e.tanU + e.tanD > 0.f) {
        a = mcTan * screen / (0.5f * (e.tanL + e.tanR));
        b = (e.tanL - e.tanR) / (e.tanL + e.tanR);    // trim_inner / trim_outer: off-centre sideways (0 untrimmed)
        ay = mcTan / (0.5f * (e.tanU + e.tanD));
        by = (e.tanD - e.tanU) / (e.tanU + e.tanD);   // trim_top / trim_bottom: an off-centre picture
    }
    if (a == 1.f && b == 0.f && ay == 1.f && by == 0.f) return;
    auto* base = static_cast<uint8_t*>(self);
    for (size_t off : {size_t(UI_MAT), size_t(UI_MAT_COPY)}) {
        float* m = reinterpret_cast<float*>(base + off);
        AdjustUiMatrix(m, a, b);
        if (ay != 1.f || by != 0.f)
            for (int r = 0; r < 4; r++) m[r * 4 + 1] = ay * m[r * 4 + 1] + by * m[r * 4 + 3];
    }
    InterlockedIncrement(&g_uiAdjusted);
}

void __fastcall Hook_UiSetPersp(void* self, float aspect, float fovDeg, float n, float f)
{
    o_UiSetPersp(self, aspect, fovDeg, n, f);   // the driver with only this small frame under it
    static GhStackSlot slot = {"UiSetPersp", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_UiSetPersp(self, aspect, fovDeg, n, f);
}

// Heap scan (no C++ objects here: __try): a live UI renderer with one of these vtables, carrying
// a perspective at UI_MAT with its copy at UI_MAT_COPY.
uintptr_t* FindUiObject(const uintptr_t* cands, size_t nc)
{
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* q = static_cast<uintptr_t*>(mbi.BaseAddress);
        size_t cnt = mbi.RegionSize / 8;
        __try {
            for (size_t i = 0; i + (UI_MAT_COPY + 0x40) / 8 < cnt; i += 2) {
                if (q[i] < g_rdataLo || q[i] >= g_rdataHi) continue;
                bool match = false;
                for (size_t c = 0; c < nc; c++) match |= q[i] == cands[c];
                if (!match) continue;
                const float* m = reinterpret_cast<const float*>(q + i) + UI_MAT / 4;
                if (m[11] != 1.f || memcmp(m, reinterpret_cast<const float*>(q + i) + UI_MAT_COPY / 4, 64) != 0) continue;
                return q + i;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    return nullptr;
}

// Worker: find the UI renderer and give it the vtable copy (again after a world reload).
void UiHookCheck()
{
    if (g_uiObj) {
        uintptr_t v = 0;
        if (SafeRead(reinterpret_cast<void*>(g_uiObj), &v, 8) && v == reinterpret_cast<uintptr_t>(&g_uiVtCopy[1])) return;
        Log("UI renderer %p: our vtable is gone - looking again", (void*)g_uiObj);
        g_uiObj = 0;
    }
    static ULONGLONG lastTry;
    ULONGLONG now = GetTickCount64();
    if (now - lastTry < 5000) return;
    lastTry = now;
    // the vtable: the resolved one, else whichever shape candidate has a live object below
    // (FH6 2026-10-03: two candidates, exe+0x6b67f40 slot 0x60 is a getter, exe+0x6de0180 the setter)
    std::vector<uintptr_t> cands;
    if (g_vtUiRenderer) cands.push_back(g_vtUiRenderer);
    else cands = g_uiCands;
    cands.erase(std::remove_if(cands.begin(), cands.end(),
                               [](uintptr_t v) { return !InText(reinterpret_cast<uintptr_t*>(v)[UI_SLOT_SET_PERSP]); }),
                cands.end());
    if (cands.empty()) {
        static bool warned;
        if (!warned) warned = true, Log("UI renderer: no vtable with a code slot 0x60 - per-eye HUD unavailable");
        return;
    }
    uintptr_t* obj = FindUiObject(cands.data(), cands.size());
    uintptr_t want = obj ? *obj : 0;
    if (!obj) return;
    if (!g_vtUiRenderer) {
        g_vtUiRenderer = want;
        Log("resolver: UI renderer = exe+0x%llx (the live object with the perspective at +0x340)",
            (unsigned long long)(want - g_base));
    }
    auto* vt = reinterpret_cast<uintptr_t*>(want);
    if (g_uiVtCopy.empty()) {
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
        const uintptr_t imgHi = g_base + nt->OptionalHeader.SizeOfImage;
        size_t n = 0;
        while (n < 400 && vt[n] >= g_base && vt[n] < imgHi) n++;
        g_uiVtCopy.assign(vt - 1, vt + n);
        o_UiSetPersp = reinterpret_cast<UiSetPerspFn>(vt[UI_SLOT_SET_PERSP]);
        g_uiVtCopy[1 + UI_SLOT_SET_PERSP] = reinterpret_cast<uintptr_t>(&Hook_UiSetPersp);
    }
    g_uiObj = reinterpret_cast<uintptr_t>(obj);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(obj), LONG64(reinterpret_cast<uintptr_t>(&g_uiVtCopy[1])));
    Log("UI renderer %p hooked: per-eye HUD %s, hud_shift %.2f, hud_depth %.2f m", (void*)g_uiObj,
        g_perEye ? "ON" : "off", g_hudShift, g_hudDepth);
}

// --- UI projection survey (diagnostics, F4) --------------------------------------------------
// FH4's HUD goes through UIRenderer: vslot 0x60 builds a perspective with the SCREEN aspect into
// +0x3A0 plus a copy at +0x430 (0x90 apart), everything drawn relative to it; FH4 shifts that
// matrix per eye. FH6 strips class names, so look for it by shape: every perspective matrix
// (m11 = 1, any depth convention) whose m5/m0 is the render aspect, grouped by owner; flags an
// identical copy 0x90 bytes later.
void UiProjectionSurvey()
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uintptr_t imgHi = g_base + nt->OptionalHeader.SizeOfImage;
    unsigned rw = 0, rh = 0;
    XrRenderSize(&rw, &rh);
    if (!rw || !rh) return;
    const float aspect = float(rw) / float(rh);
    struct Group { uintptr_t rva; int off; int n, pairs; uintptr_t sample; float m0, m5, m10, m14; };
    static Group groups[128];
    int nGroups = 0, total = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* f = static_cast<const float*>(mbi.BaseAddress);
        size_t cnt = mbi.RegionSize / 4;
        __try {
            for (size_t i = 0; i + 16 + 36 <= cnt; i += 4) {
                const float* m = f + i;
                if (!(m[0] > 0.05f && m[0] < 50.f) || m[11] != 1.f || m[15] != 0.f) continue;
                if (m[1] != 0.f || m[2] != 0.f || m[3] != 0.f || m[4] != 0.f || m[6] != 0.f || m[7] != 0.f) continue;
                if (fabsf(m[5] / m[0] - aspect) > 0.005f * aspect) continue;
                total++;
                bool pair = memcmp(m, m + 36, 64) == 0;   // copy 0x90 bytes later
                uintptr_t addr = reinterpret_cast<uintptr_t>(m), rva = 0;
                int off = 0;
                for (int back = 8; back <= 0x600 && addr - back >= reinterpret_cast<uintptr_t>(mbi.BaseAddress); back += 8) {
                    uintptr_t q = *reinterpret_cast<const uintptr_t*>(addr - back);
                    if (q >= g_base && q < imgHi) {
                        rva = q - g_base;
                        off = back;
                        break;
                    }
                }
                int g = 0;
                while (g < nGroups && !(groups[g].rva == rva && groups[g].off == off)) g++;
                if (g == nGroups) {
                    if (nGroups == 128) continue;
                    groups[nGroups++] = {rva, off, 0, 0, addr, m[0], m[5], m[10], m[14]};
                }
                groups[g].n++;
                groups[g].pairs += pair;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    std::sort(groups, groups + nGroups, [](const Group& x, const Group& y) { return x.pairs != y.pairs ? x.pairs > y.pairs : x.n > y.n; });
    Log("UI survey: %d perspective matrices with the render aspect %.4f in %d owner groups", total, aspect, nGroups);
    for (int g = 0; g < nGroups && g < 30; g++) {
        const Group& G = groups[g];
        Log("UI survey: %4d x (%d with a copy +0x90)  owner exe+0x%llx at -0x%x  e.g. %p  vfov %.2f deg  m10 %.5f m14 %.5f",
            G.n, G.pairs, (unsigned long long)G.rva, G.off, (void*)G.sample, 2.f * atanf(1.f / G.m5) * 57.29578f, G.m10, G.m14);
    }
}

// --- projection survey (diagnostics) --------------------------------------------------------
// Per-eye frusta and TAA jitter need the game's projection. FH4 kept it render-side in
// CPresentationCamera (+0xA0, reverse-Z infinite, near 0.1) and set it through vtable calls;
// FH6's car object turned out to have FH4's layout, so its camera probably does too. Once per
// session (and on F4): every matrix in the heap shaped like this frame's projection (D3D
// row-major reverse-Z infinite: m0 = 1/tanH, m5 = 1/tanV, m11 = 1, m14 = near, m10 = m15 = 0;
// or the transpose) is grouped by the nearest exe pointer before it (vtable -> owner class)
// and the groups are logged with their offsets.
volatile float g_projTanV;    // this frame's vertical tan(FOV/2) as we set it (game thread)
volatile bool g_projSurveyReq;

void ProjectionSurvey()
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const uintptr_t imgHi = g_base + nt->OptionalHeader.SizeOfImage;
    float tanV = g_projTanV, aspect = g_gameAspect;
    if (tanV <= 0.f || aspect <= 0.f) return;
    const float m5 = 1.f / tanV, m0 = m5 / aspect;
    struct Group { uintptr_t rva; int off; int n; uintptr_t sample; bool transposed; float m8, m9, nearZ; int kind; float m0, m5; };
    static Group groups[256];
    int nGroups = 0, total = 0;
    ULONGLONG t0 = GetTickCount64();
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* f = static_cast<const float*>(mbi.BaseAddress);
        size_t cnt = mbi.RegionSize / 4;
        __try {
            for (size_t i = 0; i + 16 <= cnt; i += 4) {
                const float* m = f + i;
                // every perspective reverse-Z projection (per-eye study: which copies hold our
                // off-centre matrix, which the game's symmetric one - reflections use the latter)
                if (!(m[0] > 0.2f && m[0] < 10.f && m[5] > 0.2f && m[5] < 10.f)) continue;
                if (m[1] != 0.f || m[2] != 0.f || m[4] != 0.f || m[6] != 0.f || m[15] != 0.f) continue;
                bool rowMajor = m[11] == 1.f && m[14] > 0.01f && m[14] < 2.f && m[3] == 0.f && m[7] == 0.f;
                bool colMajor = m[14] == 1.f && m[11] > 0.01f && m[11] < 2.f && m[12] == 0.f && m[13] == 0.f;
                if (!rowMajor && !colMajor) continue;
                total++;
                // owner: the nearest exe pointer in the 0x400 bytes before the matrix
                uintptr_t addr = reinterpret_cast<uintptr_t>(m), rva = 0;
                int off = 0;
                for (int back = 8; back <= 0x400 && addr - back >= reinterpret_cast<uintptr_t>(mbi.BaseAddress); back += 8) {
                    uintptr_t q = *reinterpret_cast<const uintptr_t*>(addr - back);
                    if (q >= g_base && q < imgHi) {
                        rva = q - g_base;
                        off = back;
                        break;
                    }
                }
                float c8 = rowMajor ? m[8] : m[2];
                int kind = fabsf(c8) > 0.05f ? 2 : (c8 != 0.f ? 1 : 0);   // 2 per-eye off-centre, 1 jitter only, 0 symmetric
                int g = 0;
                while (g < nGroups && !(groups[g].rva == rva && groups[g].off == off && groups[g].transposed == colMajor &&
                                        groups[g].kind == kind))
                    g++;
                if (g == nGroups) {
                    if (nGroups == 256) continue;
                    groups[nGroups++] = {rva, off, 0, addr, colMajor, c8, rowMajor ? m[9] : m[6],
                                         rowMajor ? m[14] : m[11], kind, m[0], m[5]};
                }
                groups[g].n++;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    std::sort(groups, groups + nGroups, [](const Group& x, const Group& y) { return x.n > y.n; });
    Log("projection survey: %d matrices like this frame's projection (1/tanH %.4f, 1/tanV %.4f) in %d owner groups (%llu ms)",
        total, m0, m5, nGroups, GetTickCount64() - t0);
    for (int g = 0; g < nGroups && g < 40; g++) {
        const Group& G = groups[g];
        static const char* kinds[] = {"symmetric", "jitter", "PER-EYE"};
        Log("projection survey: %4d x %-9s owner exe+0x%llx at -0x%x%s  e.g. %p  m0 %.4f m5 %.4f near %.3f  off-centre %.4f %.4f",
            G.n, kinds[G.kind], (unsigned long long)G.rva, G.off, G.transposed ? " (TRANSPOSED)" : "", (void*)G.sample, G.m0,
            G.m5, G.nearZ, G.m8, G.m9);
    }
}

// Game thread: the watched candidates (g_amb). How far the eye moved inside each since the watch began is
// compared: the game's head motion moves the eye alike in every car parked with it, so only the car it really
// sits in stays the steadiest. One kAmbigDrop farther than the steadiest, or gone, is not the player's car; when
// the lock was one of them it moves to the steadiest that is left.
void AmbigStep(const double* eye)
{
    float d[kAmbigMax];
    float dMin = 1e9f;
    for (int i = 0; i < g_ambN; i++) {
        float X[16], o[3];
        d[i] = -1.f;   // gone
        if (!ReadCarMatrix(g_amb[i].a, X)) continue;
        EyeInCar(X, eye, o);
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
                    (void*)(g_amb[i].a - 0x30), d[i], dMin, g_amb[i].a == g_car ? " (it was locked)" : "");
            else
                Log("stable camera: %p is gone%s", (void*)(g_amb[i].a - 0x30), g_amb[i].a == g_car ? " (it was locked)" : "");
            --g_ambN;
            g_amb[i] = g_amb[g_ambN];
            d[i] = d[g_ambN];
            continue;
        }
        if (g_amb[i].a == g_car) lockAlive = true;
        i++;
    }
    if (!lockAlive) {
        int best = -1;
        float bestD = 1e9f;
        for (int i = 0; i < g_ambN; i++)
            if (d[i] < bestD) bestD = d[i], best = i;
        if (best >= 0) {
            g_car = g_amb[best].a;
            g_carFresh = true;
            InterlockedIncrement(&g_carFinds);
            Log("stable camera: lock moved to %p (eye in car %.2f %.2f %.2f m)", (void*)(g_car - 0x30), g_amb[best].o0[0],
                g_amb[best].o0[1], g_amb[best].o0[2]);
        } else {
            Log("stable camera: every watched car moved away from the eye - searching again");
            g_car = 0;
            g_carScanReq = true;
        }
    }
    if (g_ambN == 1) {
        Log("stable camera: %p is the player's car - the others moved", (void*)(g_amb[0].a - 0x30));
        g_ambN = 0;
    } else if (g_ambN >= 2) {
        double t = 0;
        for (int k = 0; k < 3; k++) t += (eye[k] - g_ambEye0[k]) * (eye[k] - g_ambEye0[k]);
        if (sqrt(t) > kAmbigTravel) {
            Log("stable camera: %d cars still keep the eye in place after %.0f m - they move as one, keeping %p", g_ambN,
                kAmbigTravel, (void*)(g_car - 0x30));
            g_ambN = 0;
        }
    }
}

// Game thread, every cockpit frame. The car is the game's car presentation object (found by
// vtable, see ScanCarPresentation): the one with the eye inside it. The
// behaviour search (a matrix holding the eye at a constant offset while the car drives) is only
// the fallback, e.g. after a game update moves the vtable.
// --- the car's media name: the car id (2026-10-29) ------------------------------------------------------------
// The car's media name ("aud_rs4_06") is in the path of its ground shadow texture, 4 pointers from the car
// presentation object: -> its CarPresentation -> DropShadow11 -> TextureResource11 -> "game:\media\cars\aud_rs4_06\
// textures\ao\ground_ao.swatchbin". Found in FH3 by dumping the player car and everything around it (the only route
// that named the right car every time - other cars' paths lie around it too); FH3 0x18 / 0x3b8 / 0x70 / 0xd0, FH4
// 0x18 / 0x368 / 0x30 / 0x90. Those two routes are tried first; else a worker looks for one once. Most of this game's
// class names are scrambled, so the search takes any object (a vtable in the image) on the way and trusts only the
// path at the end.
uint32_t g_carNameOff[4];                    // the route, once found
volatile bool g_carNameRoute;
volatile LONG g_carNameBusy;                 // the worker is searching

bool IsGameObject(uintptr_t p)
{
    uintptr_t vt = 0;
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    return p >= 0x10000 && !(p & 7) && SafeRead(reinterpret_cast<void*>(p), &vt, 8) && vt >= g_base &&
           vt < g_base + nt->OptionalHeader.SizeOfImage;
}

// the media name out of a ground shadow texture's path, lower case
bool MediaNameFromPath(uintptr_t s, char* out, size_t cap)
{
    char path[128] = {};
    if (s < 0x10000 || !SafeRead(reinterpret_cast<void*>(s), path, 8) || _strnicmp(path, "game:\\", 6)) return false;
    if (!SafeRead(reinterpret_cast<void*>(s), path, sizeof path - 1)) return false;
    for (char& c : path) c = char(tolower(c));
    const char* a = strstr(path, "\\cars\\");
    if (!a || !strstr(path, "ground_ao")) return false;
    a += 6;
    size_t n = 0;
    while (n + 1 < cap && (isalnum(uint8_t(a[n])) || a[n] == '_')) out[n] = a[n], n++;
    out[n] = 0;
    return n >= 4 && a[n] == '\\';
}

bool CarNameByRoute(uintptr_t obj, const uint32_t* off, char* out, size_t cap)
{
    uintptr_t p = obj;
    for (int d = 0; d < 3; d++)
        if (!SafeRead(reinterpret_cast<void*>(p + off[d]), &p, 8) || !IsGameObject(p)) return false;
    uintptr_t s = 0;
    return SafeRead(reinterpret_cast<void*>(p + off[3]), &s, 8) && MediaNameFromPath(s, out, cap);
}

const uint32_t kCarNameSpan[4] = {0x100, 0x800, 0x200, 0x200};   // how far into each object the search looks
bool CarNameSearch(uintptr_t obj, int depth, uint32_t* off, char* out, size_t cap)
{
    for (uint32_t o = 0; o < kCarNameSpan[depth]; o += 8) {
        uintptr_t p = 0;
        if (!SafeRead(reinterpret_cast<void*>(obj + o), &p, 8)) return false;
        off[depth] = o;
        if (depth == 3 ? MediaNameFromPath(p, out, cap) : IsGameObject(p) && CarNameSearch(p, depth + 1, off, out, cap))
            return true;
    }
    return false;
}

DWORD WINAPI CarNameWorker(LPVOID arg)
{
    uintptr_t obj = reinterpret_cast<uintptr_t>(arg);
    uint32_t off[4];
    char name[48];
    ULONGLONG t0 = GetTickCount64();
    if (CarNameSearch(obj, 0, off, name, sizeof name)) {
        memcpy(g_carNameOff, off, sizeof off);
        MemoryBarrier();
        g_carNameRoute = true;
        Log("car: media name found at car +0x%x > +0x%x > +0x%x > +0x%x (%s, search %llu ms)", off[0], off[1], off[2], off[3],
            name, GetTickCount64() - t0);
    } else {
        Log("car: no media name route found from car %p (search %llu ms)", (void*)obj, GetTickCount64() - t0);
    }
    InterlockedExchange(&g_carNameBusy, 0);
    return 0;
}

// The player car's presentation object: the locked matrix sits at +0x30 in it (a fallback lock is no such object)
uintptr_t PlayerCarObject()
{
    uintptr_t m = g_car, vt = 0;
    if (!m || !SafeRead(reinterpret_cast<void*>(m - 0x30), &vt, 8) || !vt || vt != (g_vtCarPres0)) return 0;
    return m - 0x30;
}

// Game thread: the player car's name, looked for again every second until found (the car may still be loading)
const char* PlayerCarName()
{
    static const uint32_t kKnown[2][4] = {{0x18, 0x368, 0x30, 0x90}, {0x18, 0x3b8, 0x70, 0xd0}};   // FH4, FH3
    static uintptr_t car;
    static char name[48];
    static ULONGLONG nextMs;
    static int misses, searches;
    ULONGLONG now = GetTickCount64();
    uintptr_t obj = PlayerCarObject();
    if (obj != car) car = obj, name[0] = 0, nextMs = 0, misses = 0;
    if (!car || name[0] || now < nextMs) return name;
    nextMs = now + 1000;
    bool ok = g_carNameRoute && CarNameByRoute(car, g_carNameOff, name, sizeof name);
    for (int i = 0; i < 2 && !ok && !g_carNameRoute; i++)
        if (CarNameByRoute(car, kKnown[i], name, sizeof name)) {
            memcpy(g_carNameOff, kKnown[i], sizeof g_carNameOff);
            g_carNameRoute = ok = true;
            Log("car: media name found at car +0x%x > +0x%x > +0x%x > +0x%x (%s's route)", g_carNameOff[0], g_carNameOff[1],
                g_carNameOff[2], g_carNameOff[3], i ? "FH3" : "FH4");
        }
    if (ok) {
        Log("car: %s (media name - this car's seat and HUD layout are kept under it)", name);
        return name;
    }
    name[0] = 0;
    // a few seconds into a car without it: the worker looks for a route (3 times a game at most)
    if (++misses == 3 && searches < 3 && !InterlockedCompareExchange(&g_carNameBusy, 1, 0)) {
        searches++;
        if (HANDLE h = CreateThread(nullptr, 0, CarNameWorker, reinterpret_cast<LPVOID>(car), 0, nullptr)) CloseHandle(h);
        else InterlockedExchange(&g_carNameBusy, 0);
    }
    if (misses == 20) Log("car: no media name for this car - the seat position tells it apart");
    return name;
}

// Chase view (chase_view=3d): the camera is metres behind the car and swings around it, so none of CarTrack's
// eye-in-the-car tests hold. A lock from the cockpit is kept and only re-read; it is dropped if the matrix goes or the
// car is no longer near the camera. Without a lock (the drive started in the chase view, or the lock was dropped) the
// worker lists car presentation objects within kChaseScan of the camera and the one the camera is aimed at is taken:
// nearest to the line of sight, 1.5-20 m ahead. Without a car the mod's TAA treats the car as world and smears it
// behind itself, and the warp stays off (2026-11-24, first chase drive). The cockpit's own checks drop a wrong pick.
constexpr double kChaseCarMax = 25.0;      // m: the car farther than this from the chase camera is not ours any more
constexpr double kChaseScan = 15.0;        // m: chase-view search box around the camera (each axis)
constexpr float kChaseRayMax = 2.5f;       // m: the picked car's origin at most this far off the camera's line of sight
float g_chaseFloor = 0.03f;                // gh6vr.ini chase_floor_margin: car box bottom above the MEASURED road, chase view (m)
constexpr float kChaseFloorMin = -0.3f, kChaseFloorMax = 0.3f;
bool g_chaseApron = true;                  // gh6vr.ini chase_shadow_apron: the warp moves the road round the car with it
void ChaseCarTrack(const double* eye)
{
    for (int k = 0; k < 3; k++) g_scanEye[k] = eye[k];
    if (g_car) {
        float X[16];
        const char* why = "matrix gone (memory reused)";
        if (ReadCarMatrix(g_car, X)) {
            double d2 = 0;
            for (int k = 0; k < 3; k++) d2 += (double(X[12 + k]) - eye[k]) * (double(X[12 + k]) - eye[k]);
            if (d2 < kChaseCarMax * kChaseCarMax) {
                memcpy(g_carX, X, sizeof(X));
                return;
            }
            why = "car 25 m+ from the chase camera";
        }
        Log("chase view: lost the car matrix %p (%s) - searching from the chase camera", (void*)g_car, why);
        InterlockedIncrement(&g_carLosses);
        g_car = 0;
        g_ambN = 0;
        g_carScanReq = true;
        return;
    }
    LONG pres = g_presReady;
    if (pres <= 0) {
        g_carScanReq = true;   // (a cockpit search may have left it off)
        return;
    }
    const float f[3] = {g_scanFwd[0], g_scanFwd[1], g_scanFwd[2]};
    uintptr_t pick = 0;
    float best = 1e9f, pickAlong = 0.f;
    int nAhead = 0;
    for (int i = 0; i < pres; i++) {
        float X[16];
        if (!ReadCarMatrix(g_presNext[i], X)) continue;
        float d[3] = {float(X[12] - eye[0]), float(X[13] - eye[1]), float(X[14] - eye[2])};
        float along = d[0] * f[0] + d[1] * f[1] + d[2] * f[2];
        if (along < 1.5f || along > 20.f) continue;
        nAhead++;
        float p2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] - along * along;
        float perp = sqrtf(p2 > 0.f ? p2 : 0.f);
        if (perp < kChaseRayMax && perp < best) best = perp, pick = g_presNext[i], pickAlong = along;
    }
    g_presReady = 0;
    if (!pick) {
        static int nLog;
        if (nLog++ < 10) Log("chase view: none of %d car(s) ahead of the camera is on its line of sight - searching again", nAhead);
        g_carScanReq = true;
        return;
    }
    g_car = pick;
    g_carFresh = true;
    g_carViaPres = true;
    g_ambN = 0;
    InterlockedIncrement(&g_carFinds);
    ReadCarMatrix(g_car, g_carX);
    Log("chase view: car presentation object %p (matrix +0x30) - %.1f m ahead of the camera, %.2f m off its line of sight "
        "(%d car(s) ahead)", (void*)(pick - 0x30), pickAlong, best, nAhead);
}

void CarTrack(const double* eye)
{
    for (int k = 0; k < 3; k++) g_scanEye[k] = eye[k];
    if (g_car && g_ambN >= 2) AmbigStep(eye);   // may move the lock, or drop it
    if (g_car) {
        float X[16], o[3];
        static float last[3], ref[3];
        static bool have;
        static int driftFrames;
        const char* why = "matrix gone (memory reused)";
        if (g_carFresh) have = false, g_carFresh = false;
        if (ReadCarMatrix(g_car, X)) {
            EyeInCar(X, eye, o);
            float jump = have ? fabsf(o[0] - last[0]) + fabsf(o[1] - last[1]) + fabsf(o[2] - last[2]) : 0.f;
            // fallback locks only: a matrix that wobbles (suspension, wheels) or flips by the eye
            // offset every frame is not the car body (3 cm average for half a second)
            static float wobble;
            static int wobbleFrames;
            wobble = have ? wobble * 0.95f + jump * 0.05f : 0.f;
            wobbleFrames = !g_carViaPres && wobble > 0.03f ? wobbleFrames + 1 : 0;
            if (wobbleFrames > 72) {
                Log("stable camera: car matrix %p wobbles (%.1f cm/frame) - searching again", (void*)g_car, wobble * 100.f);
                wobble = 0.f;
                wobbleFrames = 0;
                jump = 1e9f;
            }
            // the eye slowly leaving the locked car: another car that drives off (the per-frame jump
            // test only sees fast moves). Its place in the car is low-passed over a few seconds, so
            // the game's head motion and seat changes stay inside it.
            if (!have) memcpy(ref, o, sizeof(ref)), driftFrames = 0;
            float dr = 0.f;
            for (int k = 0; k < 3; k++) ref[k] += 0.002f * (o[k] - ref[k]), dr += (o[k] - ref[k]) * (o[k] - ref[k]);
            dr = sqrtf(dr);
            driftFrames = dr > 0.5f ? driftFrames + 1 : 0;
            if (driftFrames > 18) {
                Log("stable camera: the eye left car %p (%.2f m from its place in it) - searching again", (void*)(g_car - 0x30), dr);
                jump = 1e9f;
                driftFrames = 0;
            }
            if (jump < 0.5f && fabsf(o[1]) < 3.f) {
                memcpy(g_carX, X, sizeof(X));
                memcpy(last, o, sizeof(o));
                have = true;
                if (g_stableDebugPick && g_ambN < 2) {   // testing: a fresh search 15 s into every lock, while parked
                    static uintptr_t testCar;
                    static ULONGLONG testSince, sampleMs;
                    static double sampleEye[3];
                    static bool parked;
                    ULONGLONG nowMs = GetTickCount64();
                    if (testCar != g_car) testCar = g_car, testSince = nowMs;
                    if (nowMs - sampleMs >= 1000) {   // moved less than 0.5 m in the last second
                        double m = 0;
                        for (int k = 0; k < 3; k++) m += (eye[k] - sampleEye[k]) * (eye[k] - sampleEye[k]);
                        parked = m < 0.25;
                        sampleMs = nowMs;
                        memcpy(sampleEye, eye, sizeof(sampleEye));
                    }
                    if (nowMs - testSince >= 15000 && parked) {
                        Log("stable camera: stable_debug_pick - searching again (test)");
                        testCar = 0;
                        g_car = 0;
                        have = false;
                        g_carScanReq = true;
                    }
                }
                return;
            }
            // usually a car change: the camera flies in from the garage / spawn point
            why = jump >= 1e8f ? "wobble or drift" : (fabsf(o[1]) >= 3.f ? "eye 3 m+ above/below it" : "eye jumped 50 cm+");
        }
        Log("stable camera: lost the car matrix %p (%s) - searching again", (void*)g_car, why);
        InterlockedIncrement(&g_carLosses);
        g_car = 0;
        g_ambN = 0;
        have = false;
        g_carScanReq = true;
    }
    LONG pres = g_presReady;
    if (pres > 0 && !g_car) {
        // the one the eye sits in; else the behaviour search
        uintptr_t pick = 0;
        float pickLen = 1e9f, po[3] = {};
        AmbigCand ok[kAmbigMax];
        float okPos[kAmbigMax][3];
        int nOk = 0;
        for (int i = 0; i < pres; i++) {
            float X[16], o[3];
            if (!ReadCarMatrix(g_presNext[i], X)) continue;
            EyeInCar(X, eye, o);
            float len = sqrtf(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
            // eye height above the origin seen: 0.55 m (open-wheeler) .. 1.90 m (monster truck)
            bool inside = len >= 0.2f && len <= 3.5f && o[1] >= 0.2f && o[1] <= 2.5f;
            if (!inside) {
                static int nLogged;
                if (nLogged++ < 20)
                    Log("stable camera: presentation object %p rejected - eye in it %.2f %.2f %.2f m (NOT inside)",
                        (void*)(g_presNext[i] - 0x30), o[0], o[1], o[2]);
                continue;
            }
            if (nOk < kAmbigMax) {
                ok[nOk].a = g_presNext[i];
                memcpy(ok[nOk].o0, o, sizeof(o));
                okPos[nOk][0] = X[12], okPos[nOk][1] = X[13], okPos[nOk][2] = X[14];
                nOk++;
            }
            // stable_debug_pick=1: the farthest first, to see the watch recover from a wrong lock
            bool better = g_stableDebugPick ? (pick == 0 || len > pickLen) : len < pickLen;
            if (better) pickLen = len, pick = g_presNext[i], memcpy(po, o, sizeof(po));
        }
        g_presReady = 0;
        if (pick) {
            g_car = pick;
            g_carFresh = true;
            g_carViaPres = true;
            g_presRejects = 0;
            InterlockedIncrement(&g_carFinds);
            Log("stable camera: car presentation object %p (matrix +0x30; eye in car %.2f %.2f %.2f m)%s", (void*)(pick - 0x30),
                po[0], po[1], po[2], g_stableDebugPick == 1 && nOk > 1 ? " - the FARTHEST (stable_debug_pick=1)" : "");
            g_ambN = 0;
            if (nOk >= 2) {
                Log("stable camera: %d cars have the eye inside them (cars spawned on top of each other?) - watching all of "
                    "them until only one keeps the eye in place", nOk);
                for (int i = 0; i < nOk; i++) {
                    Log("stable camera:   %p: eye in car %.2f %.2f %.2f m, origin %.2f %.2f %.2f%s", (void*)(ok[i].a - 0x30),
                        ok[i].o0[0], ok[i].o0[1], ok[i].o0[2], okPos[i][0], okPos[i][1], okPos[i][2],
                        ok[i].a == pick ? " (locked)" : "");
                    g_amb[i] = ok[i];
                }
                g_ambN = nOk;
                memcpy(g_ambEye0, eye, sizeof(g_ambEye0));
            }
            return;
        }
        Log("stable camera: no presentation object with the eye inside it");
        g_presRejects++;
        g_carScanReq = true;
    }
    // --- fallback: behaviour search ---
    LONG ready = g_candReady;
    if (ready > 0) {
        g_csN = ready;
        for (int i = 0; i < g_csN; i++) g_cs[i] = {g_candNext[i]};
        memcpy(g_csStartEye, eye, sizeof(g_csStartEye));
        g_csFrames = 0;
        g_candReady = 0;
    }
    if (!g_csN) return;
    for (int i = 0; i < g_csN; i++) {
        CandStat& c = g_cs[i];
        float X[16], o[3];
        if (c.dead || !ReadCarMatrix(c.a, X)) {
            c.dead = true;
            continue;
        }
        EyeInCar(X, eye, o);
        for (int k = 0; k < 3; k++) c.s[k] += o[k], c.ss[k] += double(o[k]) * o[k];
        c.n++;
    }
    if (++g_csFrames < 72) return;
    double moved = sqrt((eye[0] - g_csStartEye[0]) * (eye[0] - g_csStartEye[0]) +
                        (eye[1] - g_csStartEye[1]) * (eye[1] - g_csStartEye[1]) +
                        (eye[2] - g_csStartEye[2]) * (eye[2] - g_csStartEye[2]));
    if (moved < 1.5) {
        // parked: anything near looks rigid; keep collecting until the car moves
        if (g_csFrames > 72 * 60) g_csN = 0, g_carScanReq = true;   // a minute parked: fresh scan later
        return;
    }
    int best = -1;
    double bestSd = 0.01 * 3;
    for (int i = 0; i < g_csN; i++) {
        const CandStat& c = g_cs[i];
        if (c.dead || c.n < 60) continue;
        double m[3], sd = 0;
        for (int k = 0; k < 3; k++) {
            m[k] = c.s[k] / c.n;
            double var = c.ss[k] / c.n - m[k] * m[k];
            double s1 = sqrt(var > 0 ? var : 0);
            if (s1 > 0.01) sd = 1e9;   // each axis within 1 cm (rejects copies carrying the +-3 cm eye offset)
            sd += s1;
        }
        double len = sqrt(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
        if (len < 0.3 || len > 3.5 || m[1] < 0.2 || m[1] > 2.5) continue;   // eye above the car origin, inside the car
        if (sd < bestSd) bestSd = sd, best = i;
    }
    if (best >= 0) {
        const CandStat& c = g_cs[best];
        g_car = c.a;
        g_carFresh = true;
        g_carViaPres = false;
        InterlockedIncrement(&g_carFinds);
        Log("stable camera: fallback car matrix %p (eye in car %.2f %.2f %.2f m, sd %.1f cm, %d candidates)", (void*)c.a,
            c.s[0] / c.n, c.s[1] / c.n, c.s[2] / c.n, bestSd * 100 / 3, g_csN);
    } else {
        Log("stable camera: no rigid car matrix among %d candidates - rescanning", g_csN);
        g_carScanReq = true;
    }
    g_csN = 0;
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

float g_offF[3], g_relF[3][3];             // filtered camera-in-car offset / rotation
bool g_filterInit;
uintptr_t g_filterCar;
LARGE_INTEGER g_lastQpc;
#include "ghcampos.inc"   // the camera's place in each car, saved (2026-12-16)

// m: game view (world->eye), eye: game eye. X: car. out/eyeOut: the view pinned to the car.
// farCam (the chase view, from FH4 2026-12-09): the camera metres behind the car - its place in the car snaps only past
// 3 m (the chase camera's own lag moves it more than the cockpit's 0.5 m), and the game camera's yaw round the car is kept
void StabilizeView(const float* m, const double* eye, const float* X, float* out, double* eyeOut, bool farCam = false)
{
    float R[3][3], pc[3] = {X[12], X[13], X[14]};
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) R[r][c] = X[r * 4 + c];
    // game camera: C rows = camera axes in world (= transpose of the view rotation)
    float C[3][3];
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) C[r][c] = m[c * 4 + r];
    // camera relative to car: eye = pc + o*R, C = Q*R
    float o[3], Q[3][3];
    for (int j = 0; j < 3; j++)
        o[j] = float((eye[0] - pc[0]) * R[j][0] + (eye[1] - pc[1]) * R[j][1] + (eye[2] - pc[2]) * R[j][2]);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) Q[i][j] = C[i][0] * R[j][0] + C[i][1] * R[j][1] + C[i][2] * R[j][2];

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
    float jump = sqrtf((o[0] - g_offF[0]) * (o[0] - g_offF[0]) + (o[1] - g_offF[1]) * (o[1] - g_offF[1]) +
                       (o[2] - g_offF[2]) * (o[2] - g_offF[2]));
    if (!g_filterInit || g_filterCar != g_car || jump > (farCam ? 3.f : 0.5f) || dt > 0.5f || g_stableSnap) {
        g_stableSnap = false;
        CamPlaceSeed(o, Q, farCam);   // first frame, new car, camera switch or a long pause: snap (saved places: ghcampos.inc)
        g_filterInit = true;
        g_filterCar = g_car;
    } else {
        float ts = CamPlaceTauScale();   // (slower at a saved place)
        float a = 1.f - expf(-dt / (kStableTau * ts)), ar = 1.f - expf(-dt / (kStableRotTau * ts));
        for (int j = 0; j < 3; j++) g_offF[j] += a * (o[j] - g_offF[j]);
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) g_relF[i][j] += ar * (Q[i][j] - g_relF[i][j]);
    }
    {
        // The cockpit eye looks straight down the car: no yaw, no roll relative to the body.
        // Car space: 0 right, 1 up, 2 forward. Only the per-car pitch is kept.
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
        eyeOut[k] = double(pc[k]) + double(offU[0] * R[0][k] + offU[1] * R[1][k] + offU[2] * R[2][k]);
    memcpy(out, m, 16 * sizeof(float));
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) out[r * 4 + c] = Cn[c][r];
    for (int c = 0; c < 3; c++)
        out[12 + c] = -float(eyeOut[0] * out[0 * 4 + c] + eyeOut[1] * out[1 * 4 + c] + eyeOut[2] * out[2 * 4 + c]);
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
            for (int k = 0; k < 3; k++) eyeOut[k] += double(w) * (double(eye[k]) - eyeOut[k]);
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++) out[r * 4 + c] = F[c][r];
            for (int c = 0; c < 3; c++)
                out[12 + c] = -float(eyeOut[0] * out[0 * 4 + c] + eyeOut[1] * out[1 * 4 + c] + eyeOut[2] * out[2 * 4 + c]);
        }
    }
}

// Always VR, 3D menus (port of FH4, 2026-12-09, GrayHorizon: "port the 3d menus to the rest of the games along with the 3d
// forzavista"): menus with the 3D world behind them stay 3D - the game's camera behind the menu with the head on top (as
// the chase view), the menu on a screen of its own (the HUD layer as a quad, menu_scale). Videos, the map (a 2D picture),
// loading / black screens, photo mode and Splash stay on the flat screen. FH6's pause menu stops the camera
// updates altogether - it stays on the flat screen; the menus with a camera running behind them go 3D.
// UiSceneIsMenu still says "a menu is up"; UiSceneFlat says "it belongs on the flat screen" (and sets the menu screen,
// the HUD elements off and full rate for a 3D menu, an announcement or the drone HUD).
bool g_menu3D;
float g_menuScale = 1.f;      // menu_scale: a 3D menu screen's size, x the flat screen's
volatile bool g_menuQuadNow;  // a 3D menu (or the drone HUD) on its own screen
bool Scene3DOk(const char* sc)
{
    if (!g_menu3D) return false;
    return !(strstr(sc, "FMV") || strstr(sc, "Loading") || strstr(sc, "Black") || strstr(sc, "PhotoMode") ||
             strstr(sc, "Splash") || !strcmp(sc, "MapScene") || !sc[0] ||
             strstr(sc, "PropPlacement"));   // EventLab prop placement (GrayHorizon 2026-12-09): the eyes drew different worlds
}
// Full rate for a 3D menu (GrayHorizon 2026-12-09: at half rate the menus' see-through parts flicker) - but not for a popup over
// driving: FH6's 2 s 'resume auto drive' prompt switched the rate off and on mid-drive (the eyes doubled for a second, the
// name tags went wrong after). A popup over driving: a driving camera (cockpit, chase, hood / bumper, drone) running
// normal updates; a paused game's updates are dt-0 repeats (Update hook).
volatile bool g_camRepeat;    // this update is a dt-0 repeat (paused)
bool UiSceneFlat(char* sc, size_t cap)
{
    bool menu = UiSceneIsMenu(sc, cap);
    bool ok = menu && Scene3DOk(sc);
    if (ok != g_menuIn3D) {
        static int n;
        if (n++ < 200) Log("always VR: '%s' %s", sc, ok ? "in 3D (menu_view)" : "back to the flat screen rules");
    }
    g_menuIn3D = ok;
    // drone mode (FH4 GrayHorizon 2026-12-09: "make drone mode like the menu and forzavista"): its HUD on the menu's screen too
    bool drone = g_drone3D && !menu && !strcmp(sc, "CopterHud");
    bool ann = g_announce3D && !strcmp(sc, "InGameAnnouncement");   // announce_view: the HUD elements off meanwhile
    // 'EmptyScene' (a screen with nothing on it) in 3D: the world as the chase view, but no menu screen and no rate change
    // (GrayHorizon 2026-12-16: "a flat screen box pops up during transitions" - 170 ms of 'EmptyScene' with the chase camera on
    // the way back to driving put the menu screen up, full rate on, then both off again)
    bool empty = ok && !strcmp(sc, "EmptyScene");
    g_menuQuadNow = (ok && !empty) || (g_menu3D && drone);
    // cinematic view (FH4 user 2026-12-16: the map and speedo backgrounds stayed in the fly-by): the HUD elements stay on,
    // without their backgrounds (as FH4, GrayHorizon 2026-12-29; 1.7.0 switched the elements off there)
    bool cine = g_cine3D && g_cineCam && (!strcmp(sc, "EmptyScene") || !strcmp(sc, "EmptySceneWithContinue"));
    XrSetScenePanelsOff(g_menuQuadNow || ann);
    XrSetSceneNoBacking(cine);
    XrSetMenuQuad(g_menuQuadNow, g_menuScale);
    // drone and 3D menus: full rate (menu_full_rate) - not a popup over driving (see g_drivingCam). The free-roam pause
    // menu keeps the driving camera running but is no short popup: full rate (GrayHorizon 2026-12-09: at half rate its
    // see-through parts flickered; a solid / darkened menu screen did not help - only the rate did)
    bool popup = ok && g_drivingCam && !g_camRepeat && !strstr(sc, "PauseMenu");
    {   // full rate kept 2 s after a 3D menu (GrayHorizon 2026-12-16, after the 'EmptyScene' fix "helped some"): menu ->
        // 'EmptyScene' -> the next menu turned half rate on and off again within 0.7 - 1.5 s, each switch remaking the
        // headset images - a hitch. Back to half rate only once no 3D menu has wanted full rate for 2 s.
        static ULONGLONG lastFull;
        ULONGLONG nowT = GetTickCount64();
        bool want = g_menuFullRate && ((ok && !popup && !empty) || drone);
        if (want) lastFull = nowT;
        bool hold = !want && lastFull && nowT - lastFull < 2000 && !(g_drivingCam && !strcmp(sc, "Hud"));
        XrRequestFullPace(want || hold);
    }
    XrSetPerfMenu((ok && !popup && !empty) || drone);   // learning mode / perf: not driving (a popup over driving is)
    return menu && !ok;
}
// A 3D menu while the game camera stands still (FH6 stops it in an event's pause menu; GrayHorizon 2026-12-10: "keep the last
// 3D frame"): xrhook's flat frames then keep the last 3D picture behind the game's screen (SubmitMono)
// 1 yes, 0 no, -1 not yet known (a screen that is no menu, the camera updated less than 150 ms ago)
int FrozenMenu3D()
{
    // (asked only for frames with no eye. A 3D menu: yes. Another screen that does not belong on the flat screen: once the
    // camera has stood still 150 ms - FH5 stopped its camera on the short 'EmptyScene' before the pause menu, 2026-12-10,
    // and a menu-only test went flat; a camera view kept flat on purpose keeps running and stays flat)
    if (!g_menu3D) return 0;
    char sc[64];
    bool menu = UiSceneIsMenu(sc, sizeof(sc));
    if (!sc[0]) return 0;
    if (menu) return Scene3DOk(sc) ? 1 : 0;
    return GetTickCount64() - g_lastUpdateMs >= 150 ? 1 : -1;
}

// Bumper view, bumps (from FH4, GrayHorizon 2026-12-09: "keep an average height of the last 1/10 a second or so"): the game's
// camera there is fixed to the car body, every bump moved the whole view. The camera's height (world y) goes to a line
// fitted through its heights over the last 0.1 s, taken at this moment - bumps flatten, a steady climb or drop is
// followed without lag. At most 6 cm off the game's height; restarted after a gap or a jump. Returns the offset to add.
// Only while the stable camera has no lock (it holds the bumper still itself).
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

__declspec(noinline) void __fastcall HookBody_Update(void* self, float dt, uint8_t a, uint8_t b)
{
    if (reinterpret_cast<uintptr_t>(self) == g_mc) {
        if (b) XrNoteRewind();   // rewind: the frame queue guard stands aside
    }
    o_Update(self, dt, a, b);
    if (reinterpret_cast<uintptr_t>(self) != g_mc) return;
    InterlockedIncrement(&g_updates);
    {
        static LARGE_INTEGER lastQpc, freq;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        g_gameTid = GetCurrentThreadId();
        GhCpuSampleIn(GHCPU_GAME);
        g_lastUpdateMs = GetTickCount64();
        if (lastQpc.QuadPart) {
            double ms = double(now.QuadPart - lastQpc.QuadPart) * 1000.0 / double(freq.QuadPart);
            if (ms < 1000.0) {   // not across a pause / load
                g_updMsSum += ms;
                if (ms > g_updMsMax) g_updMsMax = ms;
                g_updN++;
            }
        }
        lastQpc = now;
    }
    auto* o = static_cast<uint8_t*>(self);
    uintptr_t act = *reinterpret_cast<uintptr_t*>(o + MC_ACTIVE), avt = 0;
    bool actOk = act && SafeRead(reinterpret_cast<void*>(act), &avt, 8);
    if (g_cineVtOrig && avt == reinterpret_cast<uintptr_t>(&g_cineVtCopy[1])) avt = g_cineVtOrig;   // (CineBarsHook's copy)
    bool vtDriver = actOk && g_vtCams[0] && avt == g_vtCams[0];
    g_gameFov = *reinterpret_cast<float*>(o + MC_FOV);
    {   // every change of view, so a player's log shows which view is which camera (GitHub issue #5, 2026-10-19:
        // the view with the steering wheel stayed flat on someone's FH6). Its log had two CCamDriver objects (fov 60
        // and 52): only one carried the CCamDriver vtable we learnt, so the cockpit is also told by the class name
        // in the object's control block.
        static uintptr_t lastAct, lastVt;
        static bool clsDriver, noWheel, chase, drone, cine, hood;
        static int hoodKind;
        static LONG nViews;
        if (act != lastAct || avt != lastVt) {
            lastAct = act;
            lastVt = avt;
            char cls[64];
            CamClassName(act, cls, sizeof(cls));
            clsDriver = actOk && strcmp(cls, "CCamDriver") == 0;
            // the chase views (CCamFollowHigh; a far one may carry another CCamFollow* name): with chase_view=3d they go to
            // the headset with the game's own camera pose - its lag and smoothing kept on purpose (GrayHorizon, 2026-11-24)
            chase = actOk && ((g_vtCams[3] && avt == g_vtCams[3]) || strncmp(cls, "CCamFollow", 10) == 0);
            drone = actOk && strcmp(cls, "CamCopter") == 0;   // drone mode (g_drone3D)
            cine = actOk && strcmp(cls, "CinematicGameCamera") == 0;   // cinematic view (g_cine3D)
            hood = actOk && (strcmp(cls, "CCamHood") == 0 || strncmp(cls, "CCamBumper", 10) == 0);   // hood / bumper (g_hood3D)
            hoodKind = !hood ? 0 : strncmp(cls, "CCamBumper", 10) == 0 ? 2 : 1;
            g_stableSnap = true;   // a new camera: the stable camera takes its new place at once
            g_carFresh = true;     // ... and the car tracker's jump test starts over
            // FH6 has a second CCamDriver: the driver view with no wheel or body, set further forward, with the same vtable
            // and FOV setting as the cockpit. It went to the headset as the cockpit and a tester saw "no wheel or body"
            // (2026-10-24). Its object has 1 at +0x644 where the cockpit has 0 (GrayHorizon's FH6, 11 switches between the two,
            // every one the same); it goes to the flat screen like the hood and bumper views. no_wheel_view=3d keeps it in 3D.
            noWheel = false;
            uint32_t flag = 0;
            float fwd = 0.f;
            bool drv = (vtDriver || clsDriver) && SafeRead(reinterpret_cast<void*>(act + 0x644), &flag, 4) &&
                       SafeRead(reinterpret_cast<void*>(act + 0x548), &fwd, 4);
            if (drv && !g_noWheel3D) noWheel = flag == 1;
            // (the flag and the camera's offset in the car go in the log: a Game Pass build may keep them elsewhere -
            // Steam: 0 / -0.27 m for the cockpit, 1 / +0.15 m for the view without the wheel)
            if (drv) Log("camera view: driver camera flag +0x644 = %u, offset +0x548 = %.2f m", flag, fwd);
            if (act && InterlockedIncrement(&nViews) <= 300)
                Log("camera view: %s (object %p, vtable exe+0x%llx, game fov %.1f deg) - %s", cls,
                    reinterpret_cast<void*>(act), (unsigned long long)(avt ? avt - g_base : 0), g_gameFov * 57.29578f,
                    noWheel ? "the driver view without the wheel: flat screen (no_wheel_view=3d keeps it in 3D)"
                    : vtDriver ? "cockpit: 3D"
                    : clsDriver ? "cockpit by its class (not the CCamDriver vtable we learnt): 3D"
                    : cine && g_cine3D ? "cinematic: 3D on screens without a menu (cinematic_view=3d)"
                    : drone ? (g_drone3D ? "drone: 3D (the game's own camera; drone_view=flat keeps it flat)" : "drone: flat screen (drone_view=flat)")
                    : hood ? (g_hood3D ? "hood / bumper view: 3D (hood_view=3d)" : "hood / bumper view: flat screen (hood_view=3d puts it in 3D)")
                    : chase ? (g_chase3D ? "chase view: 3D (chase_view=3d, the game's own camera)" : "chase view: flat screen (chase_view=3d puts it in 3D)")
                                : "not the cockpit camera: flat screen");
        }
        bool cockpit = (vtDriver || clsDriver) && !noWheel;
        g_cineCam = g_cine3D && cine;
        bool chase3d = ((g_chase3D && chase) || (g_drone3D && drone) || (g_hood3D && hood)) && !cockpit;   // (the drone, the hood: as the chase view)
        if (g_cineCam && !cockpit) { char scn[64]; if (!UiSceneIsMenu(scn, sizeof scn)) chase3d = true; }   // cinematic view: as the chase view, menus aside
        // always VR (menu_view): any camera behind a 3D menu, as the chase view. Forzavista (FH4, GrayHorizon 2026-12-09: "needs
        // all depth smoothing, etc. disabled"): the car parked, the camera moving round and into it - none of the chase
        // view's car handling fits: plain world motion, the game's exposure, no warp / upscaler / TAA (DxSetOutsideCam 3)
        bool vista = false;
        g_drivingCam = cockpit || chase3d;
        if (g_menu3D && !cockpit && !chase3d) {
            char scn[64];
            if (UiSceneIsMenu(scn, sizeof scn) && Scene3DOk(scn)) chase3d = true, vista = strstr(scn, "Autovista") != nullptr;
        }
        {
            static bool lastVista;
            if (vista != lastVista) Log("forzavista: %s", vista ? "plain world motion (no car box, apron or car measuring)" : "off");
            lastVista = vista;
        }
        g_cineFull = g_cineFullOn && chase3d && g_cineCam && !vista;   // its black bars (CineBarsHook)
        if (g_cineFullOn && g_cineCam) CineBarsHook(act, avt);
        if (g_inChase && !chase3d) g_carFresh = true;   // back from the chase view: the car tracker starts over (no stale jump)
        g_inChase = chase3d;
        g_hoodCam = chase3d && g_hood3D && hood;
        g_hoodKind = g_hoodCam ? hoodKind : 0;
        g_followCam = chase3d && chase;
        {   // dxhook measures the player vehicle and the road round it in the chase view; a new car drops the old ones
            // (hood / bumper, FH4 2026-12-09: the camera is fixed to the car as in the cockpit - the cockpit's motion model,
            // no car box or apron round the car; the bumper without the car box at all, the game's exposure: DxSetOutsideCam)
            static uintptr_t lastCar;
            DxSetChase(chase3d && !g_hoodCam && !vista, g_car != lastCar, g_chaseFloor, g_chaseApron);
            DxSetOutsideCam(vista ? 3 : g_hoodKind);
            lastCar = g_car;
        }
        // (announce_view: the HUD elements off while the announcement shows; drone / 3D menu: full rate - UiSceneFlat below)
        g_inCockpit = cockpit || chase3d;
    }
    {
        static ULONGLONG lastProbe;
        ULONGLONG now = GetTickCount64();
        if (now - lastProbe >= 2000) {
            lastProbe = now;
            CamProbe& c = g_probe;
            memcpy(c.view, o + MC_VIEW, 64);
            memcpy(c.fpos, o + MC_POS_F, 16);
            memcpy(c.fwd, o + MC_FWD, 16);
            memcpy(c.up, o + MC_UP, 16);
            memcpy(c.quat, o + MC_QUAT, 16);
            memcpy(c.dpos, o + MC_POS_D, 24);
            c.fov = *reinterpret_cast<float*>(o + MC_FOV);
            c.aspect = *reinterpret_cast<float*>(o + MC_ASPECT);
            c.cockpit = int(g_inCockpit);
            InterlockedIncrement(&g_probeSeq);
        }
    }

    {
        float a = *reinterpret_cast<float*>(o + MC_ASPECT);
        if (a != g_aspectWritten) g_gameAspect = a;   // not our own value read back
    }
    unsigned w = 0, h = 0;
    XrRenderSize(&w, &h);
    if (w && h) g_fixedAspect = float(w) / float(h);

    // Every multicam update is registered with the XR side (stereo eye or mono), so the
    // queue stays 1:1 with Present. Except: around menus/the map FH6 runs extra updates with
    // dt 0 and a = 1 right after a normal one (log 2026-10-02) that never get presented -
    // registering them slipped the eye labels (double IPD). Such a repeat re-applies the
    // previous frame's eye instead of queueing a new one.
    static EyeRender prevEye{};
    static bool havePrev;
    bool repeat = dt == 0.f && a == 1 && havePrev;
    static long long queuedAt = -1;   // DxPresentCount when an eye was last queued (a 3D menu's repeats: one per frame)
    // (g_frameEye.eye must not read -1 while this runs: the UI list is recorded on another thread
    // at the same time and asks UiRedirectWanted() - in that gap its HUD was not redirected and
    // popped into the eye image for a frame, 2026-10-05)
    if (!g_xrEnabled) {
        g_frameEye.eye = -1;
        return;
    }
    if (repeat) {
        static LONG nRepeat;
        if (InterlockedIncrement(&nRepeat) <= 5) Log("camera: dt-0 repeat update - re-using the previous eye (not queued)");
        // paused: every update is such a repeat - the menu state still has to follow the UI scene,
        // or the menu's UI keeps going into the HUD layer, which the flat screen does not show
        char sc[64];
        g_camRepeat = true;
        bool inMenu = UiSceneFlat(sc, sizeof(sc));   // (a 3D menu: not a flat one - menu_view)
        static bool said;
        if (inMenu != said) {
            said = inMenu;
            Log("menu %s while the camera repeats (UI scene '%s')", inMenu ? "open - flat screen" : "closed", sc);
        }
        if (inMenu) {
            g_menuOpen = true;
            g_frameEye.eye = -1;
            return;
        }
        // a 3D menu while the camera repeats (FH5's pause menu: every update a repeat): a new eye for each presented frame,
        // the repeats in between re-use it as before
        long long pc = DxPresentCount();
        if (g_menuIn3D && pc != queuedAt) {
            g_menuOpen = false;
            g_frameEye = XrBeginGameFrame(g_inCockpit && !g_flatView && XrStereoReady());
            prevEye = g_frameEye;
            queuedAt = pc;
        } else {
            g_frameEye = prevEye;
        }
    } else {
        // pause menu / map: FH6 keeps the cockpit camera running behind them, so the menu
        // detector (dxhook, the menu background blur) sends those frames to the flat screen
        bool DxMenuOpen();
        bool blur = DxMenuOpen();
        // (Data Out's "race on" used to veto the blur during pop-ups and flag car-less screens; Data Out is gone since
        // 2026-10-30 - the game's UI scene below decides, the blur is only the fallback)
        bool menu = blur;
        // FH6: the game's own UI scene decides when it can be read - 3D only in the driving HUD
        // scene. The render-target detector above is only the fallback (it depends on target
        // sizes, and was slow to let go after the map).
        char scene[64];
        g_camRepeat = false;
        bool sceneMenu = UiSceneFlat(scene, sizeof(scene));   // (a 3D menu: not a flat one - menu_view)
        bool haveScene = scene[0] != 0;
        if (haveScene) menu = sceneMenu;
        static bool lastMenu;
        if (menu != lastMenu) {
            lastMenu = menu;
            if (haveScene)
                Log("menu %s (UI scene '%s')", menu ? "open - flat screen" : "closed - 3D", scene);
            else
                Log("menu %s (%s)", menu ? "open - flat screen" : "closed - 3D",
                    menu ? (blur ? "background blur seen" : "race off and the camera in no car") : "blur gone, in a car or racing");
        }
        g_menuOpen = menu;
        g_frameEye = XrBeginGameFrame(g_inCockpit && !g_flatView && !menu && XrStereoReady());
        queuedAt = DxPresentCount();
        prevEye = g_frameEye;
        havePrev = true;
    }
    const EyeRender& e = g_frameEye;
    if (e.eye < 0) return;

    float* view = reinterpret_cast<float*>(o + MC_VIEW);
    double* pos = reinterpret_cast<double*>(o + MC_POS_D);
    float* quat = reinterpret_cast<float*>(o + MC_QUAT);
    if (g_quatMode == 0) LearnQuat(view, quat);
    alignas(16) float v[16], gameView[16], st[16];
    double d[3], gamePos[3] = {pos[0], pos[1], pos[2]}, lockEye[3];
    memcpy(gameView, view, sizeof(gameView));
    for (int k = 0; k < 3; k++) g_scanFwd[k] = view[k * 4 + 2];   // camera forward = column 2 of the view
    const bool farChase = g_inChase && !g_hoodCam;   // the chase view proper (the hood / bumper track as the cockpit)
    if (farChase) ChaseCarTrack(gamePos);
    else CarTrack(gamePos);
    bool haveCar = g_car != 0;
    const float* src = view;
    // FH6 crashed (exe+0x44FEDE0, 2026-10-02, twice) when the stabilized pose took over in the
    // very first frame of a new lock, which comes right after VR starts while FH6 is still
    // streaming; switched on minutes later (F12) it ran fine. So a new lock only drives the
    // camera once it has been held for kStableDelayMs (the filter runs meanwhile).
    static uintptr_t lockCar;
    static ULONGLONG lockMs;
    ULONGLONG nowMs = GetTickCount64();
    if (g_car != lockCar) lockCar = g_car, lockMs = nowMs;
    // ...and not while several cars are still watched (AmbigStep): the game's own camera follows the player's car
    // until the watch knows which one that is, where a stabilized pose on another car dragged the view along with
    // it for a moment when the player drove off (2026-10-21)
    bool lockSettled = haveCar && nowMs - lockMs >= kStableDelayMs && g_ambN < 2;
    {
        static bool wasSettled;
        if (lockSettled && !wasSettled && g_stableCam) Log("stable camera: lock held %u ms - stabilized pose on", kStableDelayMs);
        wasSettled = lockSettled;
    }
    bool stableOn = false;   // the stabilized pose drives the camera this frame
    if (haveCar && farChase) {
        // the chase view as the first camera (2026-11-26): the car's id - its saved exposure - by its media name only
        // (the eye-in-the-car id means nothing metres behind it)
        const char* nm = PlayerCarName();
        if (nm[0]) XrSetCar(g_offF, nm);
        // the stable camera in the chase view too (from FH4, GrayHorizon 2026-12-09: "can we apply that to the chase and bumper
        // cams too?"): the camera pinned behind the car at its filtered place relative to it, the game's yaw kept
        if (g_followCam && g_stableCam && lockSettled && g_ambN < 2) {
            StabilizeView(view, gamePos, g_carX, st, lockEye, true);
            src = st;
            for (int k = 0; k < 3; k++) pos[k] = lockEye[k];
            stableOn = true;
        }
    }
    if (haveCar && !farChase) {   // cockpit, hood, bumper: the stable camera
        StabilizeView(view, gamePos, g_carX, st, lockEye);
        {   // car id: the car's media name, else where the game puts the eye (not from the hood / bumper)
            const char* nm = PlayerCarName();
            if (nm[0] || !g_inChase) XrSetCar(g_offF, nm);
        }
        if (g_stableCam && lockSettled) {
            src = st;
            for (int k = 0; k < 3; k++) pos[k] = lockEye[k];
            stableOn = true;
        }
    }
    // bumper without the stable camera: the bumps smoothed (HoodSmoothY) - in the base too, for the warp
    if (g_hoodCam && g_hoodKind == 2 && !stableOn) pos[1] += HoodSmoothY(pos[1]);
    ApplyHeadPose(src, e, v, d);
    const float baseRot[9] = {src[0], src[1], src[2], src[4], src[5], src[6], src[8], src[9], src[10]};   // before view is overwritten
    const double basePos[3] = {pos[0], pos[1], pos[2]};
    {   // never hand the game a non-finite camera (FH6 bring-up guard)
        bool finite = true;
        for (int k = 0; k < 16; k++) finite &= std::isfinite(v[k]) != 0;
        for (int k = 0; k < 3; k++) finite &= std::isfinite(pos[k] + d[k]) != 0;
        if (!finite) {
            static LONG nBad;
            if (InterlockedIncrement(&nBad) <= 10) Log("camera: non-finite pose (stable %d, car %d) - frame left as the game made it",
                                                       int(g_stableCam), int(haveCar));
            for (int k = 0; k < 3; k++) pos[k] = gamePos[k];
            return;
        }
    }
    {   // FH6 bring-up: the first 40 frames after the stabilized pose takes over, frame by frame
        static int traced = -1;
        bool stab = haveCar && g_stableCam && lockSettled;
        if (!stab) traced = -1;
        else if (traced < 40) {
            traced++;
            float dotF = gameView[2] * v[2] + gameView[6] * v[6] + gameView[10] * v[10];   // forward vs game forward
            Log("trace %2d: eye %d | game pos %.3f %.3f %.3f | locked %.3f %.3f %.3f | head %+.3f %+.3f %+.3f | "
                "fwd vs game %.4f | view row3 %.2f %.2f %.2f | fov %.1f", traced, e.eye, gamePos[0], gamePos[1], gamePos[2],
                lockEye[0], lockEye[1], lockEye[2], d[0], d[1], d[2], dotF, v[12], v[13], v[14],
                2.f * atanf(fmaxf(e.tanU, e.tanD)) * 57.29578f);
        }
    }
    memcpy(view, v, sizeof(v));
    for (int k = 0; k < 3; k++) pos[k] += d[k];
    // keep the other camera copies in step (cockpit gauges/screens were out of sync per eye)
    if (g_syncCopies) {
        float* pf = reinterpret_cast<float*>(o + MC_POS_F);
        for (int k = 0; k < 3; k++) pf[k] = float(pos[k]);
        float R[3][3];
        CamRows(v, R);
        float* fw = reinterpret_cast<float*>(o + MC_FWD);
        float* up = reinterpret_cast<float*>(o + MC_UP);
        for (int k = 0; k < 3; k++) fw[k] = R[2][k], up[k] = R[1][k];
        if (g_quatMode > 0) {
            float q[4];
            QuatFromRows(R, q);
            if (g_quatMode == 2) q[0] = -q[0], q[1] = -q[1], q[2] = -q[2];
            memcpy(quat, q, sizeof(q));
        }
    }
    // vertical FOV covering the frustum xrhook asked for
    // per-eye: the game's symmetric camera (culling) must contain both eyes' frusta at the
    // render aspect; our exact off-centre projection replaces its projection (Hook_PcInit)
    float fovV = 2.f * atanf(g_perEye && e.cullTan > 0.f ? e.cullTan : fmaxf(e.tanU, e.tanD));
    if (g_fovLimitV > 0.f && fovV > g_fovLimitV) fovV = g_fovLimitV;
    *reinterpret_cast<float*>(o + MC_FOV) = fovV;
    {
        float ca = !g_perEye ? 0.f : g_cullAspect > 0.f ? g_cullAspect : e.cullAspect;
        if (ca > 0.f) *reinterpret_cast<float*>(o + MC_ASPECT) = ca;
        g_aspectWritten = ca;
    }
    g_mcTanV = tanf(0.5f * fovV);
    g_projTanV = fmaxf(e.tanU, e.tanD);

    // eye split (QueueEyeSplit): the multicam keeps the game camera's position (mark_fix; else only its height), the render
    // camera gets the rest. Only when the presentation camera's per-frame hook will queue the move. The mod's own TAA /
    // warp / other cars keep the real eye.
    const double real[3] = {pos[0], pos[1], pos[2]};
    g_eyeSplitDy = g_eyeSplitDx = g_eyeSplitDz = 0.f;
    if (g_cmdQueue && g_pcObj && (g_perEye || (g_taaJitter && g_taaWanted) || DlssActive())) {
        g_eyeSplitDy = float(pos[1] - gamePos[1]);
        pos[1] = gamePos[1];
        if (g_markFix) {
            g_eyeSplitDx = float(pos[0] - gamePos[0]);
            g_eyeSplitDz = float(pos[2] - gamePos[2]);
            pos[0] = gamePos[0];
            pos[2] = gamePos[2];
        }
        for (int k = 0; k < 3; k++) g_splitPosD[k] = pos[k];
    }

    const float rot[9] = {v[0], v[1], v[2], v[4], v[5], v[6], v[8], v[9], v[10]};
    // the motion vectors' near plane: the one the projection really has (SetZClip, near_clip lowers it), not taa_near
    // (a fixed guess) - with near_clip 0.01 the guess would put every distance 10x off (2026-11-07)
    float pn = g_pcNear;
    XrSetFrameRotation(rot, pn > 0.001f && pn < 5.f ? pn : g_taaNear);
    XrSetFramePosition(real);
    XrSetFrameBase(baseRot, basePos);
    if (haveCar) {
        // (chase view: the real car body too - the box floor follows the measured road, dxhook OwnBoxApply, 2026-11-24)
        XrSetFrameCar(g_carX);               // temporal AA: the real car body
    } else if (g_inChase) {
        // chase view without a car lock: no car frame at all (the cockpit fallback below would put the car box around
        // the camera, 5 m behind the car) - TAA then treats the whole picture as world
    } else {
        // temporal AA: the cockpit moves with the car, not the world. Until the car is found,
        // the game's own cockpit camera (before the head pose) serves as the car frame, moved
        // down to about where FH4's car origin sat (eye ~0.87 m above it) so the shader's car
        // box (|x|<1.25, -0.15<y<1.9, |z|<2.9) covers the cabin.
        float R[3][3];
        CamRows(gameView, R);
        float x16[16] = {};
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 3; k++) x16[r * 4 + k] = R[r][k];
        for (int k = 0; k < 3; k++) x16[12 + k] = float(gamePos[k] - 0.87 * R[1][k]);
        x16[15] = 1.f;
        XrSetFrameCar(x16);
    }
    SendOtherCars(real, rot);
    InterlockedIncrement(&g_stereoFrames);
    InterlockedIncrement(&g_stereoTotal);
}

void __fastcall Hook_Update(void* self, float dt, uint8_t a, uint8_t b)
{
    static GhStackSlot slot = {"Update", kGhStackNeed};
    if (GhStackLow(slot)) return o_Update(self, dt, a, b);
    return HookBody_Update(self, dt, a, b);
}

// Heap scan for the ForzaMultiCam control block (object = +0x10) with a sane active camera.
// The same pass learns the camera classes' object vtables from their own control blocks.
uintptr_t FindMultiCam()
{
    constexpr int kMax = 8;
    uintptr_t cand[kMax];
    int nc = 0, seen = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        auto* q = static_cast<uintptr_t*>(mbi.BaseAddress);
        size_t n = mbi.RegionSize / 8;
        __try {
            for (size_t i = 0; i + 2 + MC_ACTIVE / 8 < n; i++) {
                uintptr_t v = q[i];
                if (v < g_rdataLo || v >= g_rdataHi) continue;
                if (v == g_ctrlMultiCam) {
                    seen++;
                    uintptr_t ovt = q[i + 2];
                    if (g_vtMultiCam ? ovt != g_vtMultiCam : !InRdata(ovt)) continue;
                    if (nc < kMax) cand[nc++] = reinterpret_cast<uintptr_t>(&q[i + 2]);
                    continue;
                }
                for (int c = 0; c < kNumCams; c++)
                    // (a camera class has ~110 slots: a stray match once gave CCamDriver a 2-slot table, and the real
                    // cockpit camera was never recognised - FH6 stayed flat the whole drive, 2026-12-05)
                    if (v == g_ctrlCams[c] && !g_vtCams[c] && InRdata(q[i + 2]) && SlotCount(q[i + 2]) >= 90) {
                        g_vtCams[c] = q[i + 2];
                        Log("resolver: %s object vtable exe+0x%llx (%u slots)", kCamClasses[c],
                            (unsigned long long)(q[i + 2] - g_base), SlotCount(q[i + 2]));
                    }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    // the active camera: one of ours if any were learnt, else any camera-sized vtable
    bool anyCam = false;
    for (uintptr_t c : g_vtCams) anyCam |= c != 0;
    for (int pass = 0; pass < 2; pass++)
        for (int k = 0; k < nc; k++) {
            uintptr_t act = 0, avt = 0;
            if (!SafeRead(reinterpret_cast<void*>(cand[k] + MC_ACTIVE), &act, 8) || act < 0x10000000 ||
                !SafeRead(reinterpret_cast<void*>(act), &avt, 8) || !InRdata(avt))
                continue;
            if (pass == 0 ? IsCamVtable(avt) : (!anyCam && SlotCount(avt) >= 90)) return cand[k];
        }
    static int logged;
    if (seen && logged++ < 5)
        Log("ForzaMultiCam: %d control block(s), %d candidate(s), none with a recognised active camera at +0x%zx", seen,
            nc, MC_ACTIVE);
    return 0;
}

bool OrthoRows(const float* m)
{
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            float d = m[r * 4] * m[c * 4] + m[r * 4 + 1] * m[c * 4 + 1] + m[r * 4 + 2] * m[c * 4 + 2];
            if (!std::isfinite(d) || fabsf(d - (r == c ? 1.f : 0.f)) > 0.02f) return false;
        }
    return true;
}

// Diagnostics when the FH5 offsets do not fit: rotations, positions and angle-sized floats in
// the multicam and its active camera, for the next build.
void MultiCamSurvey(uintptr_t mc)
{
    uintptr_t act = 0;
    SafeRead(reinterpret_cast<void*>(mc + MC_ACTIVE), &act, 8);
    for (int which = 0; which < 2; which++) {
        uintptr_t base = which ? act : mc;
        static float f[0x400];
        if (!base || !SafeRead(reinterpret_cast<void*>(base), f, sizeof(f))) continue;
        std::string rot, pos;
        for (int k = 0; k + 16 <= 0x400; k += 4) {   // 16-byte aligned 4x4, rows 0-2 a rotation
            const float* m = f + k;
            if (fabsf(m[15] - 1.f) < 1e-3f && fabsf(m[3]) < 1e-3f && fabsf(m[7]) < 1e-3f && fabsf(m[11]) < 1e-3f &&
                OrthoRows(m) && !(m[0] == 1.f && m[5] == 1.f && m[10] == 1.f)) {
                char b[32];
                snprintf(b, sizeof(b), " +0x%x", k * 4);
                rot += b;
            }
        }
        const double* d = reinterpret_cast<const double*>(f);
        for (int k = 0; k + 3 <= 0x200; k++) {   // world positions as doubles
            double x = d[k], y = d[k + 1], z = d[k + 2];
            if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && fabs(x) < 1e5 && fabs(y) < 1e4 &&
                fabs(z) < 1e5 && fabs(x) + fabs(z) > 10.0 && pos.size() < 600) {
                char b[80];
                snprintf(b, sizeof(b), " +0x%x(%.1f %.1f %.1f)", k * 8, x, y, z);
                pos += b;
                k += 2;
            }
        }
        Log("survey %s %p: rotations at%s", which ? "active camera" : "multicam", (void*)base, rot.empty() ? " none" : rot.c_str());
        Log("survey %s: double triples%s", which ? "active camera" : "multicam", pos.empty() ? " none" : pos.c_str());
    }
}

// FH6 uses FH5's member offsets? View rotation, eye position (double + float copy), FOV.
bool MultiCamLooksRight(uintptr_t mc, bool log)
{
    float v[16], fpos[4], fov = 0.f;
    double dpos[3];
    if (!SafeRead(reinterpret_cast<void*>(mc + MC_VIEW), v, sizeof(v)) ||
        !SafeRead(reinterpret_cast<void*>(mc + MC_POS_D), dpos, sizeof(dpos)) ||
        !SafeRead(reinterpret_cast<void*>(mc + MC_POS_F), fpos, sizeof(fpos)) ||
        !SafeRead(reinterpret_cast<void*>(mc + MC_FOV), &fov, sizeof(fov)))
        return false;
    bool view = OrthoRows(v) && fabsf(v[15] - 1.f) < 1e-3f && fabsf(v[3]) < 1e-3f && fabsf(v[7]) < 1e-3f && fabsf(v[11]) < 1e-3f;
    bool pos = std::isfinite(dpos[0]) && std::isfinite(dpos[1]) && std::isfinite(dpos[2]) && fabs(dpos[0]) < 1e5 &&
               fabs(dpos[2]) < 1e5 && fabs(dpos[0] - fpos[0]) < 1.0 && fabs(dpos[1] - fpos[1]) < 1.0 &&
               fabs(dpos[2] - fpos[2]) < 1.0;
    bool fovOk = fov > 0.2f && fov < 2.6f;
    if (log)
        Log("multicam %p offset check: view +0x%zx %s, position +0x%zx (%.1f %.1f %.1f) vs float +0x%zx (%.1f %.1f %.1f) %s, "
            "fov +0x%zx %.1f deg %s", (void*)mc, MC_VIEW, view ? "ok" : "BAD", MC_POS_D, dpos[0], dpos[1], dpos[2], MC_POS_F,
            fpos[0], fpos[1], fpos[2], pos ? "ok" : "BAD", MC_FOV, fov * 57.29578f, fovOk ? "ok" : "BAD");
    return view && pos && fovOk;
}

// --- water reflections (TEST, 2026-11-07; FH4 fixed the same way): who reads the multicam's FOV through its getter
// (vtable slot 0x98 - it returns +0x690, where the mod writes the wide cull FOV). A thunk passes the caller's rsi (view
// type in FH4's view builder). gh6vr.ini cull_skip=<rva>[:type],... and cull_skip_mode (0 the game's FOV, 1 the eye's
// vertical FOV, 2 its horizontal) - what the listed callers get. RVAs differ between Steam and Game Pass: test only.
using GetFovFn = float(__fastcall*)(void* self);
GetFovFn o_McGetFov;
constexpr size_t MC_SLOT_GET_FOV = 0x98 / 8;
struct CullCaller { volatile LONG64 key; volatile LONG n; volatile LONG overridden; };
CullCaller g_cullCallers[40];
volatile LONG64 g_cullSkip[16];
volatile LONG g_cullSkipN, g_cullSkipMode;
inline LONG64 CullKey(uintptr_t rva, uintptr_t rsi) { return LONG64(rva) << 8 | LONG64(rsi < 0xFF ? rsi : 0xFF); }
bool CullSkipped(uintptr_t rva, uintptr_t rsi)
{
    LONG n = g_cullSkipN;
    LONG64 k = CullKey(rva, rsi);
    for (LONG i = 0; i < n && i < 16; i++) {
        LONG64 sk = g_cullSkip[i];
        if (sk < 0 ? (sk & 0x7FFFFFFFFFFFFF00LL) == (k & 0x7FFFFFFFFFFFFF00LL) : sk == k) return true;
    }
    return false;
}
CullCaller* CullNote(uintptr_t rva, uintptr_t rsi)
{
    LONG64 key = CullKey(rva, rsi);
    for (auto& c : g_cullCallers) {
        if (c.key == key) return &c;
        if (!c.key && !InterlockedCompareExchange64(&c.key, key, 0)) return &c;
        if (c.key == key) return &c;
    }
    return nullptr;
}
float __fastcall Hook_McGetFovR(void* self, uintptr_t rsi, uintptr_t caller)
{
    float fov = o_McGetFov(self);
    uintptr_t rva = caller - g_base;
    CullCaller* cc = CullNote(rva, rsi);
    if (cc) InterlockedIncrement(&cc->n);
    if (g_xrEnabled && CullSkipped(rva, rsi)) {
        LONG m = g_cullSkipMode;
        EyeRender e = g_frameEye;
        float out = 0.f;
        if (m == 0) out = g_gameFov;
        else if (e.eye >= 0) {
            // 1 the eye's vertical, 2 its horizontal, 3 horizontal through the aspect FH6 has (tanH / aspect), 4 the mean
            // of top and bottom (trim makes them differ)
            float asp = g_aspectWritten > 0.3f ? g_aspectWritten : 0.f;
            float t = m == 1 ? fmaxf(e.tanU, e.tanD) : m == 2 ? fmaxf(e.tanL, e.tanR)
                    : m == 3 ? (asp > 0.f ? fmaxf(e.tanL, e.tanR) / asp : 0.f) : 0.5f * (e.tanU + e.tanD);
            if (t > 0.05f && t < 20.f) out = 2.f * atanf(t);
        }
        if (out > 0.2f && out < 3.f) {
            if (cc) InterlockedIncrement(&cc->overridden);
            return out;
        }
    }
    return fov;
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
void CullIniTick(const wchar_t* ini)
{
    LONG sm = LONG(GetPrivateProfileIntW(L"settings", L"cull_skip_mode", 0, ini));
    if (sm != g_cullSkipMode) Log("cull test: skipped callers get %s (cull_skip_mode=%ld)", sm == 1 ? "the eye's vertical FOV" : sm == 2 ? "the eye's horizontal FOV" : sm == 3 ? "horizontal / aspect" : sm == 4 ? "the mean vertical" : "the game's FOV", sm);
    {
        static ULONGLONG lastA;
        ULONGLONG nowA = GetTickCount64();
        EyeRender e = g_frameEye;
        if (sm && nowA - lastA > 15000 && e.eye >= 0) {
            lastA = nowA;
            Log("cull test: eye tan L %.3f R %.3f U %.3f D %.3f, aspect written %.3f, game FOV %.1f deg", e.tanL, e.tanR, e.tanU, e.tanD,
                g_aspectWritten, g_gameFov * 57.29578f);
        }
    }
    g_cullSkipMode = sm;
    {
        DxSetHistDiag(int(GetPrivateProfileIntW(L"settings", L"history_diag", 0, ini)));
        DxSetDescShot(int(GetPrivateProfileIntW(L"settings", L"desc_shot", 0, ini)));
        DxSetHistSwap(int(GetPrivateProfileIntW(L"settings", L"hist_swap", 0, ini)));
        DxSetReflFix(GetPrivateProfileIntW(L"settings", L"reflection_fix", 1, ini) != 0 && !g_safeMode);
        {
            bool mf = GetPrivateProfileIntW(L"settings", L"mark_fix", 1, ini) != 0;
            if (mf != g_markFix) Log("eye split: mark_fix %d", int(mf));
            g_markFix = mf;
        }
        {   // snow_fix: re-read here, so it can be changed while the game runs
            LONG sf = LONG(GetPrivateProfileIntW(L"settings", L"snow_fix", 1, ini));
            if (g_safeMode) sf = 0;
            if (sf != g_snowFix) Log("snow_fix %ld", sf);
            g_snowFix = sf;
        }
        DxSetHistExtra(int(GetPrivateProfileIntW(L"settings", L"hist_extra", 0, ini)));
    }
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
                g_cullSkip[n++] = LONG64(v2) << 8 | LONG64(0x8000000000000000ULL);
            }
        }
        g_cullSkipN = n;
        Log("cull test: cull_skip = %ld caller(s) ('%ls')", n, sk);
    }
    if (o_McGetFov && g_cullSkipN > 0) {   // (only while a cull_skip test runs)
        char line[1100];
        int len = sprintf_s(line, "FOV getter callers (5s):");
        bool any = false;
        for (auto& c : g_cullCallers) {
            if (!c.key) break;
            LONG cn = InterlockedExchange(&c.n, 0), o = InterlockedExchange(&c.overridden, 0);
            any |= cn > 0;
            if (len < 1040) len += sprintf_s(line + len, sizeof(line) - len, " %llx:%llx=%ld/%ld", (unsigned long long)(c.key >> 8),
                                           (unsigned long long)(c.key & 0xFF), cn, o);
        }
        if (any) Log("%s", line);
    }
}

bool BuildVtable()
{
    auto* orig = reinterpret_cast<uintptr_t*>(g_vtMultiCam);
    size_t n = SlotCount(g_vtMultiCam);
    if (n <= MC_SLOT_UPDATE) {
        Log("ForzaMultiCam vtable exe+0x%llx: %zu slots - not hooking", (unsigned long long)(g_vtMultiCam - g_base), n);
        return false;
    }
    g_vtcopy.assign(orig - 1, orig + n);        // keep the RTTI locator
    g_newvt = &g_vtcopy[1];
    o_Update = reinterpret_cast<UpdateFn>(orig[MC_SLOT_UPDATE]);
    g_newvt[MC_SLOT_UPDATE] = reinterpret_cast<uintptr_t>(&Hook_Update);
    {   // the FOV getter (water reflections test): the slot whose function is just "movss xmm0, [rcx+0x690]; ret"
        // (FH6's slot differs from FH4's 0x98). Every slot that reads +0x690 near its start is logged.
        int pick = -1;
        char cands[512] = "";
        int cl = 0;
        for (size_t i = 0; i < n; i++) {
            uint8_t code[24] = {};
            if (!SafeRead(reinterpret_cast<void*>(orig[i]), code, sizeof(code))) continue;
            for (int k = 0; k + 6 <= 24; k++)
                if (code[k] == 0x10 && code[k + 1] == 0x81 && code[k + 2] == 0x90 && code[k + 3] == 0x06 && code[k + 4] == 0 && code[k + 5] == 0) {
                    bool pure = (k == 2 && code[0] == 0xF3 && code[1] == 0x0F && code[8] == 0xC3) ||
                                (k == 2 && code[0] == 0xC5 && code[1] == 0xFA && code[8] == 0xC3);
                    if (cl < 480) cl += sprintf_s(cands + cl, sizeof(cands) - cl, " 0x%zx%s", i * 8, pure ? "(getter)" : "");
                    if (pure && pick < 0) pick = int(i);
                    break;
                }
        }
        void* th = pick >= 0 ? MakeGetFovThunk() : nullptr;
        if (th) {
            o_McGetFov = reinterpret_cast<GetFovFn>(orig[pick]);
            g_newvt[pick] = reinterpret_cast<uintptr_t>(th);
        }
        Log("ForzaMultiCam slots reading the FOV (+0x690):%s - %s", cands[0] ? cands : " none",
            th ? "the getter hooked through the view-type thunk" : "no getter hooked");
    }
    Log("ForzaMultiCam vtable exe+0x%llx copied: %zu slots (FH5: 115), Update = exe+0x%llx",
        (unsigned long long)(g_vtMultiCam - g_base), n, (unsigned long long)(orig[MC_SLOT_UPDATE] - g_base));
    return true;
}

// Still our hooked object? (a world reload - Hot Wheels, Sierra Nueva - rebuilds the cameras)
bool MultiCamAlive(uintptr_t mc)
{
    uintptr_t v = 0;
    return mc && SafeRead(reinterpret_cast<void*>(mc), &v, 8) && v == reinterpret_cast<uintptr_t>(g_newvt);
}

void HookMultiCam(uintptr_t mc)
{
    {
        // candidates for FH6's near / far plane (temporal AA needs the near plane)
        uintptr_t act = *reinterpret_cast<uintptr_t*>(mc + MC_ACTIVE);
        float f[8] = {}, g[8] = {};
        SafeRead(reinterpret_cast<void*>(act + 0x360), f, sizeof(f));
        SafeRead(reinterpret_cast<void*>(mc + 0x6B0), g, sizeof(g));
        Log("camera floats: active +0x360: %g %g %g %g %g %g %g %g | multicam +0x6B0: %g %g %g %g %g %g %g %g",
            f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7]);
    }
    g_mc = mc;
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(mc), static_cast<LONG64>(reinterpret_cast<uintptr_t>(g_newvt)));
    Log("hooked ForzaMultiCam %p", (void*)mc);
}

// --- hotkeys (ported from FH4) --------------------------------------------------------------
// Every mod hotkey is handled in a low-level keyboard hook and SWALLOWED (down, repeats and
// up) while FH6 has focus, so the game never sees it: Forza switches its input mode on any
// keyboard key and ignores the wheel/controller for a second or two. Ctrl/Shift/Alt are
// held back until we know whether the next key makes one of our combos; if not they are
// replayed (SendInput, tagged kInjectTag). Button boxes send instant taps, which polling
// misses - the hook sees every event. Combos come from gh6vr.ini [hotkeys].
bool GameFocused()
{
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

volatile LONG g_seatPresses[4];
volatile LONG g_panelPresses, g_recenterEvents, g_vrEvents, g_flatToggled, g_fpsEvents, g_taaEvents, g_perfEvents, g_hudDefEvents;
volatile LONG g_resTestEvents;     // render_size_test
volatile LONG g_resStressEvents;   // render_size_stress
volatile LONG g_fovBackEvents;   // the menu's Foveated rendering row, left: one level down (2026-12-11)
volatile LONG g_sharpEvents[2], g_fovEvents, g_consoleToggle, g_stableEvents, g_capEvents, g_shotEvents, g_warpEvents;
// Panel calibration (calibration hotkey). While on, the calibration keys are swallowed: Tab
// picks the panel, arrows move the capture rect (Shift x10), Ctrl+arrows resize it,
// Alt+arrows move the panel in the cockpit, PgUp/PgDn farther/nearer, +/- panel size,
// Ctrl+PgUp/PgDn background behind the panels brighter / darker.
// Leaving saves gh6vr_panels.ini.
volatile bool g_calib;
volatile int g_calibPanel;
volatile LONG g_calibBeep, g_calibToggled;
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
    float step = g_modShift ? 10.f : 1.f;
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
        if (ctrl) XrPanelDim(p, -0.05f);                                  // more background (darker)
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

enum HotAction {
    HK_VR, HK_RECENTER, HK_SEAT_FWD, HK_SEAT_BACK, HK_SEAT_UP, HK_SEAT_DOWN, HK_PANELS, HK_CALIB,
    HK_FLAT, HK_FPS, HK_TAA, HK_TAA_SHARPER, HK_TAA_SOFTER, HK_FOVEATED, HK_CONSOLE, HK_STABLE, HK_CAPTURE, HK_PERF, HK_HUD_DEFAULT, HK_SHOT, HK_WARP, HK_HIDE_HUD,
    HK_RES_TEST, HK_RES_STRESS, HK_MENU, HK_MENU_UP, HK_MENU_DOWN, HK_MENU_LEFT, HK_MENU_RIGHT, HK_MENU_ENTER, HK_MENU_BACK,
    HK_PAD_A, HK_PAD_B, HK_PAD_X, HK_PAD_Y, HK_PAD_LB, HK_PAD_RB, HK_PAD_BACK, HK_PAD_START, HK_PAD_LS, HK_PAD_RS, HK_PAD_LT, HK_PAD_RT,
    HK_PAD_UP, HK_PAD_DOWN, HK_PAD_LEFT, HK_PAD_RIGHT,
    HK_MODE_UP, HK_MODE_DOWN, HK_MODE_LEFT, HK_MODE_RIGHT, HK_MODE_RISE, HK_MODE_LOWER,
    HK_MODE_HIDE_UI, HK_MODE_LB, HK_MODE_RB, HK_COUNT
};
struct HotDef { const wchar_t* key; const wchar_t* def; };
// Defaults include GrayHorizon's FH4 button-box bindings (Alt+F17..F20, F20).
const HotDef kHotDefs[HK_COUNT] = {
    {L"vr_toggle", L"F8"},
    {L"recenter", L"Ctrl+Space"},
    {L"seat_forward", L"Ctrl+Up"},
    {L"seat_back", L"Ctrl+Down"},
    {L"seat_up", L"Ctrl+PgUp"},
    {L"seat_down", L"Ctrl+PgDn"},
    {L"panels", L"F11"},
    {L"calibration", L""},
    {L"flat_view", L""},
    {L"fps", L"F5"},
    {L"anti_aliasing", L""},       // in the menu (HotInMenu): no hotkey
    {L"taa_sharper", L""},
    {L"taa_softer", L""},
    {L"foveated", L""},
    {L"console", L"F9"},
    {L"stable_camera", L""},
    {L"frame_capture", L"F4"},
    {L"performance", L"F6"},
    {L"hud_save_default", L""},
    {L"screenshot", L"F3"},
    {L"afr_warp", L""},
    {L"hide_hud", L""},           // Hide HUD (menu row too)
    {L"render_size_test", L""},   // (test: no key by default since 2026-12-21 - bind one in [hotkeys]) live render size test (2026-12-04, FH4 port): 80% of the size and back
    {L"render_size_stress", L""},   // (test: no key by default since 2026-12-21 - bind one in [hotkeys]) stress test (2026-12-04): render_size_test every 3 s, 120 times; again = stop
    // the menu: its controls only act (and only stop reaching the game) while it is open; "XInput" = any Xbox-style pad
    {L"menu", L"F12"},   // easy to find by touch with a headset on (stable camera had it; that is in the menu now)
    {L"menu_up", L"Up, XInput:HatUp"},
    {L"menu_down", L"Down, XInput:HatDown"},
    {L"menu_left", L"Left, XInput:HatLeft"},
    {L"menu_right", L"Right, XInput:HatRight"},
    {L"menu_enter", L"Enter, XInput:B1"},
    {L"menu_back", L"Esc, XInput:B2"},
    // the wheel as a pad (ghwheelpad.inc): controller buttons that are the virtual pad's A / B / X / Y, hidden from the game
    {L"pad_a", L""},
    {L"pad_b", L""},
    {L"pad_x", L""},
    {L"pad_y", L""},
    {L"pad_lb", L""},       // bumpers
    {L"pad_rb", L""},
    {L"pad_back", L""},     // View / Back (hides the photo mode interface)
    {L"pad_start", L""},    // Menu / Start
    {L"pad_ls", L""},       // stick clicks (right: the drone's turbo)
    {L"pad_rs", L""},
    {L"pad_lt", L""},       // triggers, pressed all the way
    {L"pad_rt", L""},
    {L"pad_up", L""},       // d-pad (2026-12-21)
    {L"pad_down", L""},
    {L"pad_left", L""},
    {L"pad_right", L""},
    // the wheel pad's own controls, only in the drone / photo mode / Forzavista (hidden from the game only then): the
    // d-pad's four directions (up / down = right stick up / down, left / right = left stick) and up / down (the bumpers or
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

#define GH_JOY_FOCUSED() GameFocused()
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
    Log("config: hotkeys loaded (gh6vr.ini [hotkeys])");
    WheelPadLoad(ini);   // before JoyStart: the wheel pad may need the joystick thread
    JoyStart(ini);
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

constexpr ULONG_PTR kInjectTag = 0x46483656;   // 'FH6V'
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
// Keys that step a value keep stepping while held (Windows auto-repeat reaches the hook as
// more key-downs). check=true only answers whether the action is one of them.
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
    case HK_VR: InterlockedIncrement(&g_vrEvents); break;
    case HK_RECENTER: InterlockedIncrement(&g_recenterEvents); break;
    case HK_SEAT_FWD: InterlockedIncrement(&g_seatPresses[0]); break;
    case HK_SEAT_BACK: InterlockedIncrement(&g_seatPresses[1]); break;
    case HK_SEAT_UP: InterlockedIncrement(&g_seatPresses[2]); break;
    case HK_SEAT_DOWN: InterlockedIncrement(&g_seatPresses[3]); break;
    case HK_PANELS: InterlockedIncrement(&g_panelPresses); break;
    case HK_CALIB: g_calib = !g_calib; InterlockedIncrement(&g_calibToggled); break;
    case HK_FLAT: g_flatView = !g_flatView; InterlockedIncrement(&g_flatToggled); break;
    case HK_FPS: InterlockedIncrement(&g_fpsEvents); break;
    case HK_PERF: InterlockedIncrement(&g_perfEvents); break;
    case HK_HUD_DEFAULT: InterlockedIncrement(&g_hudDefEvents); break;
    case HK_TAA: InterlockedIncrement(&g_taaEvents); break;
    case HK_TAA_SHARPER: InterlockedIncrement(&g_sharpEvents[0]); break;
    case HK_TAA_SOFTER: InterlockedIncrement(&g_sharpEvents[1]); break;
    case HK_FOVEATED: InterlockedIncrement(&g_fovEvents); break;
    case HK_CONSOLE: InterlockedIncrement(&g_consoleToggle); break;
    case HK_STABLE: InterlockedIncrement(&g_stableEvents); break;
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
                    if (GameFocused() && g_heldCount < 6) {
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
            } else if (a >= 0 && GameFocused()) {
                HotStep(a);
            }
            return 1;
        }
        bool ctrl = g_modCtrl, shift = g_modShift, alt = g_modAlt;
        bool mine = GameFocused();
        // calibration keys never reach the game while calibrating
        bool calibVk = vk == VK_TAB || vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
                       vk == VK_PRIOR || vk == VK_NEXT || vk == VK_OEM_PLUS || vk == VK_ADD ||
                       vk == VK_OEM_MINUS || vk == VK_SUBTRACT || vk == VK_F1;
        int act = mine ? FindHotAction(uint8_t(vk), uint8_t((ctrl ? MODK_CTRL : 0) | (shift ? MODK_SHIFT : 0) |
                                                             (alt ? MODK_ALT : 0)))
                       : -1;
        if (!mine) {
        } else if (g_calib && calibVk && act != HK_CALIB && !(g_ghMenuOpen && act >= HK_MENU)) {
            CalibKey(vk, alt);
            repeatAct[vk] = vk == VK_TAB || vk == VK_F1 ? -1 : kRepeatCalib;   // Tab switches panel: no repeat
            repeatAlt[vk] = alt;
        } else {
            repeatAct[vk] = HotStep(act, true) ? act : -1;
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

void SaveSetting(const wchar_t* key, const wchar_t* value)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    WritePrivateProfileStringW(L"settings", key, value, ini);
}

#define GH_MENU_GAME "FH6"
#define GH_MENU_MENU_SIZE   // Picture / View: "Menu size" (XrMenuZoom)
#define GH_MENU_PHOTOS   // View > "3D photos": the 3D photo viewer (xrhook ghphoto.inc, 2026-12-11)
#define GH_MENU_CAR_EXPO   // the main page's "Car exposure" row (2026-11-17)
#define GH_MENU_GLOBAL_EXPO   // the Video page's "Exposure (global)" row (2026-12-04)
// ==== in-headset Video > Resolution / Trim pages (FH4 port, 2026-12-04) ===============================================
// FH6 resizes safely while driving (120 live changes in a stress test, 12-04, where FH4 crashed 1 in 30-100 outside a
// pause), so a change here applies by itself 1.5 s after the last press - no Apply row and no pause. The upscaler and
// DLSS preset rows still apply at the next start, and learning mode and the Half rate row come later.
#define GH_MENU_RES
#define GH_MENU_HALF    // the Video page's Half rate row, live (12-04)
#define GH_MENU_LEARN   // the Resolution page's Learning mode page, live (12-04)
#define GH_MENU_WELCOME // the new-headset welcome: trim, upscaler, then learning mode (12-04)
// ... opened once the player drives (the game's HUD scene, the game in front): at the boot and title screens the menu took
// the buttons the game needs to get in, and the trim is applied in the game's pause (GrayHorizon 2026-12-04)
bool WelcomeReady()
{
    char sc[64];
    return ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "Hud") && (GameFocused() || XrHeadsetFocused());
}
#define GH_MENU_WELCOME_READY() WelcomeReady()
#define GH_MENU_FULL_OUT_OF_REACH() XrFullRateOutOfReach()   // (the summary: no full-rate choice then)
#define GH_MENU_LEARN_DONE // learning mode's summary page, at the pause after it ends (from FH4, 2026-12-06)
bool LearnDoneReady()   // the game's pause menu, the game in front
{
    char sc[64];
    return ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "PauseMenuTiled") && (GameFocused() || XrHeadsetFocused());
}
#define GH_MENU_LEARN_DONE_READY() LearnDoneReady()
#define GH_MENU_APPLY   // GrayHorizon (12-04): an Apply row like FH4 - no auto-apply while the menu is open
#define GH_MENU_APPLY_LABEL "Apply"
#define GH_MENU_TRIM_APPLY_LABEL "Apply (game will pause)"   // (a new picture shape: paused, so the HUD is laid out again)
// this headset (FH6 learns its id at the first headset frame, g_launchHeadset stays empty)
const wchar_t* HsId() { return g_headsetNow[0] ? g_headsetNow : g_launchHeadset; }
struct LiveTrim { bool chg; float t[4]; UINT fw, fh; bool full; };   // a new trim (top, bottom, nose side, outer) and the untrimmed size
// (full: a new untrimmed size with the trim kept - given exactly too, 2026-12-17: scaled from the rounded headset images
// it drifted, 7232 tall became 7200, and learning mode's drive check never saw its planned size)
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
// stays as it is (a size or scale picked by Automatic or learning is kept). False = no usable size.
bool LiveTarget(const wchar_t* ini, UINT* ow, UINT* oh, UINT* rw, UINT* rh, float* use, float* scIni, LiveTrim* lt = nullptr)
{
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh)) return false;
    wchar_t txt[32];
    int uw = 0, uh = 0;
    bool own = HsOwnRes(ini, txt, 32, &uw, &uh);
    LiveTrim tl{};   // the trim: a change from the one in use counts; the headset image is the untrimmed size trimmed anew
    IniTrims(ini, tl.t);
    float cur[4] = {};
    XrTrim(&cur[0], &cur[1]);
    XrTrimSides(&cur[2], &cur[3]);
    for (int i = 0; i < 4; i++)
        if (fabsf(tl.t[i] - cur[i]) > 0.0005f) tl.chg = true;
    // learning mode's drive (FH4 port 2026-12-04, no restarts): its planned size and render scale, whatever the tables say
    int tuW = 0, tuH = 0, tst = 0, tmx = 0;
    float tuSc = 0.f;
    bool thalf = false;
    bool tuneOn = XrTuneStatus(&tst, &tmx, &thalf);
    bool tune = tuneOn && XrTuneDrive(ini, &tuW, &tuH, &tuSc);
    if (tuneOn && !tune) return false;   // (its plan is for the other rate: the rate switch comes first)
    {   // learning mode just ended (done or stopped): the tables' size and render scale apply again, even when they are the
        // values from before it (FH4: done at 100%, the game stayed at the last drive's 50%)
        static bool wasTune;
        if (wasTune && !tuneOn) {
            g_resStart[0] = 0;
            g_iniScaleStart = 9.f;
            Log("live size: learning mode ended - its result (the headset's own size and render scale) applies now");
        }
        wasTune = tuneOn;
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
// Applied at once (FH6): the headset size first (dxhook takes it at the resize), then the render size; the trim goes in
// right after the request, before the game's next frame resizes.
volatile LONG g_liveBusy;   // a change asked for, not there yet
volatile bool g_resStressOn;   // the render size stress test runs: LiveScaleTick stays out of it
ULONGLONG g_liveAt;
// HUD relayout (GrayHorizon 2026-12-04): after a live change of the picture's SHAPE (a trim change, 5864x2344 -> 5864x3328), FH6
// keeps drawing its HUD where it sat on the old shape until its UI is laid out again - a pause does that - so the HUD
// panels cut out the wrong areas. Once the change is in, the VR menu is closed and the game is driving with its window
// in front, the mod opens the pause menu and closes it again (Esc, Esc - FH4's PausedResize keys).
volatile LONG g_relayoutWant, g_relayoutBusy;
void RelayoutEsc()
{
    for (int t = 0; t < 100 && (g_modCtrl || g_modShift || g_modAlt); t++) Sleep(20);   // (the player's modifiers up first)
    std::vector<INPUT> in;
    AddKey(in, VK_ESCAPE, 0x01, 0, false);
    SendKeys(in);
    Sleep(60);
    in.clear();
    AddKey(in, VK_ESCAPE, 0x01, 0, true);
    SendKeys(in);
}
bool RelayoutWaitScene(const char* want, DWORD ms, bool match)
{
    char sc[64];
    for (DWORD t = 0; t < ms; t += 20) {
        if (ReadUiScene(sc, sizeof(sc)) && (strcmp(sc, want) == 0) == match) return true;
        Sleep(20);
    }
    return false;
}
DWORD WINAPI RelayoutThread(LPVOID)
{
    RelayoutEsc();
    if (!RelayoutWaitScene("PauseMenuTiled", 2000, true)) {
        char sc[64] = "";
        ReadUiScene(sc, sizeof(sc));
        Log("hud relayout: Esc did not open the pause menu (scene '%s') - pause once to put the HUD right", sc);
        XrToast("Pause once to line the HUD up again");
    } else {
        Sleep(250);   // (the menu settled: its layout pass has run)
        char sc[64] = "";
        if (ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "PauseMenuTiled")) {
            RelayoutEsc();
            bool closed = RelayoutWaitScene("PauseMenuTiled", 2000, false);
            Log("hud relayout: pause menu opened and %s - the HUD is laid out for the new picture shape", closed ? "closed" : "NOT closed (left open)");
        }
    }
    InterlockedExchange(&g_relayoutBusy, 0);
    return 0;
}
void RelayoutTick()
{
    if (!g_relayoutWant || g_liveBusy || g_ghMenuOpen || g_relayoutBusy) return;
    char sc[64];
    if (!ReadUiScene(sc, sizeof(sc)) || strcmp(sc, "Hud")) return;   // (in a menu already: closing it lays the HUD out)
    if (!GameFocused()) return;
    InterlockedExchange(&g_relayoutWant, 0);
    InterlockedExchange(&g_relayoutBusy, 1);
    HANDLE t = CreateThread(nullptr, 0, RelayoutThread, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    else InterlockedExchange(&g_relayoutBusy, 0);
}
bool LiveApply(UINT w, UINT h, float use, UINT ow, UINT oh, bool upOn, const LiveTrim& lt)
{
    for (int i = 0; i < 75 && !XrResizeSettled(); i++) Sleep(20);   // (one change at a time: XrResizeSettled)
    if (!XrResizeSettled()) {
        Log("live size: the last change is still finishing - %ux%u not asked for yet", w, h);
        return false;
    }
    unsigned co = 0, coh = 0, gw = 0, gh = 0;
    if (!HsNow(&co, &coh) || !DxGameSize(&gw, &gh)) return false;
    if (w == gw && h == gh) w = upOn && w + 8 > ow ? w - 8 : w + 8;   // (narrower when wider would pass the headset image:
    // render scale 1.00 made it 8 wider than the upscaler's output and the headset froze - FH6 Game Pass learning drive 4, 2026-12-16)
    // (the render size has to change, or the game does not resize)
    bool hsChg = upOn && (ow != co || oh != coh);
    if (hsChg) XrToolkitRestartWarn(ow, oh);   // (a restart coming: said first)
    if (hsChg) DxSetHeadsetSize(ow, oh);
    if (!DxRequestRenderSize(w, h)) {
        if (hsChg) DxSetHeadsetSize(0, 0);
        return false;
    }
    if (lt.chg || lt.full) XrSetTrimLive(lt.t[0], lt.t[1], lt.t[2], lt.t[3], lt.fw, lt.fh);
    InterlockedExchange(&g_liveBusy, 1);
    g_liveAt = GetTickCount64();
    Log("live size: headset images %ux%u (now %ux%u), render %ux%u (now %ux%u), scale %.2f%s - applied now", ow, oh, co, coh, w, h,
        gw, gh, use, lt.chg ? ", new trim" : "");
    return true;
}
bool g_liveFromMenu;   // the menu's Apply started the change: toast when it is there
void ResMenuApply();
bool ShapeChanges(UINT ow, UINT oh);   // below
volatile extern int g_rateApply;
extern ULONGLONG g_rateApplyAt;
void MenuWelcome();   // ghmenu.inc (below): open the welcome pages at the menu's next pass
void LiveScaleTick()
{
    if (g_rateApply >= 0 && !g_liveBusy) {   // half rate switched from the menu: each rate keeps its own size and render scale
        if (int(g_halfRate) == g_rateApply) {
            g_rateApply = -1;
            ResMenuApply();   // (nothing when they match)
        } else if (GetTickCount64() - g_rateApplyAt > 5000) {
            g_rateApply = -1;
        }
    }
    static ULONGLONG last, pendAt;
    static UINT pendW, pendH, pendOw, pendOh;
    static bool applied, learnApplied, hsSwitch;
    if (XrTakeHeadsetSwitch() && g_xrEnabled) {   // live module swap (2026-12-04): this headset's own settings, now
        if (XrSetupStartEnd()) {   // a headset with no settings yet, measured now: the welcome (trim, upscaler, then learning mode)
            Log("welcome: new headset measured - the welcome pages open (learning mode starts from them)");
            MenuWelcome();
            return;
        }
        hsSwitch = true;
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
        Log("live size: module swap - applying %ls's own size, trim and render scale", HsId());
    }
    ULONGLONG now = GetTickCount64();
    if (now - last < 250 || g_iniScaleStart < 0.f || !g_resStartSet || !g_xrEnabled) return;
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
    bool there = w == gw && h == gh && ow == co && oh == coh && !lt.chg;
    if (g_resStressOn) return;   // (the stress test changes the size outside the ini: not put back under it)
    if (g_liveBusy) {   // a change under way: until it is there (or 4 s)
        if (!there && now - g_liveAt < 4000) return;
        InterlockedExchange(&g_liveBusy, 0);
        XrTrimFreshEnd();
    }
    if (there) {   // the ini's values are the ones in use
        if (hsSwitch && !g_liveBusy) {
            hsSwitch = false;
            if (applied || g_liveFromMenu) XrToastFor(4000, "Switched to this headset's own settings");
        }
        if ((applied || g_liveFromMenu) && upOn) DxSetUpscaleScale(use);
        if ((applied || g_liveFromMenu) && !learnApplied)
            XrToast(upOn ? "Size per eye %ux%u, render scale %.0f%%" : "Size per eye %ux%u", ow, oh, use * 100.f);
        applied = g_liveFromMenu = learnApplied = false;
        if (upOn) g_iniScaleStart = scIni;
        wchar_t txt[32];
        int uw = 0, uh = 0;
        HsOwnRes(ini, txt, 32, &uw, &uh);
        wcscpy_s(g_resStart, txt);
        pendW = pendH = pendOw = pendOh = 0;
        return;
    }
    if (pendW != w || pendH != h || pendOw != ow || pendOh != oh) {   // a new target: wait for the presses to stop
        pendW = w, pendH = h, pendOw = ow, pendOh = oh, pendAt = now;
        return;
    }
    if (g_ghMenuOpen || now - pendAt < 1500 || g_relayoutBusy) return;   // (menu open: its Apply row does it)
    if (hsSwitch && g_rateApply < 0) {   // module swap: everything this headset keeps, as the menu's Apply does it
        ResMenuApply();
        applied = true;
        return;
    }
    if (!XrResizeSettled()) return;   // (the last change's old images still go: the next pass)
    if (lt.chg && ShapeChanges(ow, oh)) {   // a new trim: the Trim page's "Apply (game will pause)" does it, not this
        static UINT saidW, saidH;
        if (saidW != ow || saidH != oh) {
            saidW = ow, saidH = oh;
            Log("live size: a new trim waits for Apply on the Trim page (it pauses the game)");
        }
        return;
    }
    if (LiveApply(w, h, use, ow, oh, upOn, lt)) {
        applied = true;
        int st = 0, mx = 0;
        bool hf = false;
        // (GrayHorizon 2026-12-04: a learning step's change hitches the picture for a moment - say it was us)
        if (XrTuneStatus(&st, &mx, &hf)) learnApplied = true, XrToastFor(2500, "Learning mode adjusting...");
    } else
        pendAt = now;   // (a change already pending in the game: tried again in 1.5 s)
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
bool ResMenuBusy() { return g_liveBusy != 0; }
// A new picture SHAPE (a trim change) is applied inside a pause (GrayHorizon 2026-12-04, "Apply (game will pause)"): FH6 lays
// its HUD out for the picture's shape only when its UI changes, so after a live shape change the HUD panels cut out the
// wrong areas until the next pause. The mod opens the pause menu, makes the change there and closes it again.
struct PaJob { UINT w, h, ow, oh; float use; bool upOn; LiveTrim lt; };
bool ShapeChanges(UINT ow, UINT oh)
{
    unsigned co = 0, coh = 0;
    return HsNow(&co, &coh) && co && coh && ow && oh && fabsf(float(ow) / float(oh) / (float(co) / float(coh)) - 1.f) > 0.02f;
}
DWORD WINAPI PausedApplyThread(LPVOID p)
{
    PaJob j = *static_cast<PaJob*>(p);
    delete static_cast<PaJob*>(p);
    RelayoutEsc();
    bool paused = RelayoutWaitScene("PauseMenuTiled", 2000, true);
    if (paused) Sleep(300);   // (the pause settled)
    else Log("live size: Esc did not open the pause menu - the new shape applies without it");
    bool ok = LiveApply(j.w, j.h, j.use, j.ow, j.oh, j.upOn, j.lt);
    if (ok) {
        g_liveFromMenu = true;
        for (int i = 0; i < 150; i++) {   // up to 3 s for the game to take the new size
            unsigned gw = 0, gh = 0;
            if (DxGameSize(&gw, &gh) && gw == j.w && gh == j.h) break;
            Sleep(20);
        }
        Sleep(400);   // (the headset images follow at the next frames)
    }
    char sc[64] = "";
    if (paused && ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "PauseMenuTiled")) {
        RelayoutEsc();
        RelayoutWaitScene("PauseMenuTiled", 2000, false);
    }
    if (!paused && ok) XrToast("Pause once to line the HUD up again");
    Log("live size: new picture shape %s%s", ok ? "applied" : "NOT applied", paused ? " inside a pause (the HUD is laid out again)" : "");
    InterlockedExchange(&g_relayoutBusy, 0);
    return 0;
}
void ResMenuApply()   // the Apply row: at once (FH6 needs no pause - but a new picture shape gets one, above)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    UINT ow = 0, oh = 0, w = 0, h = 0;
    float use = 0.f, scIni = -1.f;
    LiveTrim lt{};
    if (g_liveBusy || g_relayoutBusy || !LiveTarget(ini, &ow, &oh, &w, &h, &use, &scIni, &lt)) return;
    char sc[64];
    if (ShapeChanges(ow, oh) && ReadUiScene(sc, sizeof(sc)) && !strcmp(sc, "Hud") && GameFocused()) {
        InterlockedExchange(&g_relayoutBusy, 1);
        HANDLE t = CreateThread(nullptr, 0, PausedApplyThread, new PaJob{w, h, ow, oh, use, scIni >= 0.f, lt}, 0, nullptr);
        if (t) {
            CloseHandle(t);
            return;
        }
        InterlockedExchange(&g_relayoutBusy, 0);
    }
    if (LiveApply(w, h, use, ow, oh, scIni >= 0.f, lt)) g_liveFromMenu = true;
}
// (learning mode and the Half rate row: later in the FH6 port - the menu file needs them to exist)
// Half rate row (Video): on / off at once (xrhook XrApplyHalfRate, between headset frames). half_rate=auto (FH6's
// default): saved as this headset's own choice ([headset_<id>] rate, as learning mode keeps it), so auto stays; a
// half_rate=0 / 1 the player set is changed. Each rate has its own size table and render scale: applied once the switch is
// in (g_rateApply, LiveScaleTick). Not during a learning drive (its plan is per rate).
volatile int g_rateApply = -1;
ULONGLONG g_rateApplyAt;
void MenuHalfToggle()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int lst = 0, lmx = 0;
    bool lhf = false;
    if (XrTuneStatus(&lst, &lmx, &lhf)) {
        XrToast("Learning mode is running:\nstop it first to change half rate");
        return;
    }
    if (g_safeMode || !g_xrEnabled) return;
    bool on = !g_halfRate;
    if (g_halfRateAuto && HsId()[0]) {
        wchar_t sec[96];
        swprintf_s(sec, L"headset_%ls", HsId());
        WritePrivateProfileStringW(sec, L"rate", on ? L"half" : L"full", ini);
        WritePrivateProfileStringW(L"settings", L"half_rate_auto", on ? L"1" : L"0", ini);
    } else {
        WritePrivateProfileStringW(L"settings", L"half_rate", on ? L"1" : L"0", ini);
    }
    XrRequestHalfRate(on);
    g_rateApply = on ? 1 : 0, g_rateApplyAt = GetTickCount64();
    Log("menu: half rate %s%s", on ? "on" : "off", g_halfRateAuto ? " (this headset's choice, half_rate auto)" : "");
}
// Learning mode page (FH4 port, 2026-12-04): set the trim and the upscaler first (they decide what there is to learn), then
// Start. Every drive applies at once ("Learning mode adjusting..."); Stop goes back to the sizes in the tables (at once).
// The rate: FH6's own rate check after drive 1 (half_rate=auto) switches it live.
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
        g_resStart[0] = 0;        // (the tables' size and render scale again)
        g_iniScaleStart = 9.f;
        XrToast("Learning mode stopped");
        return;
    }
    if (XrTuneStartLive()) XrToast("Learning mode active.\nJust drive.");
}
int ResMenuAutoHalf() { return 1; }   // (FH6: the rate comes from its own rate check - no auto_half row)
void ResMenuAutoHalfStep(int) {}
// The two results (each rate keeps its own size and render scale): Enter switches to that rate - its size at once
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
// Learning mode while driving (GrayHorizon 2026-12-04): "Learning mode active" flashed for half a second every 30 s, and for
// 1.5 s whenever the game comes back from a pause or menu.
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
    char scn[64];
    bool menu = (ReadUiScene(scn, sizeof(scn)) && strcmp(scn, "Hud")) || g_ghMenuOpen;   // (read only: no scene-hold state)
    if (!on || menu) {
        if (menu) wasMenu = true;
        return;
    }
    if (!wasMenu && now - last < 30000) return;
    if (XrToastShowing()) return;   // (another message first: this one comes right after it)
    bool back = wasMenu;
    wasMenu = false;
    last = now;
    XrToastFor(back ? 1500 : 500, "Learning mode active");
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
bool ResMenuSizes(UINT* ow, UINT* oh, UINT* rw, UINT* rh);   // (below)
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

#include "ghmenu.inc"   // the in-headset menu
// Trim preview (2026-12-04): on while the Trim page is open (the edges a press changes come at once, ResMenuTrimStep);
// off when the page or the menu closes - the real resize follows (Apply, or by itself after the menu closes).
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

// Acts on what the keyboard hook caught; tones and headset text happen here, off the hook.
DWORD WINAPI Hotkeys(LPVOID)
{
    for (;;) {
        Sleep(30);
        MenuTick();   // first: what the menu fires is acted on below in this same pass
        for (LONG n = InterlockedExchange(&g_vrEvents, 0); n > 0; n--) {
            g_xrEnabled = !g_xrEnabled;
            g_autoXrDone = true;
            Log("hotkey: OpenXR output %s", g_xrEnabled ? "ON" : "off");
            Tone(g_xrEnabled ? 1500 : 700, 120);
        }
        for (LONG n = InterlockedExchange(&g_recenterEvents, 0); n > 0; n--) {
            XrRequestRecenter();   // no headset text: the view jumps, that's feedback enough
            Log("hotkey: recenter");
            Tone(1600, 80);
        }
        {
            const float df[4] = {0.01f, -0.01f, 0.f, 0.f}, du[4] = {0.f, 0.f, 0.01f, -0.01f};
            for (int i = 0; i < 4; i++)
                for (LONG n = InterlockedExchange(&g_seatPresses[i], 0); n > 0; n--) {
                    XrAdjustSeat(df[i], du[i]);
                    XrStatusInfo st;
                    XrGetStatus(&st);
                    if (!g_ghMenuOpen)   // the menu shows it: no message while it is open
                        XrToast("Seat: forward %+.0f cm, up %+.0f cm", st.seatFwd * 100.f, st.seatUp * 100.f);
                    Tone(i % 2 ? 900 : 1300, 40);
                }
        }
        for (LONG n = InterlockedExchange(&g_flatToggled, 0); n > 0; n--) {
            Log("hotkey: flat view %s", g_flatView ? "ON" : "off");
            if (g_flatView) { Tone(1200, 70); Tone(800, 90); } else { Tone(800, 70); Tone(1200, 90); }
        }
        if (InterlockedExchange(&g_perfEvents, 0) > 0) {
            Tone(XrPerfToast() ? 1000 : 700, 60);
        }
        for (LONG n = InterlockedExchange(&g_fpsEvents, 0); n > 0; n--) {
            g_fpsOsd = !g_fpsOsd;
            Log("hotkey: fps display %s", g_fpsOsd ? "ON" : "off");
            Tone(g_fpsOsd ? 800 : 500, 80);
        }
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
                void XrSavePanelMode();
                XrSavePanelMode();   // calibration switched all panels on
                Log("calibration OFF - saved %s", XrHudSavedFor());
                XrToast("HUD saved %s", XrHudSavedForShown());
                Tone(1500, 120); Tone(1200, 120); Tone(900, 160);
            }
        }
        if (InterlockedExchange(&g_calibBeep, 0)) {
            InterlockedIncrement(&g_calibHelp);   // the display follows the key just pressed
            Tone(1000 + 100 * g_calibPanel, 60);
        }
        for (LONG n = InterlockedExchange(&g_panelPresses, 0); n > 0; n--) {
            int off = XrCyclePanels();
            Log("hotkey: speedometer element %s", off ? "hidden" : "shown");
            // (no toast since 2026-11-16 - GrayHorizon: the change shows by itself)
            Tone(off ? 900 : 1500, 60);
        }
        for (LONG n = InterlockedExchange(&g_taaEvents, 0); n > 0; n--) {
            if (DlssActive()) {   // the upscaler does the anti-aliasing; the temporal AA never runs with it
                Log("hotkey: anti-aliasing key ignored - the upscaler does the anti-aliasing");
                if (!g_ghMenuOpen) XrToast("Anti-aliasing is done by the upscaler");
                Tone(700, 120);
                continue;
            }
            g_taaWanted = !g_taaWanted;
            TaaSet(g_taaWanted, g_taaFeedback);
            SaveSetting(L"anti_aliasing", g_taaWanted ? L"1" : L"0");
            Log("hotkey: temporal AA %s", g_taaWanted ? "ON" : "off");
            if (!g_ghMenuOpen) XrToast("Anti-aliasing: %s", GhTr(g_taaWanted ? "ON" : "off"));
            if (g_taaWanted) { Tone(900, 70); Tone(1400, 90); } else { Tone(1400, 70); Tone(900, 90); }
        }
        // sharpening, 0.1 steps (saved to the ini): of the upscaler's image while one is on, of the
        // temporal AA otherwise
        for (int dir = 0; dir < 2; dir++)
            for (LONG n = InterlockedExchange(&g_sharpEvents[dir], 0); n > 0; n--) {
                bool up = DlssActive();
                float v = floorf((up ? UpSharpness() : TaaSharpness()) * 10.f + 0.5f) / 10.f + (dir ? -0.1f : 0.1f);
                if (v < 0.f) v = 0.f;
                if (up) UpSetSharpness(v);
                else TaaSetSharpness(v);
                v = up ? UpSharpness() : TaaSharpness();
                wchar_t b[16];
                swprintf_s(b, L"%.1f", v);
                SaveSetting(up ? L"upscale_sharpness" : L"taa_sharpness", b);
                Log("hotkey: %s sharpness %.1f", up ? "upscaler" : "TAA", v);
                if (!g_ghMenuOpen) XrToast(up ? "Upscaler sharpness %.1f" : "Anti-aliasing sharpness %.1f", v);
                Tone(DWORD(600 + 500 * v), 70);
            }
        for (LONG n = InterlockedExchange(&g_stableEvents, 0); n > 0; n--) {
            g_stableCam = !g_stableCam;
            SaveSetting(L"stable_camera", g_stableCam ? L"1" : L"0");
            Log("hotkey: stable camera %s (car %s)", g_stableCam ? "ON" : "off", g_car ? "found" : "not found yet");
            if (!g_ghMenuOpen)
                XrToast(!g_stableCam ? "Stable camera: off" : g_car ? "Stable camera: ON" : "Stable camera: ON (finding the car - drive a bit)");
            Tone(g_stableCam ? 1500 : 700, 120);
        }
        {   // render size stress test (2026-12-04): is FH6 safe to resize while driving? (FH4 crashed 1 in 30-100 - not paused)
            static int left;              // flips still to do
            static ULONGLONG nextMs;
            static int vram0, n0;
            if (InterlockedExchange(&g_resStressEvents, 0) > 0) {
                if (left) {
                    Log("render size stress: stopped by the key, %d flips left", left);
                    XrToast("Render size stress: stopped");
                    left = (n0 - left) % 2;   // (one more if the size is not back at the start)
                } else {
                    left = n0 = 120, vram0 = DxVramMB(), nextMs = 0;
                    Log("render size stress: %d flips, one every 3 s - VRAM %d MB at the start", left, vram0);
                    XrToast("Render size stress: 120 changes, 6 minutes");
                }
            }
            g_resStressOn = left > 0;
            if (left && GetTickCount64() >= nextMs && (g_liveBusy || !XrResizeSettled())) nextMs = GetTickCount64() + 250;   // (one change at a time)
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
        if (InterlockedExchange(&g_resTestEvents, 0) > 0) {   // live render size test (2026-12-04)
            static unsigned baseW, baseH, baseOw, baseOh;
            unsigned w = 0, h = 0, ow = 0, oh = 0;
            if (DxGameSize(&w, &h) && DxUpscaleOutput(&ow, &oh)) {
                // with an upscaler: the headset images 85% and back, the same render scale (live headset size, FH4 port)
                if (!baseOw) baseOw = ow, baseOh = oh;
                bool atBase = ow == baseOw && oh == baseOh;
                unsigned tow = atBase ? (unsigned(baseOw * 0.85) + 4) & ~7u : baseOw, toh = atBase ? (unsigned(baseOh * 0.85) + 4) & ~7u : baseOh;
                float sc = float(w) / float(ow);
                unsigned tw = (unsigned(float(tow) * sc) + 4) & ~7u, th = (unsigned(float(toh) * sc) + 4) & ~7u;
                if (tw == w && th == h) tw += 8;   // (the render size has to change, or the game does not resize)
                if (tw > tow) tw = tow;
                if (th > toh) th = toh;
                Log("render size test: headset images %ux%u -> %ux%u, render %ux%u -> %ux%u (scale %.2f)", ow, oh, tow, toh, w, h, tw, th, sc);
                DxSetHeadsetSize(tow, toh);
                if (DxRequestRenderSize(tw, th)) XrToast("Headset images %ux%u, render %ux%u", tow, toh, tw, th);
                else DxSetHeadsetSize(0, 0);
            } else if (DxGameSize(&w, &h)) {
                if (!baseW) baseW = w, baseH = h;
                bool atBase = w == baseW && h == baseH;
                unsigned tw = atBase ? (unsigned(baseW * 0.8) + 4) & ~7u : baseW, th = atBase ? (unsigned(baseH * 0.8) + 4) & ~7u : baseH;
                Log("render size test: %ux%u -> %ux%u", w, h, tw, th);
                if (DxRequestRenderSize(tw, th)) XrToast("Render size %ux%u", tw, th);
            }
        }
        for (LONG n = InterlockedExchange(&g_warpEvents, 0); n > 0; n--) {   // (2026-11-20: frame generation, half rate only)
            if (!g_halfRate) {
                if (!g_ghMenuOpen) XrToast("Frame generation: needs half rate (Settings)");
                continue;
            }
            g_afrWarp = !g_afrWarp;
            SaveSetting(L"frame_gen", g_afrWarp ? L"1" : L"0");
            Log("hotkey: frame generation %s", g_afrWarp ? "ON" : "off");
            if (!g_ghMenuOpen) XrToast("Frame generation: %s", GhTr(g_afrWarp ? "ON" : "off"));
            Tone(g_afrWarp ? 1500 : 700, 120);
        }
        for (LONG n = InterlockedExchange(&g_shotEvents, 0); n > 0; n--) {
            XrRequestScreenshot();
            Tone(1800, 40);
        }
        for (LONG n = InterlockedExchange(&g_capEvents, 0); n > 0; n--) {
            void DxRequestCapture();
            DxRequestCapture();
            g_projSurveyReq = true;
            XrToast("Frame capture");
            Tone(1500, 60);
        }
        LONG fovUp = InterlockedExchange(&g_fovEvents, 0), fovDown = InterlockedExchange(&g_fovBackEvents, 0);
        for (LONG n = fovUp + fovDown; n > 0; n--) {   // (up first, then down)
            static const char* names[] = {"off", "quality", "balanced", "performance"};
            int fovStep = fovUp-- > 0 ? 1 : 3;
            if (!VrsSupported()) {
                Log("hotkey: foveated rendering not available");
                if (!g_ghMenuOpen) XrToast("Foveated rendering: not available (gh6vr.ini dx_extras=1)");
                Tone(400, 250);
                continue;
            }
            g_foveated = (g_foveated + fovStep) % 4;
            wchar_t v[8];
            swprintf_s(v, L"%d", g_foveated);
            {
                wchar_t fini[MAX_PATH];
                XrSettingsPath(fini);
                XrHsWrite(fini, L"foveated", v);
            }
            Log("hotkey: foveated rendering %s", names[g_foveated]);
            if (!g_ghMenuOpen) XrToast("Foveated rendering: %s", GhTr(names[g_foveated]));
            if (!g_foveated) Tone(600, 150);
            for (int b = 0; b < g_foveated; b++) {
                Tone(1300, 60);
                Sleep(50);
            }
        }
    }
}

// --- status window (ported from FH4) --------------------------------------------------------
// A small window with live status and the hotkey list (gh6vr.ini console=1, default on; the
// console hotkey hides/shows it). FH4 used a console; in FH6 the console vanished during boot
// (the game detaches from consoles) and once the game went with it, so this is an ordinary
// window: closing it only hides it, it never takes the game down.
std::string g_statusText;
SRWLOCK g_statusLock = SRWLOCK_INIT;
HFONT g_statusFont;

LRESULT CALLBACK StatusWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m) {
    case WM_CLOSE:
        ShowWindow(h, SW_HIDE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        HBRUSH bg = CreateSolidBrush(RGB(12, 12, 12));
        FillRect(mem, &rc, bg);
        DeleteObject(bg);
        HGDIOBJ oldFont = SelectObject(mem, g_statusFont);
        SetBkMode(mem, TRANSPARENT);
        SetTextColor(mem, RGB(204, 204, 204));
        AcquireSRWLockShared(&g_statusLock);
        std::string t = g_statusText;
        ReleaseSRWLockShared(&g_statusLock);
        RECT tr = rc;
        tr.left += 6, tr.top += 4;
        DrawTextA(mem, t.c_str(), int(t.size()), &tr, DT_LEFT | DT_TOP | DT_NOPREFIX | DT_EXPANDTABS);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldFont);
        SelectObject(mem, oldBmp);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, w, l);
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
    HANDLE m = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(FhvrLive), L"Local\\FHVR_live_gh6vr");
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
    // next to the mod's DLL (the game folder) - not next to the ini, which is in Documents\GrayHorizon on Game Pass
    wchar_t exe[MAX_PATH];
    HMODULE me = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&LiveStartProgram), &me);
    GetModuleFileNameW(me, exe, MAX_PATH);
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

// param: gh6vr.ini console - 0 no window, 1 GrayHorizon Settings (the mod's own window if it is missing), 2 the mod's own window
DWORD WINAPI StatusThread(LPVOID param)
{
    int conMode = int(INT_PTR(param));
    LiveOpen();
    bool ownWindow = conMode == 2 || (conMode == 1 && !LiveStartProgram());
    g_statusFont = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    WNDCLASSW wc{};
    wc.lpfnWndProc = StatusWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"gh6vr_status";
    RegisterClassW(&wc);
    RECT r{0, 0, 98 * 8 + 12, 50 * 17 + 8};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    // always on top (it lives on a side monitor; other windows used to bury it) and on the
    // taskbar so it can be found again; gh6vr.ini status_topmost=0 turns the first part off
    wchar_t tini[MAX_PATH];
    XrSettingsPath(tini);
    DWORD topmost = GetPrivateProfileIntW(L"settings", L"status_topmost", 1, tini) ? WS_EX_TOPMOST : 0;
    HWND cw = !ownWindow ? nullptr : CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_APPWINDOW | topmost, wc.lpszClassName,
                              L"GrayHorizon FH6 VR - status (the console hotkey hides this window; closing only hides it)",
                              WS_OVERLAPPEDWINDOW, 40, 40, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                              wc.hInstance, nullptr);
    if (!cw && ownWindow) {
        Log("status window: CreateWindow failed (%lu)", GetLastError());
        return 0;
    }
    if (cw) {
        ShowWindow(cw, SW_SHOWNOACTIVATE);   // don't pause the game by stealing focus at boot
        SetTimer(cw, 1, 1000, nullptr);
    }
    bool visible = true;
    long long lastPresents = TotalPresents();
    unsigned long long lastPairs = 0;
    ULONGLONG lastT = GetTickCount64();
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    for (;;) {
        MSG msg;
        bool tick = false;
        if (!cw) Sleep(1000);   // no window of the mod's own: the text goes to GrayHorizon Settings only
        while (cw && !tick && GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (msg.message == WM_TIMER && msg.hwnd == cw) tick = true;
            else DispatchMessageW(&msg);
        }
        for (LONG n = InterlockedExchange(&g_consoleToggle, 0); n > 0; n--) {
            if (!cw) {
                if (g_live) InterlockedIncrement(&g_live->toggle);   // GrayHorizon Settings hides / shows itself
                continue;
            }
            visible = !IsWindowVisible(cw);
            ShowWindow(cw, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        }
        (void)visible;
        XrStatusInfo st;
        XrGetStatus(&st);
        ULONGLONG t = GetTickCount64();
        float dt = float(t - lastT) / 1000.f;
        long long pr = TotalPresents();
        float fps = dt > 0 ? float(pr - lastPresents) / dt : 0.f;
        float pps = dt > 0 ? float(st.pairs - lastPairs) / dt : 0.f;
        // (frame generation: every submit is a pair the headset shows - no halving since 2026-11-16)
        lastT = t, lastPresents = pr, lastPairs = st.pairs;
        wchar_t wres[64];
        GetPrivateProfileStringW(L"settings", L"resolution", L"off", wres, 64, ini);
        bool oxrmc = GetModuleHandleW(L"XR_APILAYER_NOVENDOR_motion_compensation.dll") != nullptr;
        static const char* panelNames[] = {"on", "on", "on", "off (the game's flat HUD)"};
        std::string s;
        Line(s, " GrayHorizon FH6 VR mod %s  -  status", FH4VR_VERSION);
        Line(s, " == VR ========================================================================");
        if (st.failed && st.why[0]) {
            // the reason, wrapped to the window's width
            Line(s, " VR:        FAILED to start:");
            const char* w = st.why;
            while (*w) {
                size_t n = strlen(w);
                if (n > 66) {
                    size_t cut = 66;
                    while (cut > 20 && w[cut] != ' ') cut--;
                    n = cut > 20 ? cut : 66;
                }
                Line(s, "            %.*s", int(n), w);
                w += n;
                while (*w == ' ') w++;
            }
        } else if (st.failed) Line(s, " VR:        FAILED to start (see gh6vr.log)");
        else if (st.noHmd) Line(s, " VR:        no headset found - playing on the monitor (VR key to retry)");
        else if (!g_mc) Line(s, " VR:        waiting for the game to load (VR starts a few seconds after)");
        else Line(s, " VR:        %s   %s%s", st.enabled ? "ON" : "off", st.runtime[0] ? st.runtime : "",
                  st.running ? "   session running" : "");
        Line(s, " View:      %s", g_flatView ? "FLAT VIEW (flat view key to return to 3D)"
                             : g_menuOpen ? "pause menu / map (flat screen)" : g_inChase ? "chase view (3D)" : g_inCockpit ? "cockpit (3D)" : "other camera / menu (flat screen)");
        if (st.ipdMm > 0)
            Line(s, " Headset:   IPD %.1f mm   left eye L%.0f R%.0f U%.0f D%.0f deg", st.ipdMm, st.fov[0][0], st.fov[0][1],
                 st.fov[0][2], st.fov[0][3]);
        else
            Line(s, " Headset:   -");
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
        Line(s, " Render:    %ux%u   gh6vr.ini resolution=%ls", st.w, st.h, wres);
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
                 g_detailFovDeg > 0.f ? g_detailFovDeg : g_gameFov * 57.29578f, g_rcZoomLast, g_rcZoomGame);
        Line(s, " Per-eye rendering: %s   Stable camera: %s (car %s)", !g_perEye ? "off" : g_canted ? "canted" : "off-centre", g_stableCam ? "ON" : "off",
             g_car ? "found" : "not found yet - drive a bit");
        bool upOn = DlssActive();
        if (upOn)
            Line(s, " Anti-aliasing: %s   sharpening %.1f", DlssStatusText(), UpSharpness());
        else
            Line(s, " Anti-aliasing: temporal AA %s (sharpness %.1f)%s%s", g_taaWanted ? "ON" : "off", TaaSharpness(), DlssStatusText()[0] ? "   upscaler: " : "",
                 DlssStatusText());
        Line(s, " Foveated rendering: %s", VrsStatusText());
        Line(s, " == PANELS AND SEAT ===========================================================");
        Line(s, " HUD elements: %s   Calibration: %s", panelNames[st.panelMode & 3], g_calib ? XrPanelName(g_calibPanel) : "off");
        Line(s, " Car: %ls   seat %s", st.car[0] ? st.car : L"-", st.car[0] ? (st.carSeat ? "for this car" : "default") : "-");
        Line(s, " Seat offset: forward %+.0f cm, up %+.0f cm", st.seatFwd * 100.f, st.seatUp * 100.f);
        Line(s, " == HOTKEYS (work while the game window has focus; change them in gh6vr.ini [hotkeys]) ==");
        auto hk = [&](HotAction a, const char* what) { Line(s, "   %-24s %s", g_hotText[a].c_str(), what); };
        hk(HK_VR, "VR on / off (starts by itself once the world has loaded)");
        hk(HK_RECENTER, "recenter");
        hk(HK_FLAT, "flat view on / off (whole game screen, e.g. to read HUD messages)");
        hk(HK_CONSOLE, "hide / show this window");
        hk(HK_SEAT_FWD, "seat forward 1 cm   (seat changes are saved)");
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
        Line(s, "       Tab            next panel            Ctrl+Tab  panel on / off");
        Line(s, "       arrows         move the element in the cockpit 1 cm (Shift: 1 mm)");
        Line(s, "       Ctrl+arrows    resize the capture area");
        Line(s, "       Alt+arrows     move the capture area 1 px (Shift x10)");
        Line(s, "       PgUp / PgDn    panel farther / nearer    + / -  panel size");
        Line(s, "       Ctrl+PgUp/PgDn background of the always-on elements (5%%)    Ctrl + / -  their opacity");
        hk(HK_FPS, "fps / stereo pairs readout in the headset");
        hk(HK_PERF, "live performance display in the headset on / off (last 30 s; also in gh6vr_stats.txt)");
        hk(HK_CAPTURE, "frame capture into gh6vr_frames.log (diagnostics)");
        Line(s, " ------------------------------------------------------------------------------");
        Line(s, " Settings: gh6vr.ini and gh6vr_panels.ini next to the game. Log: gh6vr.log");
        LivePublish(s, fps, pps);
        AcquireSRWLockExclusive(&g_statusLock);
        g_statusText.swap(s);
        ReleaseSRWLockExclusive(&g_statusLock);
        if (cw && IsWindowVisible(cw)) InvalidateRect(cw, nullptr, FALSE);
    }
}

int g_cfgW, g_cfgH;          // resolution written into FH6's config (0 = left alone)
bool g_cfgUpscale;           // upscale=dlss / fsr is active (the report logs its status)
bool g_startEarly;           // gh6vr.ini start_early

// Who a busy thread is: the module + offset it started in, and its name if it has one. One line per thread, the
// first time it is among the busiest (issue #15: a non-game thread at ~83% while the GPU idles - render thread,
// driver or something injected?).
void NameThread(DWORD tid, double pct)
{
    static std::unordered_map<DWORD, bool> seen;
    if (seen.count(tid) || seen.size() >= 40) return;
    seen[tid] = true;
    typedef LONG(NTAPI* QueryFn)(HANDLE, int, PVOID, ULONG, PULONG);
    typedef HRESULT(WINAPI* DescFn)(HANDLE, PWSTR*);
    static QueryFn query = (QueryFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
    static DescFn desc = (DescFn)GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "GetThreadDescription");
    char where[300] = "start unknown", name[200] = "";
    HANDLE th = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!th) th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    int prio = THREAD_PRIORITY_ERROR_RETURN;
    if (th) {
        void* start = nullptr;
        if (query && query(th, 9 /* ThreadQuerySetWin32StartAddress */, &start, sizeof(start), nullptr) == 0 && start) {
            HMODULE m = nullptr;
            wchar_t path[MAX_PATH] = L"";
            if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCWSTR)start, &m) && GetModuleFileNameW(m, path, MAX_PATH)) {
                const wchar_t* base = wcsrchr(path, L'\\');
                snprintf(where, sizeof(where), "start %ls+0x%llx", base ? base + 1 : path,
                         (unsigned long long)((uintptr_t)start - (uintptr_t)m));
            } else
                snprintf(where, sizeof(where), "start %p (no module)", start);
        }
        PWSTR d = nullptr;
        if (desc && SUCCEEDED(desc(th, &d)) && d) {
            if (*d) snprintf(name, sizeof(name), ", name \"%ls\"", d);
            LocalFree(d);
        }
        prio = GetThreadPriority(th);
        CloseHandle(th);
    }
    Log("cpu: thread %lu (%.0f%%%s): %s%s, priority %d", tid, pct, tid == g_gameTid ? ", game thread" : "", where, name,
        prio);
}

// The CPU model, once (the report shows the load but not what it runs on).
void LogCpuModel()
{
    static bool done;
    if (done) return;
    done = true;
    char cpu[128] = "";
    DWORD n = sizeof(cpu), mhz = 0, mn = sizeof(mhz);
    RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                 RRF_RT_REG_SZ, nullptr, cpu, &n);
    RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "~MHz", RRF_RT_REG_DWORD,
                 nullptr, &mhz, &mn);
    for (size_t i = strlen(cpu); i && cpu[i - 1] == ' '; i--) cpu[i - 1] = 0;   // AMD pads the name with spaces
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    MEMORYSTATUSEX ms{sizeof(ms)};
    GlobalMemoryStatusEx(&ms);
    Log("cpu: %s (%lu MHz), %lu logical cores, %.0f GB RAM", *cpu ? cpu : "unknown CPU", mhz, si.dwNumberOfProcessors,
        double(ms.ullTotalPhys) / (1024.0 * 1024 * 1024));
    GhCpuInit();   // L3 groups, core classes, affinity (ghcpu.inc)
}

// Every report: what limits the frame rate when the GPU isn't full. Process CPU, the busiest
// threads (one near 100% is the bottleneck) and the game thread's frame time (camera updates).
void CpuReport()
{
    LogCpuModel();
    static ULONGLONG lastWall;
    static ULONGLONG lastProc;
    static std::unordered_map<DWORD, ULONGLONG> lastThread;
    FILETIME c, e, k, u;
    auto ft = [](const FILETIME& f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    FILETIME wallFt;
    GetSystemTimeAsFileTime(&wallFt);
    ULONGLONG wall = ft(wallFt);
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return;
    ULONGLONG proc = ft(k) + ft(u);
    struct Top { DWORD tid; double pct; };
    Top top[4] = {};
    double gamePct = -1;
    std::unordered_map<DWORD, ULONGLONG> now;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{sizeof(te)};
        DWORD pid = GetCurrentProcessId();
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!th) continue;
            if (GetThreadTimes(th, &c, &e, &k, &u)) {
                ULONGLONG t = ft(k) + ft(u);
                now[te.th32ThreadID] = t;
                auto it = lastThread.find(te.th32ThreadID);
                if (lastWall && it != lastThread.end() && wall > lastWall) {
                    double pct = 100.0 * double(t - it->second) / double(wall - lastWall);
                    if (te.th32ThreadID == g_gameTid) gamePct = pct;
                    for (int i = 0; i < 4; i++)
                        if (pct > top[i].pct) {
                            for (int j = 3; j > i; j--) top[j] = top[j - 1];
                            top[i] = {te.th32ThreadID, pct};
                            break;
                        }
                }
            }
            CloseHandle(th);
        }
        CloseHandle(snap);
    }
    lastThread.swap(now);
    if (lastWall && wall > lastWall) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        double cores = double(proc - lastProc) / double(wall - lastWall);
        double avg = g_updN ? g_updMsSum / g_updN : 0, mx = g_updMsMax;
        g_updMsSum = g_updMsMax = 0;
        g_updN = 0;
        char t[200] = "";
        for (const Top& x : top)
            if (x.tid && x.pct >= 25) NameThread(x.tid, x.pct);
        for (const Top& x : top)
            if (x.tid) {
                char b[48];
                snprintf(b, sizeof(b), " %lu:%.0f%%%s", x.tid, x.pct, x.tid == g_gameTid ? "(game)" : "");
                strcat_s(t, b);
            }
        Log("cpu: process %.1f of %lu logical cores (%.0f%%) | busiest threads%s | game thread %.0f%% busy, frame %.2f ms avg "
            "/ %.1f max (%.0f fps)", cores, si.dwNumberOfProcessors, 100.0 * cores / si.dwNumberOfProcessors, t, gamePct, avg,
            mx, avg > 0 ? 1000.0 / avg : 0.0);
        DWORD tids[4];
        double pcts[4];
        for (int i = 0; i < 4; i++) tids[i] = top[i].tid, pcts[i] = top[i].pct;
        GhCpuWhere(tids, pcts, 4);   // which cores they ran on (ghcpu.inc)
    }
    lastWall = wall;
    lastProc = proc;
}

DWORD WINAPI Worker(LPVOID)
{
    DxEnableDred();   // first, before the game makes its device (DxDredReport)
    DxCarExpoEarly();   // then the exposure pass's PSO hooks (per-car exposure), before it makes its PSOs
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    Log("forzahorizon6.exe SizeOfImage 0x%lX, build stamp 0x%lX", nt->OptionalHeader.SizeOfImage,
        nt->FileHeader.TimeDateStamp);
    if (!ResolveStatic()) {
        Log("resolver: camera control blocks not found - not hooking (flat game, untouched)");
        return 0;
    }
    bool dxEarly = InstallDxHooks();
    Log("dx device/list hooks %s (at launch)", dxEarly ? "installed" : "FAILED");
    CloseHandle(CreateThread(nullptr, 0, Hotkeys, nullptr, 0, nullptr));
    CloseHandle(CreateThread(nullptr, 0, KeyHookThread, nullptr, 0, nullptr));
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        // (always: the status is published for GrayHorizon Settings also with console=0)
        CloseHandle(CreateThread(nullptr, 0, StatusThread, LPVOID(INT_PTR(GetPrivateProfileIntW(L"settings", L"console", 1, ini))), 0,
                                 nullptr));
    }
    // DX hooks go in late, once the world is loaded: installed at launch they ended up
    // underneath the Steam overlay's Present hook and the two recursed into each other
    // (crash in GameOverlayRenderer64.dll, 2026-09-30). Patched now, ours wraps the overlay's.
    // gh6vr.ini start_early=1 tries launch again (Present / Exec re-entry guards pass a nested
    // call straight through now): boot screens and title menus in the headset.
    bool dx = false;
    ULONGLONG launchMs = GetTickCount64();
    bool earlyPending = dxEarly && g_startEarly;
    ULONGLONG mcSince = 0;

    ULONGLONG lastReport = GetTickCount64(), lastScan = 0;
    ULONGLONG pastSplashMs = 0;   // when FH6 first showed a screen after its splash (start_early, below)
    for (;;) {
        Sleep(250);
        ULONGLONG now = GetTickCount64();
        if (!MultiCamAlive(g_mc) && now - lastScan >= 3000) {
            lastScan = now;
            if (g_mc) {
                Log("ForzaMultiCam %p gone (world reload?) - rescanning", (void*)g_mc);
                g_mc = 0;
            }
            uintptr_t mc = g_mcRejected ? 0 : FindMultiCam();
            if (mc) {
                static int fails;
                if (!g_newvt) g_vtMultiCam = *reinterpret_cast<uintptr_t*>(mc);
                if (!MultiCamLooksRight(mc, fails == 0 || !g_newvt)) {
                    if (++fails >= 3) {
                        g_mcRejected = true;
                        Log("ForzaMultiCam %p: FH5 member offsets do not fit FH6 - NOT hooking (flat game); survey:", (void*)mc);
                        MultiCamSurvey(mc);
                    }
                } else if (g_newvt || BuildVtable()) {
                    fails = 0;
                    HookMultiCam(mc);
                } else {
                    g_mcRejected = true;
                }
            }
        }
        // The camera classes' vtables are learnt from their control blocks during the multicam
        // search; if the multicam was found first (garage / menu scene, 2026-10-02 23:50) the
        // driving cameras didn't exist yet - keep looking until the cockpit camera is known.
        {   // every UI scene change, also while the camera is stopped (pause menu): the names FH6 uses
            static char lastScene[64];
            char sc[64];
            if (ReadUiScene(sc, sizeof(sc)) && strcmp(sc, lastScene)) {
                Log("ui scene: '%s' -> '%s'", lastScene, sc);
                if (!pastSplashMs && sc[0] && strcmp(sc, "Splash")) pastSplashMs = now;
                strcpy_s(lastScene, sc);
                XrSetupNagScene(sc);
            }
            XrSetupNagTick();
        }
        static ULONGLONG lastCamLearn;
        if (g_mc && !g_vtCams[0] && now - lastCamLearn >= 5000) {
            lastCamLearn = now;
            FindMultiCam();   // the hooked multicam no longer matches; this only learns the cameras
        }
        static ULONGLONG lastFps;
        static long long lastPresents;
        static unsigned long long lastPairs;
        if (now - lastFps >= 1000) {
            long long p = TotalPresents();
            XrStatusInfo st{};
            XrGetStatus(&st);
            float secs = lastFps ? (now - lastFps) / 1000.f : 1.f;
            if (g_fpsOsd && lastFps && dx) {
                unsigned w = 0, h = 0;
                XrRenderSize(&w, &h);
                // Stereo pairs the headset shows, as the performance line (frame generation: one per submit).
                XrToastFor(1300, "%.0f fps   %.0f pairs/s   %ux%u", (p - lastPresents) / secs,
                           (st.pairs - lastPairs) / secs, w, h);
            }
            lastFps = now;
            lastPresents = p;
            lastPairs = st.pairs;
        }
        {
            static ULONGLONG carSince;
            static bool surveyed;
            carSince = g_car ? (carSince ? carSince : now) : 0;
            if (g_projSurveyReq && g_projTanV > 0.f) {   // F4: projection survey (diagnostics)
                surveyed = true;
                g_projSurveyReq = false;
                ProjectionSurvey();
                UiProjectionSurvey();
            }
            PresCamHookCheck();
            UiHookCheck();
            {   // per-eye mode without the presentation camera = a centred picture shown as off-centre
                static ULONGLONG since, lastWarn;
                if (g_perEye && g_mc && !g_pcObj) {
                    if (!since) since = now;
                    if (now - since > 10000 && now - lastWarn > 30000) {
                        lastWarn = now;
                        Log("WARNING: per_eye=1 but the presentation camera is not hooked - each eye's picture is angled wrong");
                        XrToast("Per-eye camera not found - picture is wrong. Restart FH6 (or set per_eye=0).");
                    }
                } else {
                    since = 0;
                }
            }
        }
        static ULONGLONG lastCarScan;
        {
            {   // near_clip: re-read every 5 s
                static ULONGLONG lastNear;
                if (now - lastNear >= 5000) {
                    lastNear = now;
                    wchar_t nini[MAX_PATH], nb[32];
                    XrSettingsPath(nini);
                    GetPrivateProfileStringW(L"settings", L"near_clip", DxDepthClamp() ? L"0" : L"0.01", nb, 32, nini);   // (depth_clamp: the game's own)
                    float nc = float(_wtof(nb));
                    if (nc < 0.f || nc > 1.f) nc = 0.f;
                    if (fabsf(nc - g_nearClip) > 1e-4f) Log("near plane: %.3f m in VR (near_clip; 0 = the game's own)", nc);
                    g_nearClip = nc;
                    CullIniTick(nini);   // TEST: water reflections
                }
            }
            LiveScaleTick();   // a new size / render scale / trim (menu or ini) applies by itself
            LearnBlinkTick();  // learning mode: "Learning mode active" every 30 s and after a pause
            TrimPreviewTick(); // the Trim page's black edges: on while it is open
            // other cars: the list of car objects around the camera, every 2 s while driving in VR
            if (g_ocScan && g_mc && g_inCockpit && g_xrEnabled) {
                double eye[3] = {g_scanEye[0], g_scanEye[1], g_scanEye[2]};
                OcTick(eye, now, g_vtCarPres0, g_vtCarPres1);
            }
        }
        if (g_carScanReq && g_mc && g_inChase && !g_hoodCam && g_presReady == 0 && now - lastCarScan >= 2000) {
            // chase view: the car is metres in front of the camera - presentation objects within kChaseScan of it, the
            // game thread (ChaseCarTrack) takes the one the camera is aimed at. No behaviour search here.
            lastCarScan = now;
            double eye[3] = {g_scanEye[0], g_scanEye[1], g_scanEye[2]};
            if (eye[0] != 0 || eye[1] != 0 || eye[2] != 0) {
                g_carScanReq = false;
                int np = ScanCarPresentation(eye, g_presNext, 32, kChaseScan);
                static int nLog;
                if (nLog++ < 20)
                    Log("chase view: %d car presentation object(s) within %.0f m of the camera (scan %llu ms)", np, kChaseScan,
                        GetTickCount64() - now);
                if (np) g_presReady = np;
                else g_carScanReq = true;
            }
        }
        if (g_carScanReq && g_mc && g_inCockpit && (!g_inChase || g_hoodCam) && g_candReady == 0 && now - lastCarScan >= 3000) {
            lastCarScan = now;
            double eye[3] = {g_scanEye[0], g_scanEye[1], g_scanEye[2]};
            float fwd[3] = {g_scanFwd[0], g_scanFwd[1], g_scanFwd[2]};
            if (eye[0] != 0 || eye[1] != 0 || eye[2] != 0) {
                g_carScanReq = false;
                static int presMisses;
                // the game's car presentation object first; after 3 empty scans or 3 rejected
                // ones in a row the behaviour search gets a turn (then presentation again)
                bool presTurn = presMisses < 3 && g_presRejects < 3;
                if (!presTurn) presMisses = 0, g_presRejects = 0;
                else if (g_presReady == 0) {
                    int np = ScanCarPresentation(eye, g_presNext, 16);
                    Log("stable camera: %d car presentation object(s) near the eye (scan %llu ms)", np,
                        GetTickCount64() - now);
                    if (np) {
                        presMisses = 0;
                        g_presReady = np;
                    } else {
                        presMisses++;
                    }
                }
                if (g_presReady == 0) {   // none: the behaviour search
                    int n = ScanCarCandidates(eye, fwd, g_candNext, kCarCand);
                    Log("stable camera: %d car matrix candidates (scan %llu ms)", n, GetTickCount64() - now);
                    if (n) g_candReady = n;
                    else g_carScanReq = true;
                }
            }
        }
        if (earlyPending) {
            // start_early: on top of the Steam overlay's Present hook once it is in; no overlay
            // loaded after 5 s (or never hooking within 60 s): go ahead
            // (as FH5, issue #19, 2026-11-07: with the overlay loaded but never hooking, the 60 s limit was always the one that
            // ran out - FH6 was in the world before VR started. The first screen after the splash, past the game's first
            // frames and before the title, is now enough, 3 s after it.)
            bool overlay = GetModuleHandleW(L"GameOverlayRenderer64.dll") != nullptr;
            bool hooked = DxPresentHookedByOthers();
            bool pastSplash = pastSplashMs && now - pastSplashMs > 3000;
            if (hooked || (!overlay && now - launchMs > 5000) || pastSplash || now - launchMs > 60000) {
                earlyPending = false;
                if (hooked) Sleep(500);   // let the overlay finish its own patching
                dx = InstallDxHooksLate();
                Log("dx frame hooks %s (start_early=1, %.1f s after launch; %s)", dx ? "installed" : "FAILED",
                    (GetTickCount64() - launchMs) / 1000.0,
                    hooked ? "after the Steam overlay's Present hook" : pastSplash ? "the game is past its splash screen" : (overlay ? "overlay never hooked" : "no overlay"));
                if (dx) XrSetEarlyStart(unsigned(g_cfgW), unsigned(g_cfgH));   // XR waits for that size
            }
        }
        if (!dx && !earlyPending && g_mc) {
            if (!mcSince) mcSince = now;
            if (now - mcSince >= 5000) {
                dx = dxEarly && InstallDxHooksLate();
                Log("dx frame hooks %s (late install, world loaded)", dx ? "installed" : "FAILED");
                if (dx) XrOnResize();
                mcSince = ~0ull >> 1;      // only once
            }
        }
        if (now - lastReport >= 5000) {
            lastReport = now;
            LONG u = InterlockedExchange(&g_updates, 0), s = InterlockedExchange(&g_stereoFrames, 0);
            Log("report: multicam %p, %.1f updates/s, %.1f stereo frames/s, cockpit %d, game fov %.1f deg, "
                "game aspect %.3f", (void*)g_mc, u / 5.0, s / 5.0, int(g_inCockpit), g_gameFov * 57.29578f, g_gameAspect);
            if (s) Log("other cars: %ld car object(s) listed, %ld nearest in the last frame", g_ocTracked, g_ocSent);
            {   // weather particles: find the popcorn manager (again after a world reload), report the fix
                static ULONGLONG lastPop;
                if (!g_popcorn && g_mc && g_snowFix && now - lastPop >= 10000) {
                    lastPop = now;
                    uintptr_t pc = FindPopcorn();
                    if (pc) {
                        g_popcorn = pc;
                        Log("weather particles: ParticlesMediumPopcorn %p (vtable exe+0x%llx) - snow_fix %ld", (void*)pc,
                            (unsigned long long)(g_popcornVt - g_base), g_snowFix);
                    }
                }
                LONG sw = InterlockedExchange(&g_snowWrites, 0), sc = InterlockedExchange(&g_snowCuts, 0), sn = InterlockedExchange(&g_snowFrames, 0);
                static int said;
                if ((sw || sn) && said < 40) {
                    said++;
                    Log("weather particles: previous view set %ld times/5s (%ld views stored by the game, %ld without the half step)", sw, sn, sc);
                }
            }
            {
                LONG zc = InterlockedExchange(&g_rcZoomCalls, 0);
                static int said;
                if (zc && said < 6) {
                    said++;
                    Log("detail_fov: zoom %.4f handed to the game instead of %.4f, %.1f times/s", g_rcZoomLast, g_rcZoomGame, zc / 5.0);
                }
            }
            static LONG lastProbeSeq;
            if (g_mc && g_probeSeq != lastProbeSeq) {
                lastProbeSeq = g_probeSeq;
                const CamProbe c = g_probe;
                const float* m = c.view;
                // view = world->eye, row vectors: A = upper 3x3, t = row 3; camera axes C = A^T,
                // eye = -t * C (rows of C: right, up, forward)
                float C[3][3], eye[3];
                for (int r = 0; r < 3; r++)
                    for (int k = 0; k < 3; k++) C[r][k] = m[k * 4 + r];
                for (int j = 0; j < 3; j++) eye[j] = -(m[12] * C[0][j] + m[13] * C[1][j] + m[14] * C[2][j]);
                auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
                Log("probe: cockpit %d | double pos %.2f %.2f %.2f | float pos %.2f %.2f %.2f | eye from view %.2f %.2f %.2f | "
                    "fwd.+0x600 %.3f up.+0x610 %.3f | quat %.3f %.3f %.3f %.3f | fov %.1f deg aspect %.3f", c.cockpit,
                    c.dpos[0], c.dpos[1], c.dpos[2], c.fpos[0], c.fpos[1], c.fpos[2], eye[0], eye[1], eye[2],
                    dot(C[2], c.fwd), dot(C[1], c.up), c.quat[0], c.quat[1], c.quat[2], c.quat[3], c.fov * 57.29578f, c.aspect);
            }
            if (dx) ReportDx();
            CpuReport();
            if (g_cfgUpscale) Log("upscaling: %s", DlssStatusText());
            Log("taa: %s", TaaStatusText());
            XrReport();
        }
    }
}

// The game's settings file (UserConfigSelections): Steam, Store or Game Pass.
bool GameConfigPath(const wchar_t* ini, wchar_t (&path)[MAX_PATH])
{
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", path, MAX_PATH);
    if (!n || n >= MAX_PATH) return false;
    // Game Pass: the game runs packaged, and Windows keeps its AppData inside the package's own folder - the same file
    // as Steam's under Packages\<family>\LocalCache\Local\LocalStorage_Shared (seen 2026-10-18, file_watch). Without
    // this the mod edited the Steam game's file and Game Pass FH6 rendered at its own resolution.
    UINT32 famLen = 0;
    wchar_t fam[128];
    famLen = _countof(fam);
    if (GetCurrentPackageFamilyName(&famLen, fam) == ERROR_SUCCESS) {
        wcscat_s(path, L"\\Packages\\");
        wcscat_s(path, fam);
        wcscat_s(path, L"\\LocalCache\\Local\\LocalStorage_Shared\\ForzaUserConfigSelections\\UserConfigSelections");
        Log("config: Game Pass (package %ls): the game's settings are in its package folder", fam);
    } else {
        wcscat_s(path, L"\\ForzaHorizon6\\LocalStorage_Shared\\ForzaUserConfigSelections\\UserConfigSelections");
    }
    (void)ini;
    return true;
}

// Replace the value="..." of the first <Tag ...> in FH6's config XML. Returns the old value.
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

// gh6vr.ini [settings] resolution=WxH (or off), mirror=640 (0 = leave alone). FH6 rewrites
// UserConfigSelections from its menu on exit, so these go in at every launch, from DllMain,
// before the game reads the file (same as FH4).
void ApplyConfigOverrides()
{
    wchar_t ini[MAX_PATH], rbuf[64];
    XrSettingsPath(ini);
    // safe_mode=1: upscaling, foveated rendering, anti-aliasing, per-eye rendering, the HUD layer
    // and every OpenXR API layer off for this run, without touching those settings (bug reports).
    // half_rate=1: for slower PCs - one headset frame per game frame instead of per stereo pair.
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
    {   // half_rate: 0 / 1, or auto (no line) - learning mode's choice per headset (XrHalfRateFor); resolution=auto may
        // find another headset below and asks again
        wchar_t hs0[64];
        GetPrivateProfileStringW(L"settings", L"headset", L"", hs0, 64, ini);
        g_halfRate = XrHalfRateFor(ini, hs0) && !g_safeMode;
        g_halfPace = g_halfRate;
    }
    if (g_halfRate) Log("config: half_rate=1 - one stereo pair per two headset refreshes");
    if (g_safeMode)
        Log("FH6 VR - SAFE MODE: upscaling, foveated rendering, anti-aliasing, per-eye rendering, HUD layer and OpenXR API "
            "layers off (gh6vr.ini safe_mode)");
    XrGpuFirstRun(ini);
    {
        wchar_t hs0[64];
        GetPrivateProfileStringW(L"settings", L"headset", L"", hs0, 64, ini);
        XrCfgHeadset(hs0);
    }
    GetPrivateProfileStringW(L"settings", L"resolution", L"off", rbuf, 64, ini);
    int resW = 0, resH = 0;
    float autoScale = 0.f;   // resolution=auto with DLSS / FSR: the render scale Automatic picked (0 = upscale_scale)
    if (!_wcsicmp(rbuf, L"auto")) {
        // [resolutions] table entry for the headset seen last session (settings headset=,
        // written in VR)
        wchar_t hs[64];
        GetPrivateProfileStringW(L"settings", L"headset", L"", hs, 64, ini);
        // ...unless the headset connected right now is another one seen before (module swap):
        // asked through a helper process (xrhook XrProbeHeadset; probe_headset=0 in the ini = off)
        wchar_t probeDet[64] = L"";
        unsigned pw = 0, ph = 0;
        if (!XrSafeSizing(ini) && GetPrivateProfileIntW(L"settings", L"probe_headset", 1, ini) && XrProbeHeadset(&pw, &ph)) {
            wchar_t now[64];
            if (!XrHeadsetByShape(ini, pw, ph, now, 64)) {
                Log("config: this headset (%ux%u per eye) has not been seen in VR yet", pw, ph);
                hs[0] = 0;
                XrCfgHeadset(L"");
                wcscpy_s(probeDet, L"-");
            } else if (wcscmp(now, hs)) {
                Log("config: headset now %ls (last session: %ls)", now, hs[0] ? hs : L"none");
                wcscpy_s(hs, now);
                XrCfgHeadset(now);
                int aw = 0, ah = 0;
                if (XrAutoSizeFor(ini, now, ph, &aw, &ah)) swprintf_s(probeDet, L"%dx%d", aw, ah);
                else wcscpy_s(probeDet, L"-");
            }
        }
        if (!g_safeMode) {   // the headset found now may have its own rate choice (or an old half_rate to move to auto)
            bool h = XrHalfRateFor(ini, hs);
            if (h != g_halfRate) {
                g_halfRate = h;
                g_halfPace = h;
                Log("config: half_rate=%d for headset %ls", h ? 1 : 0, hs);
            }
        }
        XrStartPlan(ini, hs);   // learning mode starts by itself here when the headset has no size of its own
        if (LookupResolution(ini, hs, &resW, &resH))
            Log("config: resolution auto -> %dx%d (headset %ls)", resW, resH, hs);
        else {
            // a headset the table does not know: what the last VR session worked out for it
            wchar_t det[64];
            GetPrivateProfileStringW(L"settings", L"auto_detected", L"", det, 64, ini);
            if (probeDet[0]) wcscpy_s(det, probeDet);
            const char* fullMode = nullptr;
            if (XrAutoFull(ini, hs, &resW, &resH, &fullMode, &autoScale))
                Log("config: resolution auto -> %dx%d (headset '%ls', %s)", resW, resH, hs, fullMode);
            else if (swscanf_s(det, L"%dx%d", &resW, &resH) == 2 && resW >= 640 && resH >= 480) {
                XrGpuScale(ini, &resW, &resH);
                Log("config: resolution auto -> %dx%d (detected for headset '%ls' last session, sized for the graphics card)", resW, resH, hs);
            }
            else if (pw >= 640 && ph >= 640) {
                // a headset not seen before: its own recommended size for this start, so the picture and the upscaler are
                // right from the first start on (new install 2026-10-11: the game's flat-screen 3016x1808, no DLSS). The
                // canted image is narrower than that; how much is known once VR runs - the exact size applies next start.
                bool cant = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) != 0 && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0;
                int fw = cant && pw > ph * 9 / 10 ? int(ph * 9 / 10) : int(pw), fh = int(ph);
                {   // a pixel budget: headsets recommend far more than a first start should try (Crystal Super: 32 MP per eye,
                    // 58 of 72 pairs/s on an RTX 5090 in FH5, 2026-10-11). 18 MP per eye with an upscaler, 9 MP without.
                    wchar_t up0[16], card0[128];
                    GetPrivateProfileStringW(L"settings", L"upscale", L"off", up0, 16, ini);
                    GetPrivateProfileStringW(L"settings", L"gpu_card", L"", card0, 128, ini);
                    bool upOn = !_wcsicmp(up0, L"fsr") || (!_wcsicmp(up0, L"dlss") && (!card0[0] || wcsstr(card0, L"RTX")));
                    double px = double(fw) * double(fh), cap = upOn ? 18e6 : 9e6;
                    if (px > cap) {
                        double k = sqrt(cap / px);
                        fw = int(fw * k), fh = int(fh * k);
                    }
                }
                resW = fw, resH = fh;
                XrGpuScale(ini, &resW, &resH);
                Log("config: resolution auto - first start with this headset: %dx%d from its recommended %ux%u (the exact size "
                    "for its field of view applies at the next start)", resW, resH, pw, ph);
            }
            else {
                resW = resH = 0;
                Log("config: resolution auto - headset not seen yet, left alone (applies at the next start)");
            }
        }
    } else if (_wcsicmp(rbuf, L"off") && swscanf_s(rbuf, L"%dx%d", &resW, &resH) != 2) {
        resW = resH = 0;
        Log("config: resolution '%ls' not understood - left alone", rbuf);
    }
    else if (_wcsicmp(rbuf, L"off"))
        XrFixShape(ini, &resW, &resH);
    {
        // upscale=dlss (or fsr): FH6 renders at upscale_scale of the headset image size, the
        // upscaler rebuilds the full size per eye (ported from the FH4 mod, 2026-10-03)
        // every size a multiple of 8 (the game's SSAO left a comb of dark pixels along edges at 2766x3122 and 4130x4660)
        if (resW > 0 && resH > 0) resH = XrTrimHeight(ini, resH);   // trim_top / trim_bottom (canted mode)
        if (resW > 0 && resH > 0) resW = XrTrimWidth(ini, resW);    // trim_inner / trim_outer (canted mode)
        if (resW > 0 && resH > 0) resW = (resW + 4) & ~7, resH = (resH + 4) & ~7;
        // The game's settings file only takes a size of at least 640x480 (below that the write is skipped and the game
        // keeps its own, e.g. 1920x1080 - GitHub issues #25 and #23, FH5: a Quest 3S on an RTX 3050 Laptop rendered in one
        // corner of each eye). The headset image is brought up to that, keeping its shape.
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
        g_iniScaleStart = IniRenderScale(ini);           // (live render scale: a change from this applies at once)
        if (autoScale > 0.f) {   // Automatic picks the render scale with the size (xrhook XrAutoFull)
            sc = autoScale;
            Log("config: render scale %.2f from Automatic (upscale_scale is for a size set by hand)", sc);
        }
        int mode = !_wcsicmp(up, L"dlss") ? 1 : !_wcsicmp(up, L"fsr") ? 2 : 0;
        if (g_safeMode) mode = 0;
        if (mode == 1) {   // DLSS needs an NVIDIA RTX card: any other gets the full size with the mod's own anti-aliasing
            wchar_t card[128];
            GetPrivateProfileStringW(L"settings", L"gpu_card", L"", card, 128, ini);
            if (card[0] && !wcsstr(card, L"RTX")) {
                mode = 0;
                Log("config: upscale=dlss, but '%ls' is not an NVIDIA RTX card - full size with the mod's own anti-aliasing", card);
            }
        }
        if (mode && resW > 0 && resH > 0) {
            int ow = resW, oh = resH;
            // multiples of 8: at 2766x3122 the game's SSAO (High) left a comb of dark pixels along edges (FH5, 2026-10-06)
            resW = int(float(ow) * sc + 4.f) & ~7;
            resH = int(float(oh) * sc + 4.f) & ~7;
            // the render size too: under 640x480 the game would keep its own size and the picture would fill only one
            // corner of the headset image (GitHub issues #25 and #23). Raise the scale until it fits.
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
            g_cfgUpscale = true;
            const wchar_t* js = mode == 2 ? L"fsr_jitter_sign" : L"dlss_jitter_sign";
            const wchar_t* ms = mode == 2 ? L"fsr_mv_sign" : L"dlss_mv_sign";
            DlssSetSigns(int(GetPrivateProfileIntW(L"settings", js, 1, ini)) < 0 ? -1.f : 1.f,
                         int(GetPrivateProfileIntW(L"settings", ms, 1, ini)) < 0 ? -1.f : 1.f);
            wchar_t pr[16];
            GetPrivateProfileStringW(L"settings", L"dlss_preset", L"auto", pr, 16, ini);
            int preset = (pr[0] && !pr[1] && towupper(pr[0]) >= L'A' && towupper(pr[0]) <= L'Z') ? towupper(pr[0]) - L'A' + 1
                         : !_wcsicmp(pr, L"auto") ? -1 : 0;   // auto: by GPU (dxhook AutoPreset)
            DlssSetPreset(preset, GetPrivateProfileIntW(L"settings", L"dlss_bench", 0, ini) != 0);
            {
                // hud_layer: FH6 draws its UI into our transparent texture at the headset size
                // (dxhook); hud_layer_alpha: 0 additive, 1 the layer's alpha, 2 its square root
                bool hudLayer = GetPrivateProfileIntW(L"settings", L"hud_layer", 1, ini) != 0;
                int hudAlpha = int(GetPrivateProfileIntW(L"settings", L"hud_layer_alpha", 1, ini));
                DxSetHudLayer(hudLayer, hudAlpha);
                Log("config: hud_layer %d, hud_layer_alpha %d", int(hudLayer), hudAlpha);
                // hud_hide_panels: what a floating panel shows is taken out of the main view
                XrSetHidePanels(GetPrivateProfileIntW(L"settings", L"hud_hide_panels", 1, ini) != 0);
            }
            Log("config: upscale=%ls: game renders %dx%d (%.2f), headset images %dx%d, dlss_preset %ls", up, resW, resH,
                sc, ow, oh, pr);
        } else if (mode) {
            Log("config: upscale=%ls needs resolution=WIDTHxHEIGHT (the headset image size) - off", up);
        }
    }
    {   // live size: the values a change is measured from (LiveScaleTick)
        int uw = 0, uh = 0;
        HsOwnRes(ini, g_resStart, 32, &uw, &uh);
        g_resStartSet = true;
        if (g_iniScaleStart < 0.f) g_iniScaleStart = IniRenderScale(ini);   // (no upscaler: never used for the scale)
    }
    g_cfgW = resW;
    g_cfgH = resH;
    g_startEarly = GetPrivateProfileIntW(L"settings", L"start_early", 1, ini) != 0;   // (on unless the ini says 0: Settings has no switch for it since 2026-10-24)
    {   // FH6 bring-up switches: auto_start=0 keeps VR off until F8; sync_copies=0 leaves the camera's
        // float/vector/quaternion copies alone; fov_limit=DEG caps the vertical FOV we hand the game
        bool autoStart = GetPrivateProfileIntW(L"settings", L"auto_start", 1, ini) != 0;
        XrSetAutoStart(autoStart);
        g_syncCopies = GetPrivateProfileIntW(L"settings", L"sync_copies", 1, ini) != 0;
        int lim = int(GetPrivateProfileIntW(L"settings", L"fov_limit", 0, ini));
        g_fovLimitV = lim > 0 ? float(lim) / 57.29578f : 0.f;
        Log("config: auto_start %d, sync_copies %d, fov_limit %d deg", int(autoStart), int(g_syncCopies), lim);
        wchar_t ca[32];
        GetPrivateProfileStringW(L"settings", L"cull_aspect", L"0", ca, 32, ini);
        g_cullAspect = float(_wtof(ca));
        if (g_cullAspect < 0.3f || g_cullAspect > 3.f) g_cullAspect = 0.f;
        {
            wchar_t df[32];
            GetPrivateProfileStringW(L"settings", L"detail_fov", L"auto", df, 32, ini);
            g_detailFovDeg = !_wcsicmp(df, L"auto") ? -1.f : float(_wtof(df));
            if (g_detailFovDeg > 0.f && g_detailFovDeg < 20.f) g_detailFovDeg = 20.f;
            if (g_safeMode) g_detailFovDeg = 0.f;
            Log("config: detail_fov %ls (the FOV the game's detail distances are worked out for; auto = the game's own, 0 = the headset's)", df);
        }
        if (g_cullAspect > 0.f) Log("config: cull_aspect %.3f (camera aspect handed to the game in per-eye mode, replaces the mod's own)", g_cullAspect);
    }
    g_perEye = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) != 0 && !g_safeMode;   // default on
    g_canted = g_perEye && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0;
    if (g_canted) Log("config: canted per-eye rendering (each eye a symmetric frustum turned outward)");
    g_taaJitter = GetPrivateProfileIntW(L"settings", L"taa_jitter", 0, ini) != 0;
    {
        wchar_t hb[16];
        GetPrivateProfileStringW(L"settings", L"hud_shift", L"1.0", hb, 16, ini);
        g_hudShift = float(_wtof(hb));
        GetPrivateProfileStringW(L"settings", L"hud_depth", L"1.0", hb, 16, ini);
        g_hudDepth = float(_wtof(hb));
    }
    Log("config: per-eye frustum %s, TAA jitter %s", g_perEye ? "ON" : "off", g_taaJitter ? "ON" : "off");
    int mirror = int(GetPrivateProfileIntW(L"settings", L"mirror", 640, ini));
    {
        wchar_t b[32];
        GetPrivateProfileStringW(L"settings", L"taa_feedback", L"0.9", b, 32, ini);
        g_taaFeedback = float(_wtof(b));
        if (g_taaFeedback < 0.5f || g_taaFeedback > 0.98f) g_taaFeedback = 0.9f;
        GetPrivateProfileStringW(L"settings", L"taa_sharpness", L"0.8", b, 32, ini);
        TaaSetSharpness(float(_wtof(b)));
        // upscale_sharpness: 0 - 2.0, or auto (none with DLSS, FSR's usual amount with FSR)
        GetPrivateProfileStringW(L"settings", L"upscale_sharpness", L"auto", b, 32, ini);
        UpSetSharpness((b[0] >= L'0' && b[0] <= L'9') || b[0] == L'.' ? float(_wtof(b)) : -1.f);
        GetPrivateProfileStringW(L"settings", L"taa_near", L"0.1", b, 32, ini);
        float nz = float(_wtof(b));
        g_taaNear = (nz > 0.001f && nz < 5.f) ? nz : 0.1f;
        g_taaWanted = GetPrivateProfileIntW(L"settings", L"anti_aliasing", 0, ini) != 0;
        TaaSet(g_taaWanted, g_taaFeedback);
        Log("config: temporal AA %s, feedback %.2f, near %.3f", g_taaWanted ? "on" : "off", g_taaFeedback, g_taaNear);
        {
            wchar_t fv[8];
            XrHsString(ini, L"foveated", L"0", fv, 8);   // per headset, else [settings]
            g_foveated = _wtoi(fv) & 3;
        }
        g_stableCam = GetPrivateProfileIntW(L"settings", L"stable_camera", 1, ini) != 0;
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
            g_cineFullOn = GetPrivateProfileIntW(L"settings", L"cine_fullheight", 1, ini) != 0;   // 0 = keep the game's black bars
            g_hood3D = true;   // always 3D (2026-12-09)
            GetPrivateProfileStringW(L"settings", L"announce_view", L"3d", nw, 16, ini);   // announcements in 3D (from FH4)
            g_announce3D = menuCine3D && _wcsicmp(nw, L"flat") != 0;
            GetPrivateProfileStringW(L"settings", L"menu_view", L"3d", nw, 16, ini);   // always VR: menus (from FH4, 2026-12-09)
            g_menu3D = menuCine3D && _wcsicmp(nw, L"flat") != 0;
            GetPrivateProfileStringW(L"settings", L"menu_scale", L"1.0", nw, 16, ini);
            g_menuScale = float(_wtof(nw));
            if (!(g_menuScale >= 0.3f && g_menuScale <= 3.f)) g_menuScale = 1.f;
            Log("always VR: menu_view=%s menu_scale %.2f", g_menu3D ? "3d" : "flat", g_menuScale);
            g_menuFullRate = GetPrivateProfileIntW(L"settings", L"menu_full_rate", 1, ini) != 0;
            Log("config: hood_view=%s announce_view=%s cinematic_view=%s menu_full_rate=%d", g_hood3D ? "3d" : "flat",
                g_announce3D ? "3d" : "flat", g_cine3D ? "3d" : "flat", int(g_menuFullRate));
            Log("config: chase_view %s", g_chase3D ? "3d (the game's chase camera in the headset, its own pose)" : "flat");
            GetPrivateProfileStringW(L"settings", L"chase_floor_margin", L"0.03", nw, 16, ini);
            g_chaseFloor = float(_wtof(nw));
            if (!(g_chaseFloor >= kChaseFloorMin && g_chaseFloor <= kChaseFloorMax)) g_chaseFloor = 0.03f;
            g_chaseApron = GetPrivateProfileIntW(L"settings", L"chase_shadow_apron", 1, ini) != 0;
            {   // the apron's size (1 = 2 m beside the car, 4.1 m before / behind it, plus the fade; default 2 since 2026-12-11 -
                // GrayHorizon's FH4 setting, long low-sun shadows stay under the car)
                GetPrivateProfileStringW(L"settings", L"chase_apron_scale", L"2.0", nw, 16, ini);
                float as = float(_wtof(nw));
                if (!(as >= 0.5f && as <= 3.f)) as = 2.f;
                DxSetChaseApronScale(as);
                Log("config: chase_apron_scale %.2f (the warp's shadow apron round the car, chase view)", as);
            }
            Log("config: chase_shadow_apron %s (the warp moves the road round the car with it, chase view)", g_chaseApron ? "on" : "off");
        }
        g_ocScan = GetPrivateProfileIntW(L"settings", L"other_cars_scan", GH_OC_SCAN_DEFAULT, ini) != 0;
        Log("config: other_cars_scan %s (memory scan for other cars' motion vectors, every 2 s)", g_ocScan ? "on" : "OFF");
        {   // spike 2026-11-15: how often the scan reads everything (s), default 6 (was fixed at 30)
            int fs = int(GetPrivateProfileIntW(L"settings", L"other_cars_full", 6, ini));
            g_ocFullMs = ULONGLONG(fs < 2 ? 2 : fs > 120 ? 120 : fs) * 1000;
            Log("config: other cars - a full scan every %d s (other_cars_full)", int(g_ocFullMs / 1000));
        }
        g_stableDebugPick = int(GetPrivateProfileIntW(L"settings", L"stable_debug_pick", 0, ini));
        if (g_stableDebugPick)
            Log("config: stable_debug_pick=%d - the stable camera searches again 15 s into every lock while parked%s (testing)", g_stableDebugPick,
                g_stableDebugPick == 1 ? " and locks the FARTHEST car first" : "");
        // (2026-11-16: the eye timing warp is always on at full rate. 2026-11-20: at half rate it is frame generation,
        // frame_gen, default on - off shows the other eye's last picture as it was drawn)
        g_afrWarp = g_halfRate ? GetPrivateProfileIntW(L"settings", L"frame_gen", 1, ini) != 0
                           : GetPrivateProfileIntW(L"settings", L"warp_off", 0, ini) == 0;   // (1.5.0, 2026-11-22: hidden warp_off=1 = warp off at full rate, for crash hunting - GitHub #27; a new key, so an old afr_warp=0 from 1.4 Settings is not honoured)
        if (g_halfRate) Log("config: frame generation %s (frame_gen)", g_afrWarp ? "ON" : "off - half rate without it");
        else Log("config: eye timing warp %s", g_afrWarp ? "on" : "OFF (warp_off=1)");
        int hudPanels = int(GetPrivateProfileIntW(L"settings", L"hud_panels", 0, ini)) & 3;
        XrSetPanelMode(hudPanels);
        Log("config: HUD elements %s (hud_panels=%d)", hudPanels == 3 ? "off - the game's flat HUD" : "on", hudPanels);
        Log("config: stable camera %s", g_stableCam ? "on" : "off");
        LoadHotkeys(ini);
    }
    if (g_safeMode) {
        g_foveated = 0;
        g_taaWanted = false;
        g_taaJitter = false;
        TaaSet(false, g_taaFeedback);
        DxSetHudLayer(false, 1);
    }
    wchar_t path[MAX_PATH];
    if (!GameConfigPath(ini, path)) return;
    FILE* f = _wfsopen(path, L"rb", _SH_DENYNO);
    if (!f) {
        Log("config: %ls not found", path);
        return;
    }
    std::string s;
    char chunk[65536];
    for (size_t got; (got = fread(chunk, 1, sizeof(chunk), f)) > 0;) s.append(chunk, got);
    fclose(f);
    std::string orig = s;
    if (resW >= 640 && resH >= 480 && resW <= 16384 && resH <= 16384) {
        int ow = SetXmlValue(s, "<ResolutionWidth ", resW), oh = SetXmlValue(s, "<ResolutionHeight ", resH);
        Log("config: resolution %dx%d -> %dx%d", ow, oh, resW, resH);
    }
    if (mirror > 0) {
        size_t tag = s.find("<MirrorResolution ");
        size_t v = tag == std::string::npos ? tag : s.find("value=\"", tag);
        int cur = v == std::string::npos ? -1 : atoi(s.c_str() + v + 7);
        if (cur >= 0 && cur < mirror) {
            SetXmlValue(s, "<MirrorResolution ", mirror);
            Log("config: MirrorResolution %d -> %d", cur, mirror);
        }
    }
    // (Dynamic Optimization is deliberately left alone. Its <option> entry is a menu INDEX where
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
        // Reflections (2026-11-15): reflection_fix (dxhook) removes the second reflection SSR showed in alternate-eye stereo
        // (it reused the other eye's frame), so the game's screen-space and ray-traced reflection settings are the player's
        // own - the ssr_reflections / rt_reflections keys that switched them off are gone (ray-traced works too, it is just slower).
        // One time (2026-11-14): builds before 11-11 switched SSR off at every start, so most players are still at Off: a
        // player at Off gets Medium (menu index 2: Off 0, Low 1, Medium 2, High 3) once; one who has them on keeps their own.
        // gh6vr.ini ssr_restored=1 marks it done.
        if (GetPrivateProfileIntW(L"settings", L"ssr_restored", 0, ini) == 0) {
            int cur = SetXmlValue(s, "<option id=\"SSRQuality\" ", 2);
            if (cur > 0) SetXmlValue(s, "<option id=\"SSRQuality\" ", cur);   // (on already: left as it was)
            if (cur >= 0) {
                WritePrivateProfileStringW(L"settings", L"ssr_restored", L"1", ini);
                if (cur == 0) Log("config: SSRQuality 0 -> 2 (screen-space reflections back on at Medium, once - reflection_fix makes them right now)");
                else Log("config: screen-space reflections already on (SSRQuality %d) - left as they are", cur);
            }
        }
    }
    // The game's video options VR needs (2026-11-14, the README's step 3): players left V-Sync, frame gen, DLSS, HDR etc. on
    // and then reported the problems they cause. Set at every start, before the game reads the file. The values are MENU
    // INDEXES and differ per game (unlocked frame rate is 7 in FH3, 4 in FH4-6; Dynamic Optimization 1 = Off), taken from
    // settings files set the README's way. gh6vr.ini game_settings=0 leaves them all alone.
    if (GetPrivateProfileIntW(L"settings", L"game_settings", 1, ini) != 0) {
        static const struct { const char* id; int v; const char* what; } kOpt[] = {
            {"FrameRate", 4, "frame rate unlocked"},
            {"VSync", 0, "V-Sync off"},
            {"EnableHDR", 0, "HDR off"},
            {"ResolutionScaling", 0, "resolution scaling off"},
            {"DLSSMode", 0, "DLSS off"},
            {"DLSSGMode", 0, "Frame Gen off"},
            {"FSR3Mode", 0, "FSR off"},
            {"XeSSMode", 0, "XeSS off"},
            {"TAA", 0, "TAA off"},
            {"DLAA", 0, "DLAA off"},
            {"FSR3AA", 0, "FSR AA off"},
            {"XeSSAA", 0, "XeSS AA off"},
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
        // Ray tracing (2026-12-11): as in FH5 (DXRQuality), the game's ray tracing blends with the
        // frame before - in alternate-eye stereo the other eye's - and has never looked right in VR (GrayHorizon). Both ray-traced
        // reflections and ray-traced GI off in VR.
        // gh6vr.ini ray_tracing=1 leaves it alone. Notes: vr/notes/ray-traced-reflections.md.
        if (GetPrivateProfileIntW(L"settings", L"ray_tracing", 0, ini) == 0) {
            static const char* kRt[] = {"RTReflectionQuality", "RTGIQuality"};
            for (const char* id : kRt) {
                std::string tag = std::string("<option id=\"") + id + "\" ";
                int was = SetXmlValue(s, tag.c_str(), 0);
                if (was <= 0) continue;
                char b[160];
                sprintf_s(b, "%sray tracing off (%s %d -> 0; ray_tracing=1 keeps it)", changed.empty() ? "" : ", ", id, was);
                changed += b;
            }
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

// xinput_proxy.cpp's way into ghjoy.inc (inside the namespace above)
void JoyXInputFilter(DWORD user, void* state) { JoyXiFilter(user, state); }
bool JoyXInputKeyHidden(WORD vk) { return JoyXiKeyHidden(vk); }
DWORD JoyXInputPad(DWORD user, void* state, DWORD r) { return WheelPadXi(user, state, r, true); }   // the virtual pad
bool JoyXInputPadSlot(DWORD user) { return WheelPadSlot(user); }
bool JoyXInputPadCaps(DWORD user, void* caps) { return WheelPadCaps(user, caps); }

// dxhook's way into ghcpu.inc (inside the namespace above): which core the submit / present thread is on
void GhCpuSample(int what) { GhCpuSampleIn(what); }

// dxhook (HUD layer): is the frame being built a 3D frame? Only then does the UI list draw into
// our headset-size texture; menus, the map and flat frames keep the HUD in the back buffer.
int CamFrozenMenu3D() { return FrozenMenu3D(); }   // (xrshared.h)

bool UiRedirectWanted()
{
    // the camera stopped under a 3D menu (xrhook keeps the last 3D picture): the menu alone into the HUD layer, its own
    // screen over that picture - not the game's paused screen with its blurred copy of the scene (GrayHorizon 2026-12-10)
    if (g_xrEnabled && DxHudLayerLive() && GetTickCount64() - g_lastUpdateMs > 40 && XrFrozenMenuNow()) return true;
    return g_xrEnabled && DxHudLayerLive() && g_frameEye.eye >= 0 && !g_menuOpen && GetTickCount64() - g_lastUpdateMs < 100;
}

// the diagnostic for a UI bind that was not redirected (dxhook): 0 = it was wanted, 1 xr off, 2 layer not live,
// 3 no eye for the frame, 4 menu, 5 no camera update for 100 ms
int UiRedirectWhyNot()
{
    if (!g_xrEnabled) return 1;
    if (!DxHudLayerLive()) return 2;
    if (g_frameEye.eye < 0) return 3;
    if (g_menuOpen) return 4;
    if (GetTickCount64() - g_lastUpdateMs >= 100) return 5;
    return 0;
}

void FxLog(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    LogV(fmt, ap);
    va_end(ap);
}

#include "ghcrash.inc"   // the crash logger

// vr=0 in gh6vr.ini (GrayHorizon Settings: "VR" unticked, e.g. for someone playing on the monitor): the game runs as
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
    Log("VR is OFF (gh6vr.ini vr=0 / GrayHorizon Settings \"VR\"): the game runs as it is, on the monitor - nothing hooked");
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
    GH_DATA(self, L"gh6vr.log", path);
    {
        // keep the last three sessions (gh6vr.prev1.log = the one before this): intermittent
        // problems were reported after a relaunch had already overwritten their log
        wchar_t p1[MAX_PATH], p2[MAX_PATH], p3[MAX_PATH];
        wcscpy_s(p1, path), wcscpy_s(p2, path), wcscpy_s(p3, path);
        wcscpy_s(wcsrchr(p1, L'\\') + 1, 32, L"gh6vr.prev1.log");
        wcscpy_s(wcsrchr(p2, L'\\') + 1, 32, L"gh6vr.prev2.log");
        wcscpy_s(wcsrchr(p3, L'\\') + 1, 32, L"gh6vr.prev3.log");
        MoveFileExW(p2, p3, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(p1, p2, MOVEFILE_REPLACE_EXISTING);
        MoveFileExW(path, p1, MOVEFILE_REPLACE_EXISTING);
    }
    // binary, CRLF written by hand: a text-mode write goes through the C runtime's 5 KB stack buffer, too much for the
    // small stacks some game threads run on (GitHub issue #3)
    g_log = _wfsopen(path, L"wb", _SH_DENYNO);
    Log("GrayHorizon gh6vr proxy loaded (%s), exe base %p", FH4VR_VERSION, (void*)g_base);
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
        GhCrashInstall(self, g_log, "gh6vr " FH4VR_VERSION, ini);
        g_logDetail = GetPrivateProfileIntW(L"settings", L"log_detail", 0, ini);
        Log("log: %s (log_detail=%d)", g_logDetail ? "every line" : "events; the main status every 30 s, the detail with log_detail=1 in the ini", g_logDetail);
        if (!GetPrivateProfileIntW(L"settings", L"vr", 1, ini)) {
            VrOffStart(ini);
            return;
        }
        GhReShadeLoad(ini);
    }
    {
        // diagnostics: which files the game opens for its settings / saves (filewatch.cpp)
        wchar_t ini[MAX_PATH];
        GH_DATA(self, L"gh6vr.ini", ini);
        void FileWatchStart();
        if (GetPrivateProfileIntW(L"settings", L"file_watch", 0, ini)) FileWatchStart();
    }
    ApplyConfigOverrides();
    CloseHandle(CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr));
}

