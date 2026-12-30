// OpenXR output on the game's own D3D12 device + DIRECT queue, driven from Present.
//
//  - Cockpit view: AFR stereo. The camera hooks (camhook.cpp) ask XrBeginGameFrame() for
//    the eye + head pose to render each game frame with; that request is queued, and when
//    the frame reaches Present we know which eye it is and which pose it used. A left+right
//    pair is submitted as one projection layer.
//  - Anything else: the game image as a flat quad ~2.5 m ahead (XR2 behaviour).
//
// The loader (openxr_loader.dll next to this DLL) is loaded at runtime; every OpenXR call
// goes through xrGetInstanceProcAddr, so nothing links against it.
#include <windows.h>
#include <shlobj.h>     // screenshot: Pictures folder
#include <wincodec.h>   // screenshot: JPEG
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <algorithm>
#include <deque>
#include <string>
#include <vector>

#define XR_NO_PROTOTYPES
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D12
#include "openxr/openxr.h"
#include "openxr/openxr_platform.h"

#include "xrshared.h"
#include "ghlang.h"   // translations: the headset menu and the toasts (2026-11-26)
#include "ghruntime.inc"   // runtime=: which OpenXR runtime this game uses
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "gdi32.lib")

void FxLog(const char* fmt, ...);
#define Log FxLog

volatile float g_fixedAspect;      // FH6: game render aspect (0 = the game takes ours)

namespace {

HMODULE g_self;
PFN_xrGetInstanceProcAddr p_xrGetInstanceProcAddr;

#define XR_FUNCS(X)                                                   \
    X(xrCreateInstance) X(xrDestroyInstance) X(xrGetSystem)           \
    X(xrGetD3D12GraphicsRequirementsKHR) X(xrCreateSession)           \
    X(xrPollEvent) X(xrBeginSession) X(xrEndSession)                  \
    X(xrCreateReferenceSpace) X(xrEnumerateSwapchainFormats)          \
    X(xrCreateSwapchain) X(xrEnumerateSwapchainImages)                \
    X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage)                \
    X(xrReleaseSwapchainImage) X(xrWaitFrame) X(xrBeginFrame)         \
    X(xrEndFrame) X(xrResultToString) X(xrGetInstanceProperties)      \
    X(xrLocateViews) X(xrEnumerateViewConfigurationViews)             \
    X(xrGetSystemProperties) X(xrDestroySwapchain)                \
    X(xrRequestExitSession) X(xrDestroySession) X(xrDestroySpace)

#define DECL(n) PFN_##n p_##n;
XR_FUNCS(DECL)
#undef DECL

XrInstance g_inst = XR_NULL_HANDLE;
XrSystemId g_sys = XR_NULL_SYSTEM_ID;
XrSession g_sess = XR_NULL_HANDLE;
XrSpace g_space = XR_NULL_HANDLE;
XrSessionState g_state = XR_SESSION_STATE_UNKNOWN;
bool g_running, g_failed;
UINT g_w, g_h;
UINT g_ow, g_oh;            // headset eye image size (= g_w/g_h unless upscaling)
UINT g_fullH;               // untrimmed height of that image (trim_top / trim_bottom), 0 = no trim
float g_trimTop, g_trimBot; // shares of the picture's height not drawn, 0 = off
static inline UINT FullH() { return g_fullH ? g_fullH : g_oh; }
UINT g_fullW;               // untrimmed width of that image (trim_inner / trim_outer), 0 = no side trim
float g_trimIn, g_trimOut;  // shares of each eye picture's width not drawn at the nose side / the outer side, 0 = off
static inline UINT FullW() { return g_fullW ? g_fullW : g_ow; }
// the drawn share of the untrimmed picture's pixels (all four trims)
static inline double TrimShare() { return double(g_ow) * double(g_oh) / (double(FullW()) * double(FullH())); }
DXGI_FORMAT g_fmt;

// swapchains: 0 = left eye, 1 = right eye, 2 = flat quad
struct Swap {
    XrSwapchain h = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageD3D12KHR> images;
    int last = -1;   // the image last acquired by CopyBackBuffer (the one shown; a paused 3D menu's screenshot)
    bool given = false;   // an image released since it was made (eyes, plain views: Given_xrRelease) - a layer may name it
};
Swap g_swap[3];
// The flat-screen image (g_swap[2]) has room for every render size up to the headset image size, and the game's picture
// goes into its corner: a render scale change makes no swapchain (2026-12-05, FH6 with OpenXR Toolkit + ReShade on
// SteamVR: the flat image made again at the swapchain limit, and OpenXR Toolkit failed every xrEndFrame after).
UINT g_flatCapW, g_flatCapH;
constexpr int kPanels = 8;
constexpr float kPosTailV = 0.0750f, kPosColX = 0.7200f;   // the race positions band under the top strip (g_panelTail)
Swap g_panelSwap[kPanels];      // HUD panels, PanelTexW(i) x kPanelTex

ID3D12Device* g_dev;
ID3D12CommandQueue* g_queue;
constexpr int kFrames = 4;
ID3D12CommandAllocator* g_alloc[kFrames];
ID3D12GraphicsCommandList* g_list;
ID3D12Fence* g_fence;
UINT64 g_fenceVal[kFrames], g_fenceNext = 1;
HANDLE g_fenceEvt;
UINT64 g_copyCount;

// --- shared between the game thread (camera hooks) and the render thread (Present) ----
SRWLOCK g_lock = SRWLOCK_INIT;
XrView g_latestViews[2];         // last located eye views (LOCAL space), for new game frames
bool g_haveViews;
XrFovf g_renderFov;              // symmetric FOV covering both eyes, what the game renders
std::deque<EyeRender> g_pending; // frames handed to the game, oldest first
uint32_t g_nextEye;
// neutral head pose (Ctrl+Space); pending at start so VR begins centred
volatile bool g_recenterPending = true;
bool g_recentered;
float g_refYaw;
XrVector3f g_refPos;
// seat offset of the neutral eye point, metres (Ctrl+arrows / Ctrl+PgUp/PgDn), saved to disk
constexpr float kSeatFwd = 0.13f;           // built-in default: 13 cm forward of the game's cockpit camera (GrayHorizon, 2026-10-10)
volatile float g_seatFwd = kSeatFwd, g_seatUp;   // effective seat offset (this car's, or the default)
float g_seatDefFwd = kSeatFwd, g_seatDefUp; // default for cars without their own entry (gh6vr_seat.ini replaces it)
wchar_t g_car[48];                          // current car id ("car_x_y_z", cm), empty = unknown
float g_carEye[3];                          // eye-in-car the id was made from
bool g_carSeat;                             // g_seat* came from [seats] for g_car

// --- HUD panels (Alt+F20) -----------------------------------------------------------------
// Copies of the game's minimap and speedo/gear, cut out of the eye image and shown as quads
// at fixed spots in the cockpit (relative to the recentered seat pose), so the real HUD can
// sit out of view. Source rectangles are in the game's own screen layout (0..1 from the
// top-left, before our per-eye HUD shift); each frame they are mapped into the right eye's
// image with the same shift. Config: gh6vr_panels.ini next to the DLL, reloaded live.
// Panel textures are sized at session start from each panel's built-in capture area at the
// headset image size, with room to grow it in calibration (a fixed 1024 cropped tall panels at
// higher resolutions).
UINT g_panelTexW[kPanels], g_panelTexH[kPanels];
inline UINT PanelTexW(int i) { return g_panelTexW[i]; }
inline UINT PanelTexH(int i) { return g_panelTexH[i]; }
struct PanelCfg {
    char name[16];
    bool enabled;
    char anchor;                // 't' top, 'b' bottom, 'm' middle: the screen edge FH6 pins this element to
    float x0, y0, x1, y1;       // source rect, screen fraction (derived from the file's width units)
    float px, py, pz;           // position in metres from the neutral head: right, up, back (-z = ahead)
    float width;                // metres
    float round;                // 1 = circular mask (soft edge), 0 = square
    float dim;                  // brightness kept for the background (1 = no darkening)
    float lo, hi;               // luminance ramp: below lo -> dim, above hi -> full
    float alpha;                // the element's own opacity, 0.1 .. 1
};
// Built-in panels. FH6 sizes its HUD by the screen WIDTH (1920-unit canvas) and pins each element
// to the top or bottom edge, so a capture area given as x in screen widths and y in screen widths
// from the pinned edge holds for every resolution and headset shape. These are measured from HUD
// layer dumps at 3904x3620 with the game's STOCK HUD safe frame (2026-10-03).
struct PanelDef {
    const char* name;
    bool enabled;
    char anchor;
    float x0, v0, x1, v1;       // x: widths; v: widths from the anchored edge (negative = above the bottom / middle)
    float px, py, pz, width, round, dim;
};
const PanelDef kPanelDefs[kPanels] = {
    // the minimap with the distance text above it ("468 YD"); shape 6.1117: a label tab 0.11 panel widths high,
    // the circle, and the bottom 17% of the circle left out (the game draws the ANNA / LINK buttons there)
    // map and speedo: where they hang and their size are FH3's (GrayHorizon 2026-12-17: the defaults he liked best, the same in all four)
    {"map", true, 'b', 0.0233f, -0.2182f, 0.1825f, -0.0499f, -0.370f, -0.174f, -0.650f, 0.111f, 6.1117f, 1.00f},
    {"speedo", true, 'b', 0.8190f, -0.2007f, 0.9745f, -0.0457f, 0.280f, -0.210f, -0.650f, 0.100f, 2.f, 1.00f},
    // pinned to the MIDDLE of the screen (game HUD setting: radar "center right"): as a bottom element it was
    // only caught at the picture shape it was calibrated at (new-install test 2026-10-11, untrimmed picture)
    {"radar", true, 'm', 0.5694f, -0.0340f, 0.6725f, 0.0690f, 0.310f, -0.090f, -0.650f, 0.090f, 1.f, 1.00f},
    // the whole top strip: race position / laps / times left and right, banners, skill chain and song titles in between
    // (one element since 2026-10-09; until then three, and what the game showed between them stayed flat)
    {"top", true, 't', 0.0200f, 0.0187f, 0.9800f, 0.2728f, -0.020f, 0.300f, -0.900f, 0.815f, 0.f, 1.00f},
    {"cards", true, 'b', 0.0178f, -0.4064f, 0.5008f, -0.2140f, -0.420f, -0.020f, -0.750f, 0.360f, 0.f, 1.00f},
    {"rewards", true, 'm', 0.7480f, -0.0750f, 0.9770f, 0.0936f, 0.420f, 0.000f, -0.750f, 0.260f, 0.f, 1.00f},
    // the bottom of the screen between the map and the radar / speedo: ANNA menu and chat (they wrap around the
    // right side of the minimap - shape 4 takes the map's circle out), prompts, speed trap / zone results, reward
    // boxes. One element since 2026-10-10; until then "anna" and "bottom_center", which shared too much ground.
    {"bottom", true, 'b', 0.1020f, -0.1940f, 0.7470f, -0.0300f, -0.120f, -0.182f, -0.650f, 0.498f, 4.f, 1.00f},
    // ANNA menu and chat: they wrap around the right side of the minimap, so this area starts at the
    // map's centre and shape 4 takes the map's circle out of it
    // (chat lines run to about 0.41 before the bottom-centre boxes start; they end at -0.068, just
    // above the prompt row, which stays with bottom_centre - shape 5 there leaves this corner out)
    // the drive mode box (SPORT / TRACK) between the radar and the speedometer; it overlaps the corners of their
    // square areas, which their round shapes do not show
    {"drive_mode", true, 'b', 0.7576f, -0.0760f, 0.8075f, -0.0420f, 0.420f, -0.280f, -0.650f, 0.045f, 0.f, 1.00f},
};
// The elements that are on screen all the time: only these have an opacity and a background dimming to set
// (GrayHorizon, 2026-10-09). The others come and go and are drawn solid.
bool PanelAlwaysOn(const char* name)
{
    return !strcmp(name, "map") || !strcmp(name, "speedo") || !strcmp(name, "radar") || !strcmp(name, "drive_mode");
}
// Names from before 2026-10-09, still read from the files.
const char* PanelOldName(const char* name)
{
    (void)name;
    return nullptr;   // none at the moment
}
volatile int g_calibSel = -1;     // the element being calibrated (-1 = not calibrating): red frame if it is not always on
PanelCfg g_panels[kPanels];       // what is shown: the default layout, or this car's
float PanelTailV(int i) { return !strcmp(g_panels[i].name, "top") ? kPosTailV : 0.f; }   // widths below the strip's bottom
PanelCfg g_panelDef[kPanels];     // the default layout (the panels file)
bool g_carHud;                    // this car has a layout of its own (gh6vr_car_hud.ini)
char g_hudSavedFor[64] = "as the default";
char g_hudSavedForTr[160];   // the same, translated, for the toast (empty: GhTr of the English)
bool g_panelsInit;
// The "cards" area's top edge. The skill chain readout hangs just under the MIDDLE of the screen, everything else in
// that area is placed from the bottom: on a tall picture (untrimmed canted, 0.9:1) the middle lies further above the
// bottom than the built-in area reaches (new-install test 2026-10-11: "SKILL CHAIN 116 XP" in no element). Its top is
// at least 0.045 widths above the middle; at the picture the area was calibrated on that changes nothing.
float PanelDefV0(const PanelDef& d, float aspect)
{
    if (strcmp(d.name, "cards") || aspect <= 0.f) return d.v0;
    return fminf(d.v0, -(0.5f / aspect + 0.045f));
}
void InitPanelTex(UINT srcW)
{
    for (int i = 0; i < kPanels; i++) {
        const PanelDef& d = kPanelDefs[i];
        auto size = [&](float span) {
            UINT px = UINT(span * float(srcW) * 1.35f) + 63u & ~63u;
            return px < 256u ? 256u : px > 8192u ? 8192u : px;   // (8192: the top strip is nearly the whole width)
        };
        g_panelTexW[i] = size(d.x1 - d.x0);
        g_panelTexH[i] = size(d.v1 - PanelDefV0(d, 0.70f) + (!strcmp(d.name, "top") ? kPosTailV : 0.f));   // room for the tallest image shape (the Pimax canted: 0.75)
    }
}
volatile bool g_hudHidePanels = true;   // gh6vr.ini hud_hide_panels
volatile int g_panelMode = 0;     // 0 the HUD elements on, 3 off (the game's flat HUD)
volatile bool g_speedoOff;        // panels hotkey: the speedometer element hidden for now (not saved)
volatile bool g_speedoOn;         // panels hotkey: shown for now although the layout has it switched off (not saved)
bool g_panelHave[kPanels];
// hud_panels_in_eye (gh6vr.ini, default on since 2026-12-05): the panels drawn into the eye pictures (PanelsIntoEye). Read
// at Init - on, the panels' swapchains are not made (8 fewer; OpenXR Toolkit's timer slots) - and every 5 s after: off
// live goes back to quad layers only when their swapchains were made, else from the next VR start (F8 off / on)
volatile bool g_panelsInEye = true;
bool g_panelCut[kPanels], g_panelCutLayer[kPanels];   // cut into its staging texture on the last panel frame / from the HUD layer
UINT g_panelW[kPanels], g_panelH[kPanels];
// Race positions (2026-12-13, GrayHorizon): the list down the right side starts inside the top strip, but rows 10-12 of an online
// race fall below it (GrayHorizon's HUD dump: rows from 0.0495 widths, 0.0208 each, the 12th's bottom at 0.298 at the calibrated
// shape; the rewards area starts ~0.05 widths below that). The top strip's capture goes on down by kPosTailV at its right
// end (from x kPosColX), and the shader (shape 7) leaves the rest of that band out, so the list reads as one with the strip
// and moves with it. Applied only here, at run time: the files keep the strip as it was. g_panelTail: the band's height in
// the cut (pixels), 0 for other panels.
// 2026-12-18 (GrayHorizon: 11 fitted, 12 should too): GrayHorizon's HUD dump at shape 1.097 - the score boxes start at x 0.728 (left of
// the old 0.78: the last rows' boxes were cut) and the 12th row ends ~0.064 widths under the strip; 0.075 / 0.72 hold 12 with
// half a row to spare, still ~0.04 widths clear of the rewards area.
UINT g_panelTail[kPanels];
FILETIME g_panelFileTime;
// HUD layer dump (capture hotkey): the layer exactly as the game drew it for one eye, written to
// gh6vr_hud_<n>.raw (header: 'HUD1', w, h, eye, a, b; then RGBA8 rows) - to measure where FH6
// puts each HUD element. 0 idle, 1 requested, 2 copied (waiting for the GPU).
volatile LONG g_hudDumpReq;
ID3D12Resource* g_hudDumpBuf;
D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_hudDumpFp;
UINT64 g_hudDumpFence;
int g_hudDumpEye, g_hudDumpNo;
float g_hudDumpA, g_hudDumpB;
bool g_hudDumpNew;

// Eye image dump (capture hotkey): the finished headset image of the right eye [0] and the game's
// frame it was made from [1]. 0 idle, 1 requested, 2 copied (waiting for the GPU).
volatile LONG g_eyeDumpReq;
// [0] right eye, [1] the game frame it was made from, [2] the next left eye, [3] the right eye after that
ID3D12Resource* g_eyeDumpBuf[4];
D3D12_PLACED_SUBRESOURCE_FOOTPRINT g_eyeDumpFp[4];
int g_eyeDumpStep;
bool g_eyeDumpWarp;   // half rate + warp: the capture's second picture is the MOVED left eye of the first frame (WarpApply)
UINT64 g_eyeDumpFence;
int g_eyeDumpNo;
bool g_eyeDumpNew;

void EyeDumpWrite()
{
    static const wchar_t* kName[4] = {L"gh6vr_eye_%d.raw", L"gh6vr_game_%d.raw", L"gh6vr_eyeL_%d.raw", L"gh6vr_eye2_%d.raw"};
    for (int k = 0; k < 4; k++) {
        if (!g_eyeDumpBuf[k]) continue;
        void* map = nullptr;
        if (SUCCEEDED(g_eyeDumpBuf[k]->Map(0, nullptr, &map)) && map) {
            wchar_t path[MAX_PATH];
            wchar_t nm[64];
            swprintf_s(nm, kName[k], g_eyeDumpNo);
            GH_DATA(g_self, nm, path);
            FILE* f = nullptr;
            if (!_wfopen_s(&f, path, L"wb") && f) {
                UINT w = g_eyeDumpFp[k].Footprint.Width, h = g_eyeDumpFp[k].Footprint.Height;
                int eye = 1;
                float one = 1.f, zero = 0.f;
                fwrite("HUD1", 1, 4, f);
                fwrite(&w, 4, 1, f);
                fwrite(&h, 4, 1, f);
                fwrite(&eye, 4, 1, f);
                fwrite(&one, 4, 1, f);
                fwrite(&zero, 4, 1, f);
                const uint8_t* q = static_cast<const uint8_t*>(map);
                for (UINT y = 0; y < h; y++) fwrite(q + size_t(y) * g_eyeDumpFp[k].Footprint.RowPitch, 4, w, f);
                fclose(f);
                Log("xr: %s dumped to %ls (%ux%u)", k == 1 ? (g_halfPace && g_afrWarp ? "moved left eye (warp)" : "game frame") : "eye image", path, w, h);
            }
            g_eyeDumpBuf[k]->Unmap(0, nullptr);
        }
        g_eyeDumpBuf[k]->Release();
        g_eyeDumpBuf[k] = nullptr;
    }
    g_eyeDumpNo++;
    g_eyeDumpStep = 0;
    InterlockedExchange(&g_eyeDumpReq, 0);
}

// src in COPY_SOURCE
bool EyeDumpCopy(ID3D12Resource* src, int k);

void HudDumpWrite()
{
    void* map = nullptr;
    if (SUCCEEDED(g_hudDumpBuf->Map(0, nullptr, &map)) && map) {
        wchar_t path[MAX_PATH];
        wchar_t nm[64];
        swprintf_s(nm, L"gh6vr_hud_%d.raw", g_hudDumpNo++);
        GH_DATA(g_self, nm, path);
        FILE* f = nullptr;
        if (!_wfopen_s(&f, path, L"wb") && f) {
            UINT w = g_hudDumpFp.Footprint.Width, h = g_hudDumpFp.Footprint.Height;
            fwrite("HUD1", 1, 4, f);
            fwrite(&w, 4, 1, f);
            fwrite(&h, 4, 1, f);
            fwrite(&g_hudDumpEye, 4, 1, f);
            fwrite(&g_hudDumpA, 4, 1, f);
            fwrite(&g_hudDumpB, 4, 1, f);
            const uint8_t* p = static_cast<const uint8_t*>(map);
            for (UINT y = 0; y < h; y++) fwrite(p + size_t(y) * g_hudDumpFp.Footprint.RowPitch, 4, w, f);
            fclose(f);
            Log("xr: HUD layer dumped to %ls (%ux%u, eye %d, a %.4f b %.4f)", path, w, h, g_hudDumpEye, g_hudDumpA, g_hudDumpB);
        }
        g_hudDumpBuf->Unmap(0, nullptr);
    }
    g_hudDumpBuf->Release();
    g_hudDumpBuf = nullptr;
    InterlockedExchange(&g_hudDumpReq, 0);
}

// Hide HUD (2026-11-14, menu row + hotkey hide_hud): every HUD element off and the game's own HUD wiped from the view
// (the HUD layer), until shown again or the game is closed. The mod's menu and messages stay.
volatile bool g_hudHidden;
volatile bool g_scenePanelsOff;   // a menu / announcement in 3D (camhook, menu_view / announce_view, 2026-12-08)
volatile bool g_sceneNoBacking;   // the cinematic view: the elements without their backgrounds (camhook, 2026-12-29)
bool PanelOn(int i)
{
    if (g_hudHidden || g_scenePanelsOff) return false;
    if (i == 1 && g_speedoOn && g_panelMode != 3) return true;
    return g_panels[i].enabled && g_panelMode != 3 && !(i == 1 && g_speedoOff);
}

void SeatFile(wchar_t* path);
extern wchar_t g_car[48];
void CarHudFile(wchar_t* path)
{
    GH_DATA(g_self, L"gh6vr_car_hud.ini", path);
}
// An id that names the car itself, matched exactly: its media name ("aud_rs4_06", camhook CarMediaName). The other kind, "car_x_y_z" (where the eye sits, cm), is matched within 3 cm.
bool CarIdExact(const wchar_t* id) { return id[0] && wcsncmp(id, L"car_", 4); }
// Cars are told apart for the HUD by an exact id only: the seat-position id drifts.
bool CarHudKnown() { return CarIdExact(g_car); }
// What a car keeps for itself: where each element hangs, its size, opacity, background dimming, on / off.
void PanelPlaceCopy(PanelCfg& to, const PanelCfg& from)
{
    to.enabled = from.enabled;
    to.px = from.px, to.py = from.py, to.pz = from.pz, to.width = from.width, to.alpha = from.alpha, to.dim = from.dim;
}
bool PanelPlaceSame(const PanelCfg& a, const PanelCfg& b)
{
    return a.enabled == b.enabled && fabsf(a.px - b.px) < 0.0005f && fabsf(a.py - b.py) < 0.0005f && fabsf(a.pz - b.pz) < 0.0005f &&
           fabsf(a.width - b.width) < 0.0005f && fabsf(a.alpha - b.alpha) < 0.005f && fabsf(a.dim - b.dim) < 0.005f;
}
void PanelFile(wchar_t* path)
{
    SeatFile(path);
    wcscpy_s(wcsrchr(path, L'\\') + 1, 64, L"gh6vr_panels.ini");
}

bool PanelFxDisabled();

// --- gh6vr_panels.ini (format 2) ---------------------------------------------------------------
float PanelAspect() { return g_h ? float(g_w) / float(g_h) : 0.f; }
float AnchorBase(char a) { return a == 'b' ? 1.f : a == 'm' ? 0.5f : 0.f; }
// The game keeps its HUD clear of the top and bottom edges by a fraction of the picture's HEIGHT (its HUD Safe
// Frame setting); everything else in the HUD scales with the width. Measured 2026-10-09: 0.047 of the height at the
// setting the capture areas were made with. The file's v values hold that margin for the picture they were
// calibrated at (calibrated_shape = its width / height; files from before this key: 2720x2896), so for a picture
// of another shape - another trim, another headset - a top / bottom anchored area moves by the difference.
float g_panelCalShape = 2720.f / 2896.f;   // gh6vr_panels.ini calibrated_shape
float g_panelSafeV = 0.047f;               // gh6vr_panels.ini safe_frame
float PanelShapeShift(char anchor, float aspect)
{
    float s = g_panelSafeV * (1.f - aspect / g_panelCalShape);   // fraction of the height, toward the middle
    return anchor == 't' ? s : anchor == 'b' ? -s : 0.f;
}
// width units from the anchored edge (at the calibrated shape) <-> fraction of the screen height
float PanelToFrac(char anchor, float v, float aspect) { return AnchorBase(anchor) + v * aspect + PanelShapeShift(anchor, aspect); }
float PanelToUnit(char anchor, float y, float aspect) { return (y - AnchorBase(anchor) - PanelShapeShift(anchor, aspect)) / aspect; }

// The "cards" area's top follows the picture's middle (PanelDefV0) also when it comes from the file: its v0 is for the
// shape it was calibrated at, and on a taller picture (trim 0 / 0, 2026-10-23: the Pimax's full 0.75) it stopped well
// short of what the game hangs under the middle (ported from FH4). g_leftGrow: how much it grew here (widths), taken off again when the file is written.
float g_leftGrow;
void PanelLeftGrow(PanelCfg& c, float aspect)
{
    if (strcmp(c.name, "cards") || c.anchor != 'b' || aspect <= 0.f) return;
    float v0 = PanelToUnit(c.anchor, c.y0, aspect), want = -(0.5f / aspect + 0.045f);
    g_leftGrow = v0 > want ? v0 - want : 0.f;
    if (g_leftGrow <= 0.f) return;
    c.y0 = PanelToFrac(c.anchor, want, aspect);
    if (c.x1 > c.x0) c.py += 0.5f * g_leftGrow * c.width / (c.x1 - c.x0);   // grown upward: its contents stay where they were
}

void PanelsFromDefs(float aspect)
{
    g_leftGrow = 0.f;
    for (int i = 0; i < kPanels; i++) {
        const PanelDef& d = kPanelDefs[i];
        PanelCfg& c = g_panels[i];
        c = {};
        strcpy_s(c.name, d.name);
        c.enabled = d.enabled, c.anchor = d.anchor;
        c.x0 = d.x0, c.x1 = d.x1;
        c.y0 = PanelToFrac(d.anchor, PanelDefV0(d, aspect), aspect), c.y1 = PanelToFrac(d.anchor, d.v1, aspect);
        c.px = d.px, c.py = d.py, c.pz = d.pz, c.width = d.width, c.round = d.round, c.dim = d.dim;
        // an area that grew upward: the element moves up by half of that, so its contents stay where they were
        if (d.x1 > d.x0) c.py += 0.5f * (d.v0 - PanelDefV0(d, aspect)) * d.width / (d.x1 - d.x0);
        if (!strcmp(d.name, "cards")) g_leftGrow = d.v0 - PanelDefV0(d, aspect);
        c.lo = 0.35f, c.hi = 0.65f, c.alpha = 1.f;
    }
}

void WritePanels(const wchar_t* path)
{
    bool fxOff = PanelFxDisabled();
    float aspect = PanelAspect();
    FILE* f = nullptr;
    if (aspect <= 0.f || _wfopen_s(&f, path, L"w") || !f) return;
    fputs("; FH6 VR HUD panels: pieces of the game's HUD shown as floating panels in the cockpit.\n"
          "; The capture areas below fit the game's STOCK HUD safe frame at any resolution and any trim.\n"
          "; Each line: name=enabled anchor x0 v0 x1 v1 px py pz width round dim lo hi\n"
          "; anchor: the screen edge the game pins the element to: t top, b bottom, m middle\n"
          "; x0 x1: left / right of the capture area, in screen widths (0..1)\n"
          "; v0 v1: top / bottom of the capture area, in screen WIDTHS from the anchored edge\n"
          ";        (negative = above the bottom edge / above the middle), for a picture of calibrated_shape\n"
          "; calibrated_shape: width / height of the picture the areas were set for. safe_frame: the part of the\n"
          ";        picture's height the game keeps its HUD away from the top and bottom edges (its HUD Safe Frame\n"
          ";        setting). With these two the mod moves the areas for any other picture shape by itself.\n"
          "; px py pz: metres from your recentered head: right, up, back (negative = ahead)\n"
          "; width: panel width in metres\n"
          "; round: 1 circular (soft edge), 0 square, 2 circle with a square bottom-right corner,\n"
          ";        4 square with the map panel's circle cut out (for what wraps around the map),\n"
          ";        5 square without the corner the anna panel covers (bottom strip),\n"
          ";        6.LLCC the map: circle with a label tab above (LL = its height, 1/100 of the panel's width)\n"
          ";               and a flat bottom (CC = 1/100 of the circle's height left out), e.g. 6.1117\n"
          ";        3 circle with a square tab at the bottom centre (3.35 = tab half-width 0.35; 3 = 0.5)\n"
          "; dim: the background behind the element, stored the other way round (on screen: background = 100 % - dim) - brightness kept for what is behind it (1 = untouched, 0.5 = half, 0 = black)\n"
          "; lo hi: without hud_layer only: luminance ramp of the darkening\n"
          "; last number: the element's own opacity (1 = solid, 0.1 = nearly invisible). Opacity and dim are used\n"
          ";        for the always-on elements only (map, speedo, radar, drive_mode).\n"
          "; This file is the DEFAULT layout. A car you calibrate while driving it keeps its own places, sizes,\n"
          "; opacity and on / off in gh6vr_car_hud.ini.\n"
          "; The calibration hotkey (F7 unless changed) calibrates in the headset (Tab next panel, Ctrl+Tab panel on / off).\n"
          "; Saved changes apply within a second.\n"
          "format=2\n", f);
    fprintf(f, "calibrated_shape=%.4f\nsafe_frame=%.4f\n", g_panelCalShape, g_panelSafeV);
    if (fxOff) fputs("fx=0\n", f);
    for (const PanelCfg& p : g_panelDef) {
        // (the cards area as calibrated: without the growth for this picture's shape - PanelLeftGrow)
        float g = !strcmp(p.name, "cards") ? g_leftGrow : 0.f, py = p.py - (p.x1 > p.x0 ? 0.5f * g * p.width / (p.x1 - p.x0) : 0.f);
        fprintf(f, "%s=%d %c %.4f %.4f %.4f %.4f %.3f %.3f %.3f %.3f %g %.2f %.2f %.2f %.2f\n", p.name, p.enabled ? 1 : 0, p.anchor,
                p.x0, PanelToUnit(p.anchor, p.y0, aspect) + g, p.x1, PanelToUnit(p.anchor, p.y1, aspect), p.px, py, p.pz, p.width,
                p.round, p.dim, p.lo, p.hi, p.alpha);
    }
    fclose(f);
}

void LoadPanels(bool force)
{
    float aspect = PanelAspect();
    if (aspect <= 0.f) return;                 // needs the game's size
    wchar_t path[MAX_PATH];
    PanelFile(path);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool have = GetFileAttributesExW(path, GetFileExInfoStandard, &fa) != 0;
    if (have && g_panelsInit && !force && CompareFileTime(&fa.ftLastWriteTime, &g_panelFileTime) == 0) return;
    {   // no file: the built-in layout, worked out once for this picture (not at every look for a changed file)
        static bool noFile;
        if (!have && noFile && g_panelsInit && !force) return;
        noFile = !have;
    }
    g_panelCalShape = 2720.f / 2896.f, g_panelSafeV = 0.047f;
    if (have) {
        FILE* f = nullptr;
        if (!_wfopen_s(&f, path, L"r") && f) {
            char line[256];
            float v;
            while (fgets(line, sizeof(line), f)) {
                if (sscanf_s(line, "calibrated_shape=%f", &v) == 1 && v >= 0.3f && v <= 4.f) g_panelCalShape = v;
                if (sscanf_s(line, "safe_frame=%f", &v) == 1 && v >= 0.f && v <= 0.3f) g_panelSafeV = v;
            }
            fclose(f);
        }
    }
    PanelsFromDefs(aspect);
    g_panelsInit = true;
    bool v2 = false;
    int nRead = 0;
    if (have) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, path, L"r") || !f) return;
        // format 1 (per-[aspect] sections, screen fractions, map + speedo only): keep where the
        // panels hang in the cockpit, take the capture areas from the built-in defaults
        int cur = int(aspect * 100.f + 0.5f), secKey = 0, bestDist[2] = {1 << 30, 1 << 30};
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "format=2", 8)) {
                v2 = true;
                continue;
            }
            float a;
            if (sscanf_s(line, " [aspect %f]", &a) == 1) {
                secKey = int(a * 100.f + 0.5f);
                continue;
            }
            for (int i = 0; i < kPanels; i++) {
                size_t n = strlen(g_panels[i].name);
                if (strncmp(line, g_panels[i].name, n) || line[n] != '=') {
                    const char* old = PanelOldName(g_panels[i].name);   // (the spelling before 2026-10-09)
                    n = old ? strlen(old) : 0;
                    if (!old || strncmp(line, old, n) || line[n] != '=') continue;
                }
                PanelCfg c = g_panels[i];
                int en = 0;
                if (v2) {
                    char an = 0;
                    float v0 = 0, v1 = 0;
                    if (sscanf_s(line + n + 1, "%d %c %f %f %f %f %f %f %f %f %f %f %f %f %f", &en, &an, 1u, &c.x0, &v0, &c.x1, &v1,
                                 &c.px, &c.py, &c.pz, &c.width, &c.round, &c.dim, &c.lo, &c.hi, &c.alpha) >= 10 &&
                        (an == 't' || an == 'b' || an == 'm')) {
                        c.alpha = c.alpha >= 0.1f && c.alpha <= 1.f ? c.alpha : 1.f;
                        c.anchor = an;
                        c.y0 = PanelToFrac(an, v0, aspect), c.y1 = PanelToFrac(an, v1, aspect);
                        c.enabled = en != 0;
                        PanelLeftGrow(c, aspect);
                        g_panels[i] = c;
                        nRead++;
                    }
                } else if (i < 2) {
                    float x0, y0, x1, y1;
                    int dist = abs(secKey - cur);
                    if (dist <= bestDist[i] &&
                        sscanf_s(line + n + 1, "%d %f %f %f %f %f %f %f %f %f %f %f %f", &en, &x0, &y0, &x1, &y1, &c.px, &c.py,
                                 &c.pz, &c.width, &c.round, &c.dim, &c.lo, &c.hi) >= 9) {
                        bestDist[i] = dist;
                        c.enabled = en != 0;
                        g_panels[i] = c;
                        nRead++;
                    }
                }
            }
        }
        fclose(f);
    }
    memcpy(g_panelDef, g_panels, sizeof(g_panelDef));
    if (!have) {
        // (2026-10-11: no file is written here any more - it fixed the built-in layout for this start's picture shape,
        // and a first start has another shape than the ones after it. The file comes with the first calibration / save.)
        Log("xr: no gh6vr_panels.ini - the built-in layout (the file is written when the layout is calibrated or saved)");
        fa = {};
    } else if (!v2) {
        if (have) {
            wchar_t bak[MAX_PATH];
            swprintf_s(bak, L"%s.v1.bak", path);
            CopyFileW(path, bak, TRUE);          // never overwrite an earlier backup
            Log("xr: gh6vr_panels.ini was format 1: cockpit placement of map / speedo kept, capture areas reset to the "
                "stock-safe-frame defaults (old file kept as gh6vr_panels.ini.v1.bak)");
        } else {
            Log("xr: new gh6vr_panels.ini (stock HUD safe frame defaults)");
        }
        WritePanels(path);
        GetFileAttributesExW(path, GetFileExInfoStandard, &fa);
    }
    g_panelFileTime = fa.ftLastWriteTime;
    void ApplyCarHud();
    ApplyCarHud();
    char on[160] = "";
    for (const PanelCfg& c : g_panels)
        if (c.enabled) strcat_s(on, " "), strcat_s(on, c.name);
    Log("xr: panels loaded for %ux%u (%d line(s) read), enabled:%s", g_w, g_h, nRead, on[0] ? on : " none");
    Log("xr: panels: areas calibrated for shape %.3f, picture is %.3f, safe frame %.3f -> top / bottom areas moved %.0f px %s",
        g_panelCalShape, aspect, g_panelSafeV, fabsf(PanelShapeShift('t', aspect)) * float(g_h),
        PanelShapeShift('t', aspect) < 0.f ? "toward the edges" : "toward the middle");
}

void SeatFile(wchar_t* path)
{
    GH_DATA(g_self, L"gh6vr_seat.ini", path);
}

// stereo pair in progress (render thread only)
bool g_frameBegun;
// end_thread ([settings], default on, needs wait_thread; 2026-11-18): xrEndFrame runs on the wait thread. Present copies
// the frame's layers into g_endJob and goes back to the game; the wait thread ends the frame, then waits for the next
// one. Order stays Begin N -> End N -> Wait N+1 -> Begin N+1 (Present takes the next frame state only after the end).
bool g_endThread;
bool g_endSteamVR;            // the runtime is SteamVR: end_thread defaults off there
volatile LONG g_endPending;   // a job is posted and not yet ended
HANDLE g_endDone;             // manual reset: set while no job is pending
volatile LONG64 g_endTicks, g_endN;   // QPC ticks inside xrEndFrame on the wait thread (5 s)
XrFrameState g_fs{XR_TYPE_FRAME_STATE};
bool g_haveEye[2];
XrPosef g_eyePose[2];
XrFovf g_eyeFov[2];        // the frustum each eye's image was rendered with (per-eye mode differs)
UINT64 g_pairs, g_monoFrames, g_desync;
volatile LONG g_trimPrevOn;                // trim preview (TrimPreviewRecord, below)
float g_trimPrev[4];                       // top, bottom, nose side, outer side (shares of the untrimmed picture)
volatile LONG g_hsSwitch;   // the headset in VR is another than the config one: camhook applies its settings live
bool g_eyeMarks;                    // gh6vr.ini eye_marks: a red block in the left eye's image, a green one in the right's
int g_queueTarget = 2;               // gh6vr.ini frame_queue: entries at Present when labels are right
int g_holdPresents;
volatile ULONGLONG g_rewindMs;      // last rewind camera update
bool g_lastWasStereo;               // the previous Present submitted an eye
UINT64 g_rewindSkips;

// frame queue depth seen at Present (game updates not yet presented): a step change means the
// eye labels slipped by a frame (left/right images swapped), see the queue guard in XrOnPresent
UINT64 g_qDepthSum, g_qDepthN;
UINT g_qDepthMin = ~0u, g_qDepthMax;
// Eye tag guard (from FH5, 2026-10-31): a small command of ours goes through the game's own render queue with each frame,
// so the render thread names the frame it is drawing, and at Present that is set against the label the queue hands out.
// The queue depth alone is not enough: at some frame rates the right depth is 1, and "holding back" a correct queue is
// what made the wrong-eye frames (FH5, the wheel player at 60-67 fps; GrayHorizon's, for a second after menus at full rate).
// While tags arrive they set the labels and the queue depth is left alone; with no new tag for 16 presents the depth
// guard takes over again. gh?vr.ini eye_tag_guard=0 turns it off.
volatile LONG64 g_rtTag = -1;      // frameNo << 1 | eye of the frame the tag command last ran for
bool g_eyeTagGuard;
volatile DWORD g_rtTid;
UINT64 g_tagOff[5], g_tagFar, g_tagNone, g_tagEyeDiff, g_tagChanges;   // g_tagOff: tag frame - label frame, -2..+2
UINT64 g_totPairs, g_totMono;   // never reset (status window)
char g_runtimeName[64], g_runtimeVer[32];
bool g_lastNoHmd;

bool Check(XrResult r, const char* what)
{
    if (XR_SUCCEEDED(r)) return true;
    char buf[XR_MAX_RESULT_STRING_SIZE] = "?";
    if (p_xrResultToString && g_inst) p_xrResultToString(g_inst, r, buf);
    Log("xr: %s failed: %s (%d)", what, buf, (int)r);
    return false;
}

// Implicit OpenXR API layers installed on this PC (registry), for the startup summary. With
// safe_mode=1 every one that is enabled gets its disable_environment variable set, so the
// loader skips it in this process. Call after our own per-layer switches.
std::string g_layerList;

std::string JsonString(const std::string& s, const char* key)
{
    size_t k = s.find(std::string("\"") + key + "\"");
    size_t c = k == std::string::npos ? k : s.find(':', k);
    size_t a = c == std::string::npos ? c : s.find('"', c);
    size_t b = a == std::string::npos ? a : s.find('"', a + 1);
    return b == std::string::npos ? std::string() : s.substr(a + 1, b - a - 1);
}

void ScanApiLayers(bool disableAll)
{
    g_layerList.clear();
    for (HKEY root : {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER}) {
        HKEY k;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ | KEY_WOW64_64KEY, &k))
            continue;
        for (DWORD i = 0;; i++) {
            wchar_t path[1024];
            DWORD pl = 1024, type = 0, val = 0, vl = sizeof(val);
            if (RegEnumValueW(k, i, path, &pl, nullptr, &type, (BYTE*)&val, &vl) != ERROR_SUCCESS) break;
            std::string json;
            FILE* f = nullptr;
            if (_wfopen_s(&f, path, L"rb") == 0 && f) {
                std::vector<char> buf(65536);   // (not on the stack: this runs on the game's Present thread)
                json.assign(buf.data(), fread(buf.data(), 1, buf.size(), f));
                fclose(f);
            }
            std::string name = JsonString(json, "name"), env = JsonString(json, "disable_environment");
            if (name.empty()) {
                char p8[1024];
                WideCharToMultiByte(CP_UTF8, 0, path, -1, p8, sizeof(p8), nullptr, nullptr);
                name = p8;
            }
            const char* state = "active";
            if (type == REG_DWORD && val != 0) state = "off in registry";
            else if (!env.empty() && GetEnvironmentVariableA(env.c_str(), nullptr, 0)) state = "off for this game";
            else if (disableAll && !env.empty()) SetEnvironmentVariableA(env.c_str(), "1"), state = "off: safe mode";
            if (!g_layerList.empty()) g_layerList += ", ";
            g_layerList += name + " (" + state + ")";
        }
        RegCloseKey(k);
    }
    if (g_layerList.empty()) g_layerList = "none";
    Log("xr: OpenXR API layers: %s", g_layerList.c_str());
}

// gh?vr.ini runtime=: point this process at the chosen OpenXR runtime (ghruntime.inc). Before the
// loader loads, and before the headset probe helper starts (it inherits the environment).
static void ApplyRuntimeOnce()
{
    static bool done = false;
    if (done) return;
    done = true;
    wchar_t ini[MAX_PATH], note[2048];
    XrSettingsPath(ini);
    GhApplyRuntime(ini, note, 2048);
    Log("xr: %ls", note);
}

bool LoadLoader()
{
    // Keep unneeded implicit API layers out of this process. OpenXR Toolkit crashed (AV in
    // XR_APILAYER_MBUCCHIA_toolkit.dll) on our quad-only frames. Process-local only: other
    // games still get every layer. Set before the loader loads so its environment read sees
    // them. OXRMC (motion compensation) is allowed since 2026-09-23; its config is
    // %LOCALAPPDATA%\OpenXR-MotionCompensation\GrayHorizonFH6.ini (our applicationName).
    // gh6vr.ini openxr_toolkit=1 lets the Toolkit back in (foveated rendering etc.); that
    // crash was on the first-light build, so it's opt-in until proven on the current one.
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    bool toolkit = GetPrivateProfileIntW(L"settings", L"openxr_toolkit", 1, ini) != 0 && !g_safeMode;   // on by default since 2026-11-15 (openxr_toolkit=0 keeps it out)
    g_queueTarget = int(GetPrivateProfileIntW(L"settings", L"frame_queue", 2, ini));
    if (g_queueTarget < 1 || g_queueTarget > 5) g_queueTarget = 2;
    g_eyeMarks = GetPrivateProfileIntW(L"settings", L"eye_marks", 0, ini) != 0;
    if (g_eyeMarks) Log("xr: eye_marks=1 - RED block above the centre = the left eye's image, GREEN below = the right eye's");
    Log("xr: frame queue target %d (gh6vr.ini frame_queue)", g_queueTarget);
    g_eyeTagGuard = GetPrivateProfileIntW(L"settings", L"eye_tag_guard", 1, ini) != 0;
    if (g_eyeTagGuard) Log("xr: eye tag guard on: the labels follow the render thread's tag");
    if (!toolkit) SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_MBUCCHIA_toolkit", L"1");
    DxSetToolkit(toolkit);   // (the RTV copies made again where the Toolkit sees them)
    SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_NOVENDOR_passthrough_forge", L"1");
    // ReShade's system OpenXR layer without ReShade loaded by us (reshade=0): it loads ReShade64.dll this late, with no
    // D3D12 side round the game's device, and jumps to address 0 on the first frames (GrayHorizon, SteamVR, 2026-11-28). Off.
    if (!GhReShadeModule()) SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_reshade_1", L"1");
    Log("xr: OpenXR Toolkit layer %s (gh6vr.ini openxr_toolkit)", toolkit ? "allowed" : "disabled");
    ScanApiLayers(g_safeMode);
    ApplyRuntimeOnce();

    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_self, path, MAX_PATH);
    wcscpy_s(wcsrchr(path, L'\\') + 1, 64, L"openxr_loader.dll");
    HMODULE m = LoadLibraryW(path);
    if (!m) {
        Log("xr: cannot load %ls", path);
        return false;
    }
    p_xrGetInstanceProcAddr = (PFN_xrGetInstanceProcAddr)GetProcAddress(m, "xrGetInstanceProcAddr");
    return p_xrGetInstanceProcAddr != nullptr;
}

bool Resolve()
{
#define GET(n) \
    if (!Check(p_xrGetInstanceProcAddr(g_inst, #n, (PFN_xrVoidFunction*)&p_##n), "resolve " #n)) return false;
    XR_FUNCS(GET)
#undef GET
    return true;
}

bool FormatSupported(DXGI_FORMAT want)
{
    uint32_t n = 0;
    p_xrEnumerateSwapchainFormats(g_sess, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    p_xrEnumerateSwapchainFormats(g_sess, n, &n, fmts.data());
    for (int64_t f : fmts)
        if (f == want) return true;
    char all[256] = "";
    for (int64_t f : fmts) {
        char one[16];
        sprintf_s(one, " %lld", (long long)f);
        strcat_s(all, one);
        if (strlen(all) > 230) break;
    }
    Log("xr: runtime does not offer format %d; it offers:%s", (int)want, all);
    return false;
}

// The format the headset swapchains are made in: the game's, or its sRGB twin. Same bits; the views the mod makes of
// those images stay in the game's format. The game's picture is gamma-encoded, and the twin says so: in the game's
// plain UNORM format the OpenXR spec counts it as linear, and Meta's runtime encodes it again (too bright on Quest).
// Pimax OpenXR shows both the same. srgb_swapchain in the ini: auto (default) and 1 = the twin,
// 0 = the game's format. SteamVR offers only the twin.
DXGI_FORMAT g_xrFmt;

// The twin by choice only when the runtime's images are typeless: a view in the game's format of a fully typed sRGB
// image is not allowed.
extern int g_swapImagesMade;   // (ToolkitSlotsShort: the Toolkit counts this test swapchain's images too)
bool TwinViewable(DXGI_FORMAT twin)
{
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = twin;
    ci.sampleCount = 1;
    ci.width = ci.height = 64;
    ci.faceCount = ci.arraySize = ci.mipCount = 1;
    XrSwapchain h = XR_NULL_HANDLE;
    if (XR_FAILED(p_xrCreateSwapchain(g_sess, &ci, &h))) return false;
    uint32_t n = 0;
    p_xrEnumerateSwapchainImages(h, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    DXGI_FORMAT got = DXGI_FORMAT_UNKNOWN;
    if (n && XR_SUCCEEDED(p_xrEnumerateSwapchainImages(h, n, &n, (XrSwapchainImageBaseHeader*)imgs.data())) &&
        imgs[0].texture)
        got = imgs[0].texture->GetDesc().Format;
    g_swapImagesMade += int(n);
    p_xrDestroySwapchain(h);
    bool ok = got == DXGI_FORMAT_R8G8B8A8_TYPELESS || got == DXGI_FORMAT_B8G8R8A8_TYPELESS;
    if (!ok) Log("xr: the runtime's sRGB images are format %d, not typeless: staying with the game's format", (int)got);
    return ok;
}

char g_failWhy[200];   // why XR could not start, in plain words for the status window (empty = see the log)

bool PickXrFormat()
{
#ifdef GH_SIM_HDR   // test build (set CL=/DGH_SIM_HDR): the game's picture as if HDR, and the runtime without it
    g_fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
#endif
    g_xrFmt = g_fmt;
    wchar_t ini[MAX_PATH], v[16];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"settings", L"srgb_swapchain", L"auto", v, 16, ini);
    int cfg = v[0] == L'0' ? 0 : v[0] == L'1' ? 1 : -1;
    bool want = cfg != 0;
    DXGI_FORMAT twin = g_fmt == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                     : g_fmt == DXGI_FORMAT_B8G8R8A8_UNORM ? DXGI_FORMAT_B8G8R8A8_UNORM_SRGB : DXGI_FORMAT_UNKNOWN;
    bool plain = FormatSupported(g_fmt);
    if (twin != DXGI_FORMAT_UNKNOWN && (want || !plain) && FormatSupported(twin) && (!plain || TwinViewable(twin))) {
        g_xrFmt = twin;
        Log("xr: headset swapchains in format %d, the sRGB twin of the game's %d: same pixels, marked gamma-encoded "
            "(srgb_swapchain=%ls)", (int)twin, (int)g_fmt, v);
        return true;
    }
    if (!plain) {
        // the usual cause: HDR on, a 10-bit (24) or 16-bit float (10) picture; Quest (Meta / Virtual Desktop) runtimes
        // offer neither (GitHub issue, 2026-10-19). The plain words go in the log and the status window.
        if (g_fmt == DXGI_FORMAT_R10G10B10A2_UNORM || g_fmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
            sprintf_s(g_failWhy, "FH6 is in HDR (format %d) and this headset's runtime has no HDR swapchain - turn HDR "
                      "off in FH6 under Settings > Video > HDR, or in Windows, then restart FH6", (int)g_fmt);
        else
            sprintf_s(g_failWhy, "the headset's runtime cannot take the game's picture format (%d) - see gh6vr.log", (int)g_fmt);
        Log("xr: %s", g_failWhy);
        return false;
    }
    Log("xr: headset swapchains in the game's format %d (srgb_swapchain=%ls)", (int)g_fmt, v);
    return true;
}

// The runtime's fovMutable for the stereo views: 1 = the app may hand over pictures with its own field of view (our canted,
// turned ones), 0 = it may not, -1 = not known. Meta Link (Oculus 1.208, Quest 3) says 0 and shows canted pictures as if they
// were its own views: each eye looks right alone, both together give strong double vision. Plain views fix it (GitHub, 2026-10-22).
int XrFovMutable()
{
    typedef XrResult(XRAPI_PTR* PFN_Props)(XrInstance, XrSystemId, XrViewConfigurationType, XrViewConfigurationProperties*);
    PFN_Props props = nullptr;
    XrViewConfigurationProperties vp{XR_TYPE_VIEW_CONFIGURATION_PROPERTIES};
    if (XR_SUCCEEDED(p_xrGetInstanceProcAddr(g_inst, "xrGetViewConfigurationProperties", (PFN_xrVoidFunction*)&props)) && props &&
        XR_SUCCEEDED(props(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, &vp)))
        return vp.fovMutable ? 1 : 0;
    return -1;
}

// ---- plain views (plain_views): the eye pictures redrawn into the runtime's own view before they are submitted ----
int g_plainCfg = -1;                 // ini plain_views: -1 auto (on for SteamVR and for a runtime with fovMutable 0), 0 off, 1 on
bool g_plain;                        // in use this session
ID3D12PipelineState* g_plainPso;
Swap g_plainSwap[2];
UINT g_plainW, g_plainH;
ID3D12DescriptorHeap* g_plainRtvHeap;   // one RTV per plain image
ID3D12DescriptorHeap* g_plainSrvHeap;   // one SRV per eye image (the source)
UINT g_plainRtvBase[2], g_plainSrvBase[2];
XrPosef g_plainPose[2];
XrFovf g_plainFov[2];
bool g_plainHave[2], g_plainFailed;
// Every swapchain a layer names needs an image released since it was made, or xrEndFrame fails the whole frame with
// XR_ERROR_LAYER_INVALID (2026-12-16, FH5 1.6.1: ~2600 frames failed - a live headset resize during a paused 3D menu made
// the eye swapchains again, and the paused menu named them before either had a picture). The eyes' and plain views'
// releases are noted here; EndXrFrame holds back a 3D layer that names one with none yet (EyeLayerReady).
PFN_xrReleaseSwapchainImage o_xrReleaseGiven;
XrResult XRAPI_CALL Given_xrRelease(XrSwapchain h, const XrSwapchainImageReleaseInfo* ri)
{
    XrResult r = o_xrReleaseGiven(h, ri);
    if (XR_SUCCEEDED(r) && h) {
        Swap* all[4] = {&g_swap[0], &g_swap[1], &g_plainSwap[0], &g_plainSwap[1]};
        for (Swap* s : all)
            if (s->h == h) s->given = true;
    }
    return r;
}
// ReShade in VR: the eye images in the state its OpenXR layer expects (ghreshade.inc)
#define GH_RESHADE_XR
#define GH_HAS_RETIRE   // (DxRetire: xrshared.h)
#include "ghreshade.inc"
// rt: the runtime's view (tan left, right, up, down); src: the picture's own (tan left, right, up, down);
// sc: sin / cos of the picture's turn to the right; uvScale: the used part of the source texture
const char kPlainHlsl[] = R"(
cbuffer C : register(b0) { float4 rt; float4 src; float2 sc; float2 uvScale; float4 nb; float4 full;
    float4 M0; float4 M1; float4 M2; };   // rows: the view shown -> the view drawn (x right, y up, -z ahead); M0.w = 1: they differ
Texture2D t0 : register(t0);
SamplerState s0 : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    V o; o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
float4 PS(V i) : SV_Target {
    float tx = lerp(-rt.x, rt.y, i.uv.x), ty = lerp(rt.z, -rt.w, i.uv.y);   // this pixel's direction in the runtime's view
    float3 d = float3(tx, ty, 1);
    if (M0.w > 0.5) {   // half rate: the older eye's picture turned to the new frame's head direction
        float3 v = float3(tx, ty, -1);
        d = float3(dot(M0.xyz, v), dot(M1.xyz, v), -dot(M2.xyz, v));
    }
    float xs = d.x * sc.y - d.z * sc.x, zs = d.x * sc.x + d.z * sc.y;         // the same direction seen from the turned picture
    if (zs <= 0.001) return float4(0, 0, 0, 1);
    float2 uv = float2((xs / zs + src.x) / (src.x + src.y), (src.z - d.y / zs) / (src.z + src.w));
    if (M0.w > 0.5 && any(uv != saturate(uv))) {   // the strip a head turn uncovers: the picture's edge, not black
        float x0 = tx * sc.y - sc.x, z0 = tx * sc.x + sc.y;
        float2 u0 = float2((x0 / z0 + src.x) / (src.x + src.y), (src.z - ty / z0) / (src.z + src.w));
        if (z0 > 0.001 && all(u0 == saturate(u0))) uv = saturate(uv);
    }
    if (uv.x < 0.0 || uv.y < 0.0 || uv.x > 1.0 || uv.y > 1.0) {
        float px = xs / zs, py = ty / zs;   // (trim preview: outside the new trim edge, out to the untrimmed view - yellow)
        bool inNew = px >= -nb.x && px <= nb.y && py <= nb.z && py >= -nb.w;
        bool inFull = px >= -full.x && px <= full.y && py <= full.z && py >= -full.w;
        if (full.x + full.y > 0.0 && inFull && !inNew) return float4(0.55, 0.45, 0.05, 1);
        return float4(0, 0, 0, 1);
    }
    return float4(t0.SampleLevel(s0, uv * uvScale, 0).rgb, 1);
}
)";

// OpenXR Toolkit's GPU timer slots (2026-12-05): 512 per session, 12 its own and 8 for every swapchain image it sees, never
// given back while the session lives - when they ran out, every xrEndFrame failed and VR stopped. A live headset size
// change that would not fit restarts the session instead (XrSessionTeardown, then Init: a new session, all slots free).
int g_swapImagesMade;   // swapchain images made in this session
ULONGLONG g_restartWarnedAt;   // XrToolkitRestartWarn said it before the restart
bool g_restartToolkit;     // the restart below is OpenXR Toolkit's timer slots (its notice says so)
bool g_xrRestartWanted;   // XrOnPresent: end the session and make a new one, between frames
bool ToolkitActive() { return g_layerList.find("toolkit (active)") != std::string::npos; }
bool ToolkitSlotsShort(int moreImages)
{
    static int tk = -1;
    if (tk < 0) tk = g_layerList.find("toolkit (active)") != std::string::npos;
    return tk && 12 + 8 * (g_swapImagesMade + moreImages) > 480;   // (32 spare: FH5 2026-12-16 ran out with room on paper)
}
bool MakeSwap(Swap& s, UINT w = 0, UINT h = 0, DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN)
{
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    if (g_plain) ci.usageFlags |= XR_SWAPCHAIN_USAGE_SAMPLED_BIT;   // the eye pictures are read by the plain-view pass
    ci.format = fmt != DXGI_FORMAT_UNKNOWN ? fmt : g_xrFmt;
    ci.sampleCount = 1;
    ci.width = w ? w : g_w;
    ci.height = h ? h : g_h;
    ci.faceCount = ci.arraySize = ci.mipCount = 1;
    if (!Check(p_xrCreateSwapchain(g_sess, &ci, &s.h), "xrCreateSwapchain")) return false;
    uint32_t n = 0;
    p_xrEnumerateSwapchainImages(s.h, 0, &n, nullptr);
    s.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    p_xrEnumerateSwapchainImages(s.h, n, &n, (XrSwapchainImageBaseHeader*)s.images.data());
    g_swapImagesMade += int(n);   // (ToolkitSlotsShort)
    return true;
}

// --- live render size (2026-12-04, FH4 port) ---------------------------------------------------------------------------
// The game can change its render size while VR runs (dxhook DxRequestRenderSize, or its own video menu). With DLSS / FSR
// the headset images are the upscaler's output, which stays the size it is: only the flat-screen image (game size) is
// made again. Old swapchains are destroyed some frames later (a frame in flight may still name them).
// (Before this FH6 never looked again: the smaller picture was copied into images made for the old size - undefined in
// D3D12, and the driver crashed a few frames into 3D, 12-04.)
struct SwapGrave { XrSwapchain h; int ticks; };
SwapGrave g_swapGrave[8];
void XrSwapGraveTick()
{
    int n = 0, v0 = -1;
    for (auto& g : g_swapGrave)
        if (g.h && ++g.ticks > 30) {
            if (!n++) v0 = DxVramMB();
            p_xrDestroySwapchain(g.h);
            g.h = XR_NULL_HANDLE;
        }
    if (n) {   // (12-04 diag: ~16 MB per headset size change stays - is it the runtime's swapchains?)
        static int said;
        int v1 = DxVramMB();
        if (said++ < 400) Log("xr: %d old swapchain(s) destroyed - VRAM %d -> %d MB", n, v0, v1);
    }
}
// One live size change at a time (FH5 stress test, 2026-12-04: a change asked for while the last one's old headset images
// still waited here - three sets alive at once - and ReShade's OpenXR layer crashed in xrAcquireSwapchainImage). camhook
// asks for the next change only once these are gone (~30 frames after the last change).
bool SwapGraveEmpty()
{
    for (auto& g : g_swapGrave)
        if (g.h) return false;
    return true;
}
void SwapRetire(XrSwapchain h)
{
    if (!h) return;
    SwapGrave* slot = nullptr;
    for (auto& g : g_swapGrave)
        if (!g.h) { slot = &g; break; }
    if (!slot) {   // full: the oldest goes now
        slot = &g_swapGrave[0];
        for (auto& g : g_swapGrave)
            if (g.ticks > slot->ticks) slot = &g;
        p_xrDestroySwapchain(slot->h);
    }
    slot->h = h, slot->ticks = 0;
}
// SteamVR allows only so many swapchains at once (XR_ERROR_LIMIT_REACHED on the first live size change, 2026-12-04: the new
// eye images were made before the old ones went, and it refused every frame after). When a new one cannot be made: the end
// thread's frame is waited for, the retired ones go at once, then the one it replaces (*old) goes before it is made again.
// If even that fails, *old is left empty: the caller makes the old size again in its place.
// The swapchain limit, safely (2026-12-05, FH6 with OpenXR Toolkit and ReShade on SteamVR: those layers take room, so
// the limit came at the first live size change; an old eye swapchain that the last frame handed over still named was
// destroyed, and every xrEndFrame after failed - no VR output). A swapchain the last frame names goes only once an empty
// frame has followed it: between frames MakeSwapRoom hands one over first (XrFlushFrames, a blink); inside a frame (the
// plain views, the trim underlay) only retired swapchains go, never the one being replaced.
bool g_nothingNamed;   // the last frame handed over had no layers: it names none of our swapchains
bool XrFlushFrames();  // below, after EndXrFrame
bool MakeSwapRoom(Swap& ns, Swap* old, UINT w, UINT h)
{
    // With ReShade (2026-12-17, GrayHorizon's FH4 crash at a learning drive's live resize: ReShade64.dll+0x1DCEE8, read of 0xD8,
    // under OpenXR Toolkit and motion compensation): ReShade's table of 16 swapchains also holds the ones the layers in
    // front of it make, which the mod never sees - its own count stayed under 16, and the new eye images still overflowed
    // it. A swapchain that replaces one goes old first, between frames (an empty frame handed over first, the retired
    // ones destroyed too): a resize never needs more room than was already in use, whatever the other layers hold.
    if (g_rsMode && old && old->h && !g_frameBegun) {
        if (g_endPending && g_endDone) WaitForSingleObject(g_endDone, 1000);
        if (!g_nothingNamed) XrFlushFrames();
        if (g_nothingNamed) {
            int freed = 0;
            for (auto& g : g_swapGrave)
                if (g.h) p_xrDestroySwapchain(g.h), g.h = XR_NULL_HANDLE, freed++;
            p_xrDestroySwapchain(old->h);
            *old = Swap();
            static int said;
            if (said++ < 10) Log("xr: ReShade - the old swapchain destroyed first (and %d retired), then %ux%u made", freed, w, h);
            return MakeSwap(ns, w, h);   // (false: the caller makes the old size again in its place)
        }
    }
    if (MakeSwap(ns, w, h)) return true;
    if (g_endPending && g_endDone) WaitForSingleObject(g_endDone, 1000);
    if (!g_nothingNamed && !g_frameBegun) XrFlushFrames();
    bool safe = g_nothingNamed;
    int freed = 0;
    for (auto& g : g_swapGrave)
        if (g.h && (safe || g.ticks > 3)) p_xrDestroySwapchain(g.h), g.h = XR_NULL_HANDLE, freed++;
    if (freed && MakeSwap(ns, w, h)) {
        Log("xr: swapchain limit - %d retired swapchain(s) destroyed%s, then made", freed, safe ? " (none named by the last frame)" : "");
        return true;
    }
    if (!safe) {
        static int said;
        if (said++ < 5) Log("xr: swapchain limit inside a frame - %ux%u not made (the last frame may still name what could go)", w, h);
        return false;
    }
    if (!old || !old->h) return false;
    p_xrDestroySwapchain(old->h);
    *old = Swap();
    if (MakeSwap(ns, w, h)) {
        Log("xr: swapchain limit - the old one destroyed first (none named by the last frame), then made (%ux%u)", w, h);
        return true;
    }
    return false;
}
// Trim preview frame (GrayHorizon 2026-12-04: "you can't miss the yellow"): while the Trim page is open, everything outside the
// NEW trim edge, out to the untrimmed view (all trims 0), is yellow - the strips a larger trim cuts from the picture too
// (TrimPreviewRecord) - and a gap a smaller trim will fill is black (no picture there yet). So the yellow's inner edge is
// the new edge, whatever the scene's brightness. Trims are shares of the untrimmed span, in the picture's plane.
// TrimBounds: eye e's picture bounds now (tangents L, R, U, D) -> the bounds at the Trim page's trims and untrimmed.
bool TrimBounds(int e, const float* t, float* nb, float* full)
{
    float cur[4] = {g_trimTop, g_trimBot, g_trimIn, g_trimOut};
    float ht = 1.f - cur[0] - cur[1], wt = 1.f - cur[2] - cur[3];
    if (ht <= 0.05f || wt <= 0.05f) return false;
    float sv = (t[2] + t[3]) / ht, sh = (t[0] + t[1]) / wt;
    int nose = e == 0 ? 1 : 0, temple = e == 0 ? 0 : 1;   // (index into L, R: the left eye's nose side is its right edge)
    for (int k = 0; k < 4; k++) nb[k] = full[k] = t[k];
    nb[2] += sv * (cur[0] - g_trimPrev[0]), full[2] += sv * cur[0];
    nb[3] += sv * (cur[1] - g_trimPrev[1]), full[3] += sv * cur[1];
    nb[nose] += sh * (cur[2] - g_trimPrev[2]), full[nose] += sh * cur[2];
    nb[temple] += sh * (cur[3] - g_trimPrev[3]), full[temple] += sh * cur[3];
    return full[0] + full[1] > t[0] + t[1] + 1e-4f || full[2] + full[3] > t[2] + t[3] + 1e-4f;   // (no trim at all: nothing to show)
}
// Without plain views: a layer behind the picture over each eye's untrimmed view - a 512x256 image (eye 0 left half, eye 1
// right half: one swapchain for both, SteamVR's swapchain count), yellow with the new bounds black; drawn again only when
// that rectangle moves (a layer shows the last image released).
Swap g_trimSwap;
bool g_trimSwapFailed;
D3D12_RECT g_trimDrawn[2];
bool g_trimDrawnOk;
void TrimUnderDrop()
{
    if (g_trimSwap.h) SwapRetire(g_trimSwap.h);
    g_trimSwap = Swap();
    g_trimSwapFailed = g_trimDrawnOk = false;
}
bool TrimUnderDraw(const D3D12_RECT* blk)
{
    if (g_trimDrawnOk && !memcmp(blk, g_trimDrawn, sizeof(g_trimDrawn))) return true;
    if (g_trimSwapFailed) return false;
    if (!g_trimSwap.h && !MakeSwapRoom(g_trimSwap, nullptr, 512, 256)) {
        g_trimSwapFailed = true;   // (one try per Trim page visit)
        Log("xr: trim preview: no swapchain for the yellow frame - only the picture's own edges");
        return false;
    }
    uint32_t i = 0;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(p_xrAcquireSwapchainImage(g_trimSwap.h, nullptr, &i), "acquire trim preview")) return false;
    bool ok = Check(p_xrWaitSwapchainImage(g_trimSwap.h, &wi), "wait trim preview") && i < g_trimSwap.images.size();
    ID3D12DescriptorHeap* heap = nullptr;
    ID3D12CommandAllocator* al = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ok = ok && SUCCEEDED(g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))) &&
         SUCCEEDED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al))) &&
         SUCCEEDED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al, nullptr, IID_PPV_ARGS(&cl)));
    if (ok) {
        D3D12_RENDER_TARGET_VIEW_DESC rvd{};
        rvd.Format = g_fmt;
        rvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE r = heap->GetCPUDescriptorHandleForHeapStart();
        g_dev->CreateRenderTargetView(g_trimSwap.images[i].texture, &rvd, r);
        const float yellow[4] = {0.55f, 0.45f, 0.05f, 1.f}, black[4] = {0.f, 0.f, 0.f, 1.f};
        cl->ClearRenderTargetView(r, yellow, 0, nullptr);
        D3D12_RECT b[2];
        UINT nb = 0;
        for (int e = 0; e < 2; e++)
            if (blk[e].right > blk[e].left && blk[e].bottom > blk[e].top) b[nb++] = blk[e];
        if (nb) cl->ClearRenderTargetView(r, black, nb, b);
        ok = GhCloseList(cl, "the mod's trim preview list");
        if (ok) {
            ID3D12CommandList* l = cl;
            g_queue->ExecuteCommandLists(1, &l);
            UINT64 v = g_fenceNext++;
            g_queue->Signal(g_fence, v);
            g_fence->SetEventOnCompletion(v, g_fenceEvt);
            WaitForSingleObject(g_fenceEvt, 1000);
        }
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_trimSwap.h, &ri);
    if (cl) cl->Release();
    if (al) al->Release();
    if (heap) heap->Release();
    if (!ok) return false;
    memcpy(g_trimDrawn, blk, sizeof(g_trimDrawn));
    g_trimDrawnOk = true;
    return true;
}
bool TrimUnderViews(XrCompositionLayerProjectionView* upv)
{
    D3D12_RECT blk[2] = {};
    float full[2][4];
    for (int e = 0; e < 2; e++) {
        const XrFovf& f = g_eyeFov[e];
        float t[4] = {-tanf(f.angleLeft), tanf(f.angleRight), tanf(f.angleUp), -tanf(f.angleDown)}, nb[4];
        if (!TrimBounds(e, t, nb, full[e])) return false;
        // the new bounds in this eye's half (x: left -> right, y: up -> down, linear in tangent)
        float W = full[e][0] + full[e][1], H = full[e][2] + full[e][3];
        auto px = [&](float tx) { return LONG(e * 256) + LONG(fminf(fmaxf((tx + full[e][0]) / W, 0.f), 1.f) * 256.f + 0.5f); };
        auto py = [&](float ty) { return LONG(fminf(fmaxf((full[e][2] - ty) / H, 0.f), 1.f) * 256.f + 0.5f); };
        blk[e] = {px(-nb[0]), py(nb[2]), px(nb[1]), py(-nb[3])};
    }
    if (!TrimUnderDraw(blk)) return false;
    for (int e = 0; e < 2; e++) {
        upv[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        upv[e].pose = g_eyePose[e];
        upv[e].fov = {atanf(-full[e][0]), atanf(full[e][1]), atanf(full[e][2]), atanf(-full[e][3])};
        upv[e].subImage.swapchain = g_trimSwap.h;
        upv[e].subImage.imageRect.offset = {int32_t(e * 256), 0};
        upv[e].subImage.imageRect.extent = {256, 256};
    }
    return true;
}
void LoadPanels(bool force);   // below
bool XrHeadsetResize(UINT ow, UINT oh);   // below (live headset image size)
// The game's picture changed size (live render size): with DLSS / FSR the headset images are the upscaler's output, which
// changes only when asked (dxhook DxOutputResized); without one they are the game's size and follow it. Then the
// flat-screen image (game size) is made again.
bool XrGameResized(UINT w, UINT h)
{
    unsigned ow = 0, oh = 0;
    if (!DxUpscaleOutput(&ow, &oh)) ow = w, oh = h;
    if (w > ow || h > oh || !w || !h) {
        static UINT saidW, saidH, saidOw;
        if (w > ow && (saidW != w || saidH != h || saidOw != ow)) {   // (every frame otherwise: once per size)
            saidW = w, saidH = h, saidOw = ow;
            Log("xr: the game's picture %ux%u is bigger than the upscaler's output %ux%u - not taken (nothing goes to the headset "
                "until a size fits)", w, h, ow, oh);
        }
        return false;
    }
    if ((ow != g_ow || oh != g_oh) && !XrHeadsetResize(ow, oh)) return false;
    // (and room for the headset image size: the HUD layer follows it, and the 3D menu screen copies the HUD layer - FH6
    // 2026-12-11, a live resize to a wider headset image, 4560x3792 into 4384x5000: the pause menu was missing in VR)
    if (w <= g_flatCapW && h <= g_flatCapH && ow <= g_flatCapW && oh <= g_flatCapH) {   // the flat-screen image has room: no swapchain made
        Log("xr: the game's picture is now %ux%u (was %ux%u): it fits the flat-screen image (%ux%u), headset images %ux%u", w, h,
            g_w, g_h, g_flatCapW, g_flatCapH, g_ow, g_oh);
        g_w = w, g_h = h;
        LoadPanels(true);
        XrPerfRestart("render size changed");
        return true;
    }
    UINT cw = (std::max)(w, UINT(ow)), ch = (std::max)(h, UINT(oh));   // (room up to the headset image size)
    Swap ns;
    if (!MakeSwapRoom(ns, &g_swap[2], cw, ch)) {
        if (!g_swap[2].h && !MakeSwap(g_swap[2], g_flatCapW, g_flatCapH)) Log("xr: the flat-screen image could not be made again at %ux%u either", g_w, g_h);
        Log("xr: the game is now %ux%u - the flat-screen image could not be made at that size", w, h);
        return false;
    }
    SwapRetire(g_swap[2].h);   // (none when it went first)
    g_swap[2] = std::move(ns);
    g_flatCapW = cw, g_flatCapH = ch;
    Log("xr: the game's picture is now %ux%u (was %ux%u): flat-screen image made again, headset images %ux%u", w, h, g_w, g_h,
        g_ow, g_oh);
    g_w = w, g_h = h;
    LoadPanels(true);
    XrPerfRestart("render size changed");
    return true;
}

// --- trim probe (2026-11-07): what trim_top / trim_bottom the lens outline asks for ------------------------------------
// The runtime's visibility mask (XR_KHR_visibility_mask) is the part of each eye's view the lens shows, in that view's
// tangent space (z = -1 plane). Canted mode turns each eye's picture by its axis (pcant, + = to the right) and makes it
// k times taller so the view's corners fit; the rows above / below everything visible can be trimmed. Logged only:
// the trim the outline allows (each eye, and both), next to the ini's trim.
bool g_visMaskExt;
PFN_xrGetVisibilityMaskKHR p_xrGetVisibilityMaskKHR;
void TrimProbe(const XrView* views)
{
    // retried every 5 s for 30 s: Pimax OpenXR offered the extension but gave an empty mask right at the session start
    // (2026-11-07) - some runtimes fill it in later (after a visibility-mask-changed event)
    static bool done;
    static int tries;
    static ULONGLONG last;
    if (done || !p_xrGetVisibilityMaskKHR || !g_sess) return;
    ULONGLONG now = GetTickCount64();
    if (last && now - last < 5000) return;
    last = now;
    if (++tries >= 7) done = true;
    {   // what the runtime answers, for every mask type (1 hidden mesh, 2 visible mesh, 3 outline), both eyes
        char s[300];
        int len = 0;
        for (uint32_t i = 0; i < 2; i++)
            for (int type = 1; type <= 3; type++) {
                XrVisibilityMaskKHR m{XR_TYPE_VISIBILITY_MASK_KHR};
                XrResult r = p_xrGetVisibilityMaskKHR(g_sess, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, i, XrVisibilityMaskTypeKHR(type), &m);
                len += sprintf_s(s + len, sizeof(s) - len, " eye%u/type%d: %d (%u vtx, %u idx)", i, type, int(r), m.vertexCountOutput,
                                 m.indexCountOutput);
            }
        Log("trim probe: try %d, state %d -%s", tries, int(g_state), s);
    }
    float needUp = 0.f, needDn = 0.f, fullUp = 0.f, fullDn = 0.f;
    bool ok = true;
    for (uint32_t i = 0; i < 2 && ok; i++) {
        const XrFovf& f = views[i].fov;
        float aL = -f.angleLeft, aR = f.angleRight, half = 0.5f * (aL + aR), axis = 0.5f * (aR - aL);
        float k = fmaxf(cosf(aL), cosf(aR)) / cosf(half);
        float tU = tanf(f.angleUp) * k, tD = tanf(-f.angleDown) * k;   // the untrimmed canted picture
        float sa = sinf(axis), ca = cosf(axis);
        for (int type = XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR, pass = 0; pass < 2; pass++,
                 type = XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR) {
            XrVisibilityMaskKHR m{XR_TYPE_VISIBILITY_MASK_KHR};
            if (XR_FAILED(p_xrGetVisibilityMaskKHR(g_sess, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, i, XrVisibilityMaskTypeKHR(type), &m)) ||
                !m.vertexCountOutput) {
                if (pass) ok = false;
                continue;
            }
            std::vector<XrVector2f> vtx(m.vertexCountOutput);
            std::vector<uint32_t> idx(m.indexCountOutput ? m.indexCountOutput : 1);
            m.vertexCapacityInput = m.vertexCountOutput;
            m.vertices = vtx.data();
            m.indexCapacityInput = m.indexCountOutput;
            m.indices = m.indexCountOutput ? idx.data() : nullptr;
            if (XR_FAILED(p_xrGetVisibilityMaskKHR(g_sess, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, i, XrVisibilityMaskTypeKHR(type), &m))) {
                if (pass) ok = false;
                continue;
            }
            // highest / lowest visible point in the turned picture, and the visible outline's own extent
            float up = -1e9f, dn = -1e9f, xl = 1e9f, xr = -1e9f, yt = -1e9f, yb = 1e9f;
            for (auto& p : vtx) {
                float z = p.x * sa + ca;                 // forward component in the turned frame
                if (z < 0.05f) continue;
                float y = p.y / z;
                up = fmaxf(up, y), dn = fmaxf(dn, -y);
                xl = fminf(xl, p.x), xr = fmaxf(xr, p.x), yt = fmaxf(yt, p.y), yb = fminf(yb, p.y);
            }
            float span = tU + tD;
            float trimU = (tU - up) / span, trimD = (tD - dn) / span;
            Log("trim probe: eye %u (%s, %u vertices): visible to %.1f deg up / %.1f down in the turned picture (picture %.1f / %.1f) -> "
                "trim_top %.1f%%, trim_bottom %.1f%%; outline in the view: x %.3f..%.3f, y %.3f..%.3f (view fov tan L%.3f R%.3f U%.3f D%.3f)",
                i, type == XR_VISIBILITY_MASK_TYPE_LINE_LOOP_KHR ? "outline" : "visible mesh", m.vertexCountOutput, atanf(up) * 57.29578f,
                atanf(dn) * 57.29578f, atanf(tU) * 57.29578f, atanf(tD) * 57.29578f, trimU * 100.f, trimD * 100.f, xl, xr, yb, yt,
                tanf(-f.angleLeft), tanf(f.angleRight), tanf(f.angleUp), tanf(-f.angleDown));
            // How much of what the lens shows each trim costs: sample the untrimmed turned picture on an even grid (= its
            // pixels), map each sample back into the view, test it against the visible triangles. GrayHorizon's hand trim 27/29
            // sits far inside the "lose nothing" 6% (2026-11-07), so the auto rule will be "lose at most N% of the visible".
            if (type == XR_VISIBILITY_MASK_TYPE_VISIBLE_TRIANGLE_MESH_KHR && m.indexCountOutput >= 3) {
                constexpr int GX = 160, GY = 320;
                std::vector<float> rowVis(GY, 0.f);   // visible samples per row, top row first
                float total = 0.f;
                for (int gy = 0; gy < GY; gy++) {
                    float yc = tU - (gy + 0.5f) * (tU + tD) / GY;             // canted vertical tangent
                    for (int gx = 0; gx < GX; gx++) {
                        float xc = -tanf(half) + (gx + 0.5f) * 2.f * tanf(half) / GX;
                        float den = ca - xc * sa;
                        if (den < 0.05f) continue;
                        float vx = (xc * ca + sa) / den, vy = yc / den;      // the same direction in the view's tangents
                        for (uint32_t t = 0; t + 2 < m.indexCountOutput; t += 3) {
                            const XrVector2f &A = vtx[idx[t]], &B = vtx[idx[t + 1]], &C = vtx[idx[t + 2]];
                            float d1 = (vx - B.x) * (A.y - B.y) - (A.x - B.x) * (vy - B.y);
                            float d2 = (vx - C.x) * (B.y - C.y) - (B.x - C.x) * (vy - C.y);
                            float d3 = (vx - A.x) * (C.y - A.y) - (C.x - A.x) * (vy - A.y);
                            bool neg = d1 < 0 || d2 < 0 || d3 < 0, pos = d1 > 0 || d2 > 0 || d3 > 0;
                            if (!(neg && pos)) {
                                rowVis[gy] += 1.f;
                                break;
                            }
                        }
                    }
                    total += rowVis[gy];
                }
                if (total > 0.f) {
                    char st[400], sb[400];
                    int lt = 0, lb = 0;
                    for (int pct = 5; pct <= 40; pct += 5) {
                        int rows = pct * GY / 100;
                        float topLost = 0.f, botLost = 0.f;
                        for (int r = 0; r < rows; r++) topLost += rowVis[r], botLost += rowVis[GY - 1 - r];
                        lt += sprintf_s(st + lt, sizeof(st) - lt, " %d%%:%.1f", pct, 100.f * topLost / total);
                        lb += sprintf_s(sb + lb, sizeof(sb) - lb, " %d%%:%.1f", pct, 100.f * botLost / total);
                    }
                    Log("trim probe: eye %u - share of the visible area lost by a trim (trim:lost%%) top%s | bottom%s", i, st, sb);
                }
            }
            needUp = fmaxf(needUp, up), needDn = fmaxf(needDn, dn);
            fullUp = fmaxf(fullUp, tU), fullDn = fmaxf(fullDn, tD);
            break;
        }
    }
    if (!ok) return;   // (tried again in 5 s)
    done = true;
    float span = fullUp + fullDn;
    float t = (fullUp - needUp) / span, b = (fullDn - needDn) / span;
    Log("trim probe: both eyes -> trim_top %.1f%%, trim_bottom %.1f%% would keep everything the lenses show (your ini: %.1f%% / %.1f%%)",
        t * 100.f, b * 100.f, g_trimTop * 100.f, g_trimBot * 100.f);
}

// Set by Init when no headset is available (runtime or HMD missing): the instance is torn
// down again and XR can be retried later (F8), instead of being disabled for the run.
bool g_noHmd;
bool InitPanelFx();   // below
bool ToastInit();
bool MenuInit();
void LogSummary(bool sameGpu);

// Another VR mod next to this one (2026-11-07): a player still had naluluna's FH6 VR mod installed - its dxgi.dll in the
// game folder. The world picture froze in the headset and on the monitor while our HUD panels kept moving, and the log
// only hinted at it ("Present at launch ... NOT dxgi.dll"). Now it is said plainly, in the log and in the headset.
// Returns a short description for the headset, or nullptr when nothing was found.
const char* OtherVrMod()
{
    static char what[160];
    static bool done;
    if (done) return what[0] ? what : nullptr;
    done = true;
    if (GetModuleHandleW(L"fh6vrhook.dll")) {   // naluluna's newer versions: fh6vr.exe injects fh6vrhook.dll
        strcpy_s(what, "naluluna's FH6 VR mod (fh6vrhook.dll)");
        Log("WARNING: another VR mod is loaded: naluluna's fh6vrhook.dll - close fh6vr.exe; two VR mods at once freeze the picture");
        return what;
    }
    wchar_t path[MAX_PATH];
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    wchar_t* slash = n ? wcsrchr(path, L'\\') : nullptr;
    if (!slash || size_t(slash - path) + 10 >= MAX_PATH) return nullptr;
    wcscpy_s(slash + 1, MAX_PATH - size_t(slash + 1 - path), L"dxgi.dll");
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return nullptr;
    // naluluna's older versions are a dxgi.dll; its strings name fh6vr.exe / fh6vrhook (seen in v0.9-era builds)
    bool naluluna = false;
    std::vector<char> buf(8u << 20);
    DWORD got = 0;
    if (ReadFile(f, buf.data(), DWORD(buf.size()), &got, nullptr) && got) {
        static const char* marks[] = {"Fh6vrControl", "fh6vrhook", "fh6vr.exe"};
        for (const char* m : marks)
            if (std::search(buf.begin(), buf.begin() + got, m, m + strlen(m)) != buf.begin() + got) naluluna = true;
    }
    CloseHandle(f);
    if (naluluna) {
        strcpy_s(what, "naluluna's FH6 VR mod (dxgi.dll in the game folder)");
        Log("WARNING: another VR mod is installed: naluluna's FH6 VR mod, %ls - remove or rename it; two VR mods at once "
            "freeze the picture in the headset", path);
    } else {
        strcpy_s(what, "a dxgi.dll in the game folder (another mod)");
        Log("WARNING: %ls is another mod (OptiScaler, ReShade, a VR mod...) - if the headset picture freezes or looks wrong, "
            "rename it to test without it", path);
    }
    return what;
}

// VR restarted for a new headset size (2026-12-05: XrHeadsetResize's other steps were missing - frame generation kept
// pictures of the old size and the picture shook sideways until the next live resize): the size before the restart
UINT g_restartFromW, g_restartFromH;
void HeadsetTrimFollow(UINT wasW, UINT wasH, UINT ow, UINT oh);   // below
bool WarpOutputResize();   // ghwarp.inc
bool Init(IDXGISwapChain3* sc)
{
    if (!LoadLoader()) return false;
    // again (2026-12-05): a new session after VR off ended the last one (XrSessionTeardown) - the instance, system and
    // device stay
    bool again = g_inst != XR_NULL_HANDLE, sameGpu = true;
    if (!again) {
        PFN_xrCreateInstance createInstance;
        if (!Check(p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&createInstance),
                   "resolve xrCreateInstance"))
            return false;

        // XR_KHR_visibility_mask (2026-11-07, trim probe): the outline of what each eye sees through its lens, when offered
        const char* exts[2] = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME, "XR_KHR_visibility_mask"};
        uint32_t nExt = 1;
        {
            PFN_xrEnumerateInstanceExtensionProperties enumExt = nullptr;
            p_xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", (PFN_xrVoidFunction*)&enumExt);
            uint32_t cnt = 0;
            if (enumExt && XR_SUCCEEDED(enumExt(nullptr, 0, &cnt, nullptr)) && cnt) {
                std::vector<XrExtensionProperties> props(cnt, {XR_TYPE_EXTENSION_PROPERTIES});
                if (XR_SUCCEEDED(enumExt(nullptr, cnt, &cnt, props.data())))
                    for (auto& e : props)
                        if (!strcmp(e.extensionName, "XR_KHR_visibility_mask")) nExt = 2;
            }
            g_visMaskExt = nExt == 2;
            Log("xr: visibility mask extension %s", g_visMaskExt ? "offered - requested" : "not offered by this runtime");
        }
        XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
        strcpy_s(ici.applicationInfo.applicationName, "GrayHorizonFH6");
        strcpy_s(ici.applicationInfo.engineName, "ForzaTech");
        ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        ici.enabledExtensionCount = nExt;
        ici.enabledExtensionNames = exts;
        if (!Check(createInstance(&ici, &g_inst), "xrCreateInstance")) {
            g_inst = XR_NULL_HANDLE;
            g_noHmd = true;
            return false;
        }
        if (!Resolve()) return false;
        RsInstall();
        o_xrReleaseGiven = p_xrReleaseSwapchainImage, p_xrReleaseSwapchainImage = Given_xrRelease;   // (EyeLayerReady)
        if (g_visMaskExt)
            p_xrGetInstanceProcAddr(g_inst, "xrGetVisibilityMaskKHR", (PFN_xrVoidFunction*)&p_xrGetVisibilityMaskKHR);

        XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES};
        p_xrGetInstanceProperties(g_inst, &ip);
        strncpy_s(g_runtimeName, ip.runtimeName, _TRUNCATE);
        sprintf_s(g_runtimeVer, "%u.%u.%u", XR_VERSION_MAJOR(ip.runtimeVersion), XR_VERSION_MINOR(ip.runtimeVersion),
                  XR_VERSION_PATCH(ip.runtimeVersion));
        Log("xr: runtime %s %s", ip.runtimeName, g_runtimeVer);

        XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
        sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        if (!Check(p_xrGetSystem(g_inst, &sgi, &g_sys), "xrGetSystem")) {
            p_xrDestroyInstance(g_inst);
            g_inst = XR_NULL_HANDLE;
            g_noHmd = true;
            return false;
        }

        XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
        if (!Check(p_xrGetD3D12GraphicsRequirementsKHR(g_inst, g_sys, &req), "graphics requirements")) return false;

        if (!RsSessionDevice() && FAILED(sc->GetDevice(IID_PPV_ARGS(&g_dev)))) return false;
        LUID luid = g_dev->GetAdapterLuid();
        sameGpu = memcmp(&luid, &req.adapterLuid, sizeof(LUID)) == 0;
        if (!sameGpu) Log("xr: WARNING game GPU differs from HMD GPU");
    } else {   // (OpenXR: the graphics requirements are asked for before a session is made - each one)
        XrGraphicsRequirementsD3D12KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D12_KHR};
        p_xrGetD3D12GraphicsRequirementsKHR(g_inst, g_sys, &req);
        Log("xr: VR on again - a new session (the instance and device kept)");
    }

    // OpenXR Toolkit: no game list calls while it hooks them, until Init returns (see dxhook DxHoldLists)
    struct XrStartHold { XrStartHold() { DxHoldLists(true); } ~XrStartHold() { DxHoldLists(false); } } xrStartHold;
    XrGraphicsBindingD3D12KHR gb{XR_TYPE_GRAPHICS_BINDING_D3D12_KHR};
    gb.device = g_dev;
    gb.queue = g_queue;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = g_sys;
    if (!Check(p_xrCreateSession(g_inst, &sci, &g_sess), "xrCreateSession")) return false;

    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.f;
    if (!Check(p_xrCreateReferenceSpace(g_sess, &rs, &g_space), "reference space")) return false;

    DXGI_SWAP_CHAIN_DESC d{};
    sc->GetDesc(&d);
    g_w = d.BufferDesc.Width;
    g_h = d.BufferDesc.Height;
    g_fmt = d.BufferDesc.Format;
    if (!PickXrFormat()) return false;
    {
        wchar_t pini[MAX_PATH], pv[16];
        XrSettingsPath(pini);
        GetPrivateProfileStringW(L"settings", L"plain_views", L"auto", pv, 16, pini);
        g_plainCfg = pv[0] == L'0' ? 0 : pv[0] == L'1' ? 1 : -1;
        bool steamvr = strstr(g_runtimeName, "SteamVR") != nullptr, fixedFov = XrFovMutable() == 0;
        g_plain = g_plainCfg == 1 || (g_plainCfg < 0 && (steamvr || fixedFov));
        Log("xr: plain views %s (%s plain_views=%ls%s)%s", g_plain ? "ON" : "off", "gh6vr.ini", pv,
            g_plainCfg < 0 && fixedFov && !steamvr ? "; the runtime fixes the field of view, fovMutable 0" : "",
            g_plain ? ": the eye pictures are redrawn into the runtime's own view before they are handed over" : "");
    }
    g_ow = g_w, g_oh = g_h;
    {
        unsigned ow = 0, oh = 0;
        if (DxUpscaleOutput(&ow, &oh) && ow > g_w && oh > g_h) {
            g_ow = ow, g_oh = oh;
            Log("xr: upscaling: game renders %ux%u, headset images %ux%u", g_w, g_h, g_ow, g_oh);
        }
    }
    bool sizeNew = g_restartFromW && (g_ow != g_restartFromW || g_oh != g_restartFromH);   // (a restart for a new size)
    if (sizeNew) HeadsetTrimFollow(g_restartFromW, g_restartFromH, g_ow, g_oh);
    for (int i = 0; i < 2; i++)
        if (!MakeSwap(g_swap[i], g_ow, g_oh)) return false;
    g_flatCapW = (std::max)(UINT(g_w), UINT(g_ow)), g_flatCapH = (std::max)(UINT(g_h), UINT(g_oh));
    if (!MakeSwap(g_swap[2], g_flatCapW, g_flatCapH)) return false;           // flat screen: game size
    InitPanelTex(g_ow);
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        g_panelsInEye = GetPrivateProfileIntW(L"settings", L"hud_panels_in_eye", 1, ini) != 0;
    }
    // (made with hud_panels_in_eye on too: big trims fall back to them, see g_panelsTrimCut)
        for (int i = 0; i < kPanels; i++)
            if (!MakeSwap(g_panelSwap[i], PanelTexW(i), PanelTexH(i))) return false;

    if (!g_list) {   // (kept over a VR restart)
        for (auto& a : g_alloc)
            if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
        if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_list))))
            return false;
        g_list->SetName(L"GrayHorizon XR");
        g_list->Close();
        if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) return false;
        g_fenceEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    if (!InitPanelFx()) Log("xr: panel shader unavailable - panels stay square and unfiltered");
    if (!ToastInit()) Log("xr: headset notifications unavailable");
    else if (!MenuInit()) Log("xr: headset menu unavailable");
    Log("xr: session created, 3 swapchains %ux%u format %d", g_w, g_h, (int)g_fmt);
    LogSummary(sameGpu);
    if (again) {
        if (sizeNew) {   // frame generation's pictures at the new size (as XrHeadsetResize)
            WarpOutputResize();
            Log("xr: headset images %ux%u -> %ux%u (VR restarted for it)", g_restartFromW, g_restartFromH, g_ow, g_oh);
        }
        g_restartFromW = g_restartFromH = 0;
        // (GrayHorizon 2026-12-16: said before the restart now - XrToolkitRestartWarn; after it only when it came unannounced)
        bool warned = g_restartWarnedAt && GetTickCount64() - g_restartWarnedAt < 60000;
        g_restartWarnedAt = 0;
        if (g_restartToolkit && !warned) XrToastFor(6000, "Restarted VR to work around\nan OpenXR Toolkit bug");
        else if (!g_restartToolkit) XrToast("VR restarted");
        g_restartToolkit = false;
        return true;
    }
    if (const char* other = OtherVrMod())
        // three lines (2026-12-20, seen on a livestream: on one line it was cut off at the smallest font)
        XrToastFor(20000, "Another mod found:\n%s\nRemove it if the picture freezes.", other);
    else
        XrToastFor(6000, "FH6 VR %s%s", FH4VR_VERSION, GhTr(g_safeMode ? "  -  SAFE MODE" : g_halfRate ? (g_afrWarp ? "  -  frame generation" : "  -  half rate") : ""));
    XrSetupNagStart();   // a setup start: the headset says to restart, for the first minute
    return true;
}

// noinline + a static buffer: runs on the game's Present thread, sometimes on a small stack the game manages itself
// (GitHub issue #3: inlined into XrOnPresent, OpenXR's 4 KB event buffer made it overflow such a stack)
__declspec(noinline) void PollEvents()
{
    static XrEventDataBuffer ev;   // (only its header is set: "ev = {...}" builds a 4 KB temporary on the stack)
    ev.type = XR_TYPE_EVENT_DATA_BUFFER;
    ev.next = nullptr;
    while (p_xrPollEvent(g_inst, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            auto* s = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
            g_state = s->state;
            Log("xr: session state %d", (int)g_state);
            // The automatic recenter at VR start can run before the headset is on the head and
            // tracking (2026-10-03: FOCUSED came 3.5 s after 3D started; the view swung around
            // until a manual recenter). Recenter once more the first time the session is focused.
            static bool focusedOnce;
            if (g_state == XR_SESSION_STATE_FOCUSED && !focusedOnce) {
                focusedOnce = true;
                g_recenterPending = true;
                Log("xr: first focus - recentering on the tracked head");
            }
            if (g_state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                g_running = Check(p_xrBeginSession(g_sess, &bi), "xrBeginSession");
            } else if (g_state == XR_SESSION_STATE_STOPPING) {
                if (g_endPending && g_endDone) WaitForSingleObject(g_endDone, 500);   // end_thread: the last frame first
                p_xrEndSession(g_sess);
                g_running = false;
            }
        }
        ev.type = XR_TYPE_EVENT_DATA_BUFFER;
        ev.next = nullptr;
    }
}

// Panel shader: the captured rectangle is copied into a staging texture, then drawn into the
// panel swapchain image with a circular soft-edged mask and a brightness ramp that darkens
// the background (the game has already blended the HUD over the scene, so luminance is the
// only handle). Output is premultiplied alpha; the quad layer blends with source alpha.
const char kPanelHlsl[] = R"(
cbuffer C : register(b0) { float2 uvScale; float roundMask; float opac; float dim; float lo; float hi; float layerIn; float4 cut; };
static const float edge = 0.04;
Texture2D t0 : register(t0);
SamplerState s0 : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    V o; o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
float4 PS(V i) : SV_Target {
    // layerIn: 0 / 1 = the source is the game's frame / the HUD layer; + 10 = calibrating this element: a red frame
    bool outl = layerIn > 5.0;
    float layer = outl ? layerIn - 10.0 : layerIn;
    float2 fb = 5.0 * fwidth(i.uv);
    bool frame = outl && (i.uv.x < fb.x || i.uv.x > 1.0 - fb.x || i.uv.y < fb.y || i.uv.y > 1.0 - fb.y);
    float4 s = t0.Sample(s0, i.uv * uvScale);
    float3 c = s.rgb;
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    if (layer < 0.5) c *= lerp(dim, 1.0, smoothstep(lo, hi, l));   // darken the scene behind the HUD
    float a = 1.0;
    float2 q = i.uv * 2.0 - 1.0;
    // shapes 1-3 on a panel that is not square (cut.w = its width / height in pixels, 0 = not given): a true circle, as
    // wide as the panel's shorter side, in its middle (2026-12-17: a wide speedo area drew an oval backing - YouTube video)
    float2 qc = q;
    if (roundMask > 0.5 && roundMask < 3.5 && cut.w > 0.0) qc = cut.w > 1.0 ? float2(q.x * cut.w, q.y) : float2(q.x, q.y / cut.w);
    if (roundMask > 0.5) a = 1.0 - smoothstep(1.0 - edge, 1.0, length(qc));
    // shape 2: circle, but the bottom-right quarter stays square (speedo's digital readout)
    if (roundMask > 1.5 && roundMask < 2.5 && q.x > 0.0 && q.y > 0.0) a = 1.0 - smoothstep(1.0 - edge, 1.0, max(q.x, q.y));
    // shape 3: circle plus a square tab at the bottom centre (FH6's digital speed/gear readout);
    // the decimals are the tab's half-width (3.35 = 35% of the panel each side), 3 = 0.5
    if (roundMask > 2.5 && roundMask < 3.5) {
        float tw = frac(roundMask) > 0.01 ? frac(roundMask) : 0.5;
        float tab = (1.0 - smoothstep(tw - edge, tw, abs(q.x))) * (1.0 - smoothstep(1.0 - edge, 1.0, q.y));
        if (q.y > 0.0) a = max(a, tab);
    }
    // shape 4: square with a round bite taken out - the map's circle (cut = its centre and radii
    // in this panel's uv), for what FH6 wraps around the minimap (ANNA menu, chat)
    if (roundMask > 3.5 && roundMask < 4.5) {
        a = 1.0;
        if (cut.z > 0.0) a = smoothstep(1.0 - edge, 1.0, length((i.uv - cut.xy) / cut.zw));
        // the decimals: below this height (uv, stored * 0.45) the corner under the map is left out too
        // (the ANNA / LINK buttons below the map's flat bottom)
        float below = frac(roundMask + 0.5) - 0.5;
        if (below > 0.001 && i.uv.y > below / 0.45 && i.uv.x < cut.x + 0.7 * cut.z) a = 0.0;
    }
    // shape 5: square without its top-left corner (cut.xy = the corner's extent in uv): the part
    // of the bottom strip that belongs to the chat / ANNA panel
    if (roundMask > 4.5 && roundMask < 5.5) a = (i.uv.x < cut.x && i.uv.y < cut.y) ? 0.0 : 1.0;
    // shape 6: the map - a circle as wide as the panel, a label tab above it, a flat bottom
    // (cut.x = the circle's centre, cut.y = its radius, cut.z = where the bottom is cut; all in v)
    if (roundMask > 5.5 && roundMask < 6.5) {
        a = 1.0 - smoothstep(1.0 - edge, 1.0, length(float2(q.x, (i.uv.y - cut.x) / cut.y)));
        if (i.uv.y < cut.x) a = max(a, 1.0 - smoothstep(0.56 - edge, 0.56, abs(q.x)));
        if (i.uv.y > cut.z) a = 0.0;
    }
    // shape 7: the top strip with the race positions band below it at its right end only (cut.x = where the band starts,
    // cut.y = the strip's bottom; uv)
    if (roundMask > 6.5) a = (i.uv.y > cut.y && i.uv.x < cut.x) ? 0.0 : 1.0;
    // (its outline when calibrating: also along the inside of the L - the strip's bottom left of the band, the band's left side)
    if (roundMask > 6.5 && outl) frame = frame || (i.uv.x < cut.x && i.uv.y <= cut.y && i.uv.y > cut.y - fb.y) ||
                                         (i.uv.y > cut.y && i.uv.x >= cut.x && i.uv.x < cut.x + fb.x);
    // hud_layer: the source is the HUD alone, drawn over transparent (premultiplied). Its own
    // opacity - at least its brightest channel - so nothing of the scene is in the panel.
    // Behind it a dark backing of opacity 1 - dim (the panel's dim setting: brightness kept for
    // the background), so the HUD stays at full brightness over a dimmed world.
    // opac: the opacity of the element's own picture. The backing behind it follows dim alone (2026-10-09: the
    // opacity used to fade the backing too, so a faint map could not have a dark backing).
    float4 o = float4(c * a * opac, a * opac);
    if (layer > 0.5) {
        float ca = saturate(max(s.a, max(c.r, max(c.g, c.b)))) * opac;
        o = float4(c * opac * a, max(ca, 1.0 - dim) * a);
    }
    return (frame && (roundMask < 6.5 || a > 0.5)) ? float4(1.0, 0.1, 0.1, 1.0) : o;
}
)";
struct PanelFx {
    bool ok;
    ID3D12RootSignature* rs;
    ID3D12PipelineState* pso;
    ID3D12DescriptorHeap* srvHeap;      // shader visible, one SRV per panel
    ID3D12DescriptorHeap* rtvHeap;      // one RTV per panel swapchain image
    UINT srvInc, rtvInc;
    ID3D12Resource* staging[kPanels];   // PanelTexW(i) x kPanelTex, COPY_DEST <-> PIXEL_SHADER_RESOURCE
    UINT rtvBase[kPanels];
    // HUD layer over the eye image when nothing is upscaled (kHudBlendHlsl)
    ID3D12PipelineState* psoHud;
    ID3D12DescriptorHeap* eyeRtvHeap;   // one RTV per eye swapchain image
    UINT eyeRtvBase[2];
    ID3D12Resource* hudSrvFor;          // the texture the SRV in slot kPanels is for
    // hud_panels_in_eye: the panel shader on a quad projected into an eye picture (kPanelEyeHlsl's VS), blended over it
    ID3D12RootSignature* rsEye;
    ID3D12PipelineState* psoEye;
} g_fx;

bool PanelFxDisabled()
{
    wchar_t path[MAX_PATH];
    PanelFile(path);
    FILE* f = nullptr;
    bool off = false;
    if (_wfopen_s(&f, path, L"r") == 0 && f) {
        char line[256];
        while (fgets(line, sizeof(line), f))
            if (!strncmp(line, "fx=0", 4)) off = true;
        fclose(f);
    }
    return off;
}

// The HUD layer (premultiplied, same size as the eye image) blended over the eye image, moved
// sideways by the per-eye HUD shift in whole pixels. amode: hud_layer_alpha.
const char kHudBlendHlsl[] = R"(
cbuffer C : register(b0) { float shift; float amode; float2 pad; float4 p1; float4 p2; };
Texture2D t0 : register(t0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    V o; o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
float4 PS(V i) : SV_Target {
    float4 u = t0.Load(int3(int(i.pos.x) - int(shift), int(i.pos.y), 0));
    float a = amode > 1.5 ? sqrt(saturate(u.a)) : (amode > 0.5 ? saturate(u.a) : 0.0);
    return float4(u.rgb, a);
}
)";

// hud_panels_in_eye: the panel's quad, its corners already in the eye picture's clip space (PanelsIntoEye); the pixel
// shader is the panel shader (kPanelHlsl: its constants are the first 12)
const char kPanelEyeHlsl[] = R"(
cbuffer C : register(b0) { float4 k0; float4 k1; float4 k2; float4 c0; float4 c1; float4 c2; float4 c3; };
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    // (the corners by name, no array: Direct3D allows no arrays in root constants - an AMD player's HUD went missing, 2026-12-29)
    V o; o.uv = float2(id & 1, id >> 1); o.pos = id < 2 ? (id == 0 ? c0 : c1) : (id == 2 ? c2 : c3); return o;
}
)";

bool InitPanelFx()
{
    if (PanelFxDisabled()) {
        Log("xr: panel fx off (fx=0 in gh6vr_panels.ini)");
        return false;
    }
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(kPanelHlsl, sizeof(kPanelHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &err))
        || FAILED(D3DCompile(kPanelHlsl, sizeof(kPanelHlsl) - 1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps,
                             &err))) {
        Log("xr: panel shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 32};   // (20: the plain views' trim preview bounds, 2026-12-04; 32: their head turn, 2026-12-19)
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{2, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* rsb = nullptr;
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err);
    if (FAILED(hr)) {
        Log("xr: panel fx: serialize root signature 0x%08x %s", hr, err ? (const char*)err->GetBufferPointer() : "");
        return false;
    }
    hr = g_dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&g_fx.rs));
    if (FAILED(hr)) {
        Log("xr: panel fx: root signature 0x%08x", hr);
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_fx.rs;
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = g_fmt;
    pd.SampleDesc.Count = 1;
    hr = g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_fx.pso));
    if (FAILED(hr)) {
        Log("xr: panel fx: pipeline state 0x%08x", hr);
        return false;
    }
    if (g_plain) {
        ID3DBlob *pvs = nullptr, *pps = nullptr, *perr = nullptr;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC qd = pd;
        if (SUCCEEDED(D3DCompile(kPlainHlsl, sizeof(kPlainHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &pvs, &perr)) &&
            SUCCEEDED(D3DCompile(kPlainHlsl, sizeof(kPlainHlsl) - 1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &pps, &perr))) {
            qd.VS = {pvs->GetBufferPointer(), pvs->GetBufferSize()};
            qd.PS = {pps->GetBufferPointer(), pps->GetBufferSize()};
            hr = g_dev->CreateGraphicsPipelineState(&qd, IID_PPV_ARGS(&g_plainPso));
            if (FAILED(hr)) g_plainPso = nullptr;
        }
        if (!g_plainPso) {
            Log("xr: plain views: shader / pipeline failed (0x%08x %s) - off", hr, perr ? (const char*)perr->GetBufferPointer() : "");
            g_plain = false;
        }
    }

    D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kPanels + 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    hr = g_dev->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&g_fx.srvHeap));
    if (FAILED(hr)) {
        Log("xr: panel fx: srv heap 0x%08x", hr);
        return false;
    }
    UINT nImg = 0;
    for (const Swap& ps : g_panelSwap) nImg += UINT(ps.images.size());
    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, nImg ? nImg : 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};   // (none: in the eye pictures)
    hr = g_dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&g_fx.rtvHeap));
    if (FAILED(hr)) {
        Log("xr: panel fx: rtv heap (%u) 0x%08x", nImg, hr);
        return false;
    }
    g_fx.srvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_fx.rtvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = td.Height = 256;
    td.DepthOrArraySize = td.MipLevels = 1;
    td.Format = g_fmt;
    td.SampleDesc.Count = 1;
    UINT rtv = 0;
    for (int i = 0; i < kPanels; i++) {
        td.Width = PanelTexW(i);
        td.Height = PanelTexH(i);
        hr = g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&g_fx.staging[i]));
        if (FAILED(hr)) {
            Log("xr: panel fx: staging %d 0x%08x", i, hr);
            return false;
        }
    }
    // Runtime swapchain textures may be TYPELESS: views need an explicit format, and a view
    // without one on a typeless resource is invalid (can remove the device). Check first.
    if (nImg) {
        D3D12_RESOURCE_DESC imgDesc = g_panelSwap[0].images[0].texture->GetDesc();
        Log("xr: panel fx: swapchain image format %d, game format %d", (int)imgDesc.Format, (int)g_fmt);
    } else {
        Log("xr: panel fx: no panel swapchains (hud_panels_in_eye=1: the panels go into the eye pictures)");
    }
    D3D12_RENDER_TARGET_VIEW_DESC rvd{};
    rvd.Format = g_fmt;
    rvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_SHADER_RESOURCE_VIEW_DESC svd{};
    svd.Format = g_fmt;
    svd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    svd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    svd.Texture2D.MipLevels = 1;
    for (int i = 0; i < kPanels; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_fx.srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * g_fx.srvInc;
        g_dev->CreateShaderResourceView(g_fx.staging[i], &svd, h);
        g_fx.rtvBase[i] = rtv;
        for (auto& img : g_panelSwap[i].images) {
            D3D12_CPU_DESCRIPTOR_HANDLE r = g_fx.rtvHeap->GetCPUDescriptorHandleForHeapStart();
            r.ptr += SIZE_T(rtv++) * g_fx.rtvInc;
            g_dev->CreateRenderTargetView(img.texture, &rvd, r);
        }
    }
    hr = g_dev->GetDeviceRemovedReason();
    if (hr != S_OK) {
        Log("xr: panel fx: DEVICE REMOVED after setup 0x%08x", hr);
        return false;
    }
    // HUD layer blend (eye images are RENDER_TARGET between copies)
    {
        ID3DBlob *hvs = nullptr, *hps = nullptr;
        UINT nEye = UINT(g_swap[0].images.size() + g_swap[1].images.size());
        D3D12_DESCRIPTOR_HEAP_DESC eh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, nEye, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC hd = pd;
        if (SUCCEEDED(D3DCompile(kHudBlendHlsl, sizeof(kHudBlendHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &hvs, &err)) &&
            SUCCEEDED(D3DCompile(kHudBlendHlsl, sizeof(kHudBlendHlsl) - 1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &hps, &err)) &&
            nEye && SUCCEEDED(g_dev->CreateDescriptorHeap(&eh, IID_PPV_ARGS(&g_fx.eyeRtvHeap)))) {
            hd.VS = {hvs->GetBufferPointer(), hvs->GetBufferSize()};
            hd.PS = {hps->GetBufferPointer(), hps->GetBufferSize()};
            auto& bt = hd.BlendState.RenderTarget[0];
            bt.BlendEnable = TRUE;
            bt.SrcBlend = bt.SrcBlendAlpha = D3D12_BLEND_ONE;
            bt.DestBlend = bt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            bt.BlendOp = bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            if (SUCCEEDED(g_dev->CreateGraphicsPipelineState(&hd, IID_PPV_ARGS(&g_fx.psoHud)))) {
                UINT at = 0;
                for (int e = 0; e < 2; e++) {
                    g_fx.eyeRtvBase[e] = at;
                    for (auto& img : g_swap[e].images) {
                        D3D12_CPU_DESCRIPTOR_HANDLE r = g_fx.eyeRtvHeap->GetCPUDescriptorHandleForHeapStart();
                        r.ptr += SIZE_T(at++) * g_fx.rtvInc;
                        g_dev->CreateRenderTargetView(img.texture, &rvd, r);
                    }
                }
            } else {
                g_fx.psoHud = nullptr;
            }
        }
        Log("xr: HUD layer blend %s", g_fx.psoHud ? "ready" : "unavailable");
        if (g_fx.psoHud && g_ow == g_w && g_oh == g_h) DxHudLayerNative(g_dev, g_w, g_h, int(g_fmt));
    }
    // hud_panels_in_eye: 28 constants (the panel shader's 12, then the 4 corners) for both shaders
    if (g_fx.eyeRtvHeap) {
        ID3DBlob *evs = nullptr, *ersb = nullptr, *eerr = nullptr;
        D3D12_ROOT_PARAMETER ep[2] = {params[0], params[1]};
        ep[0].Constants = {0, 0, 28};
        ep[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC ersd{2, ep, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        HRESULT ehr = E_FAIL;
        if (SUCCEEDED(D3DCompile(kPanelEyeHlsl, sizeof(kPanelEyeHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &evs, &eerr)) &&
            SUCCEEDED(D3D12SerializeRootSignature(&ersd, D3D_ROOT_SIGNATURE_VERSION_1, &ersb, &eerr)) &&
            SUCCEEDED(g_dev->CreateRootSignature(0, ersb->GetBufferPointer(), ersb->GetBufferSize(), IID_PPV_ARGS(&g_fx.rsEye)))) {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC ed = pd;
            ed.pRootSignature = g_fx.rsEye;
            ed.VS = {evs->GetBufferPointer(), evs->GetBufferSize()};
            auto& bt = ed.BlendState.RenderTarget[0];   // premultiplied, as the quad layers
            bt.BlendEnable = TRUE;
            bt.SrcBlend = bt.SrcBlendAlpha = D3D12_BLEND_ONE;
            bt.DestBlend = bt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
            bt.BlendOp = bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            ehr = g_dev->CreateGraphicsPipelineState(&ed, IID_PPV_ARGS(&g_fx.psoEye));
            if (FAILED(ehr)) g_fx.psoEye = nullptr;
        }
        Log("xr: HUD panels into the eye pictures %s (0x%08x%s%s)", g_fx.psoEye ? "ready" : "unavailable", ehr, eerr ? " " : "",
            eerr ? (const char*)eerr->GetBufferPointer() : "");
    }
    g_fx.ok = true;
    Log("xr: panel fx ready");
    return true;
}

void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to);

// Lay the HUD layer (state RENDER_TARGET) over eye e's swapchain image idx (state RENDER_TARGET).
void BlendHud(ID3D12Resource* hud, int e, uint32_t idx, const EyeRender& f)
{
    if (hud != g_fx.hudSrvFor) {
        D3D12_SHADER_RESOURCE_VIEW_DESC svd{};
        svd.Format = g_fmt;
        svd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        svd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        svd.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_fx.srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(kPanels) * g_fx.srvInc;
        g_dev->CreateShaderResourceView(hud, &svd, h);
        g_fx.hudSrvFor = hud;
    }
    float sb = f.hudDepthB;
    if (g_perEye && g_hudMode != 0) sb += f.hudB * g_hudShift;
    Barrier(hud, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_fx.eyeRtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(g_fx.eyeRtvBase[e] + idx) * g_fx.rtvInc;
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(g_ow), float(g_oh), 0, 1};
    D3D12_RECT sc{0, 0, LONG(g_ow), LONG(g_oh)};
    g_list->RSSetViewports(1, &vp);
    g_list->RSSetScissorRects(1, &sc);
    g_list->SetGraphicsRootSignature(g_fx.rs);
    g_list->SetPipelineState(g_fx.psoHud);
    ID3D12DescriptorHeap* heaps[] = {g_fx.srvHeap};
    g_list->SetDescriptorHeaps(1, heaps);
    float k[12] = {floorf(sb * 0.5f * float(g_ow) + 0.5f), float(DxHudLayerAlpha())};
    g_list->SetGraphicsRoot32BitConstants(0, 12, k, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_fx.srvHeap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += UINT64(kPanels) * g_fx.srvInc;
    g_list->SetGraphicsRootDescriptorTable(1, g);
    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_list->DrawInstanced(3, 1, 0, 0);
    Barrier(hud, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
}

// Plain views: the second pair of swapchains (made on the first eye frame, when the frustums are known).
bool PlainEnsure(const EyeRender& f)
{
    if (g_plainSwap[0].h) return true;
    if (g_plainFailed) return false;
    g_plainFailed = true;   // until everything below worked
    float sw = f.tanL + f.tanR, sh = f.tanU + f.tanD;
    if (sw <= 0.f || sh <= 0.f || f.rtL + f.rtR <= 0.f || f.rtU + f.rtD <= 0.f) return false;
    // the same pixels per tangent as the picture has, over the runtime's whole view
    float w = float(g_ow) / sw * (f.rtL + f.rtR), h = float(g_oh) / sh * (f.rtU + f.rtD);
    float fit = fminf(1.f, fminf(8192.f / w, 8192.f / h));
    g_plainW = (UINT(w * fit) + 7) & ~7u;
    g_plainH = (UINT(h * fit) + 7) & ~7u;
    if (g_plainW > 8192) g_plainW = 8192;
    if (g_plainH > 8192) g_plainH = 8192;
    for (int e = 0; e < 2; e++)
        if (!MakeSwapRoom(g_plainSwap[e], nullptr, g_plainW, g_plainH)) return false;   // (the swapchain limit: FH3 stress test,
                                                                                       // 2026-12-05 - plain views went off)
    UINT nOut = UINT(g_plainSwap[0].images.size() + g_plainSwap[1].images.size());
    UINT nIn = UINT(g_swap[0].images.size() + g_swap[1].images.size());
    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, nOut, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC sh2{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, nIn, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (!nOut || !nIn || FAILED(g_dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&g_plainRtvHeap))) ||
        FAILED(g_dev->CreateDescriptorHeap(&sh2, IID_PPV_ARGS(&g_plainSrvHeap))))
        return false;
    D3D12_RENDER_TARGET_VIEW_DESC rvd{};
    rvd.Format = g_fmt;
    rvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    D3D12_SHADER_RESOURCE_VIEW_DESC svd{};
    svd.Format = g_fmt;
    svd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    svd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    svd.Texture2D.MipLevels = 1;
    UINT ro = 0, so = 0;
    UINT srvInc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    for (int e = 0; e < 2; e++) {
        g_plainRtvBase[e] = ro;
        for (auto& img : g_plainSwap[e].images) {
            D3D12_CPU_DESCRIPTOR_HANDLE r = g_plainRtvHeap->GetCPUDescriptorHandleForHeapStart();
            r.ptr += SIZE_T(ro++) * g_fx.rtvInc;
            g_dev->CreateRenderTargetView(img.texture, &rvd, r);
        }
        g_plainSrvBase[e] = so;
        for (auto& img : g_swap[e].images) {
            D3D12_CPU_DESCRIPTOR_HANDLE c = g_plainSrvHeap->GetCPUDescriptorHandleForHeapStart();
            c.ptr += SIZE_T(so++) * srvInc;
            g_dev->CreateShaderResourceView(img.texture, &svd, c);
        }
    }
    if (g_dev->GetDeviceRemovedReason() != S_OK) return false;
    Log("xr: plain views: %ux%u per eye for the runtime's view (L%.1f R%.1f U%.1f D%.1f deg), from %ux%u pictures (L%.1f R%.1f U%.1f D%.1f, turned %.2f deg)",
        g_plainW, g_plainH, atanf(f.rtL) * 57.29578f, atanf(f.rtR) * 57.29578f, atanf(f.rtU) * 57.29578f, atanf(f.rtD) * 57.29578f,
        g_ow, g_oh, atanf(f.tanL) * 57.29578f, atanf(f.tanR) * 57.29578f, atanf(f.tanU) * 57.29578f, atanf(f.tanD) * 57.29578f,
        f.pcant * 57.29578f);
    g_plainFailed = false;
    return true;
}

// ONE HEAD POSE PER HEADSET FRAME (GitHub #30, 2026-12-19). At half rate the two eyes of a headset frame were drawn for
// head poses one game frame apart, and each went out with its own. A runtime may reproject each eye from its own pose, but
// a streaming headset's driver (Pico Connect, SteamVR) that keeps one pose per frame would show the other eye off by one
// frame's head turn, the other way round every frame: the right eye jitters on head moves. (Confirmed by the player on a Pico 4 through Pico Connect, 2026-12-20.)
// The plain-view redraw now turns the older eye's picture to the new frame's head direction itself, and both views go out
// with that direction. Plain views only (SteamVR, Meta Link). The moved picture's head position (g_warpKPos) goes out with
// it too: until now the plain view named the position before the move. gh6vr.ini half_one_pose=0: as 1.7.0 (re-read every 5 s).
bool g_onePose = true;
unsigned g_opN;               // the 5 s report: older pictures turned, and how far
double g_opSum, g_opMax;
EyeRender g_lastDrawn[2];     // each eye's latest drawn frame (its picture: g_swap[eye].images[last])
bool OnePoseOn()
{
    static ULONGLONG at;
    ULONGLONG now = GetTickCount64();
    if (!at || now - at >= 5000) {
        bool first = !at;
        at = now;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        bool on = GetPrivateProfileIntW(L"settings", L"half_one_pose", 1, ini) != 0;
        if (first || on != g_onePose)
            Log("xr: half rate: %s (half_one_pose)", on ? "both eyes go out with the new frame's head direction" : "each eye with its own head direction, as 1.7.0");
        g_onePose = on;
    }
    return g_onePose;
}
// rows of conj(a) * b: a direction in view b -> the same direction in view a
void TurnRows(const XrQuaternionf& a, const XrQuaternionf& b, float* m)
{
    float x = a.w * b.x - a.x * b.w - a.y * b.z + a.z * b.y;
    float y = a.w * b.y + a.x * b.z - a.y * b.w - a.z * b.x;
    float z = a.w * b.z - a.x * b.y + a.y * b.x - a.z * b.w;
    float w = a.w * b.w + a.x * b.x + a.y * b.y + a.z * b.z;
    float r[12] = {1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y), 1.f,
                   2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x), 0.f,
                   2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y), 0.f};
    memcpy(m, r, sizeof r);
    double deg = 2.0 * asin(fmin(1.0, sqrt(double(x) * x + double(y) * y + double(z) * z))) * 57.29578;
    g_opN++, g_opSum += deg;
    if (deg > g_opMax) g_opMax = deg;
}

// Redraw eye e's finished picture (img, state RENDER_TARGET, image idx of its swapchain) into its plain swapchain.
// Returns true when a plain image was acquired (the caller releases it after the list has been executed).
// to: the pose it is shown with, when that is not the one it was drawn for (half rate's older eye) - the picture is turned to it.
bool PlainRecord(ID3D12Resource* img, int e, uint32_t idx, const EyeRender& f, const XrPosef* to = nullptr)
{
    if (!g_plainPso || !PlainEnsure(f)) {
        if (g_plain) Log("xr: plain views: setup failed - off, the pictures go to the runtime as they are");
        g_plain = false;
        return false;
    }
    uint32_t pidx = 0;
    XrSwapchainImageWaitInfo pw{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    pw.timeout = XR_INFINITE_DURATION;
    if (!Check(p_xrAcquireSwapchainImage(g_plainSwap[e].h, nullptr, &pidx), "acquire plain")) return false;
    if (!Check(p_xrWaitSwapchainImage(g_plainSwap[e].h, &pw), "wait plain")) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_plainSwap[e].h, &ri);
        return false;
    }
    GhDescOnce(e ? "plain-views target, right eye" : "plain-views target, left eye", g_plainSwap[e].images[pidx].texture);   // GitHub #27
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_plainRtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(g_plainRtvBase[e] + pidx) * g_fx.rtvInc;
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(g_plainW), float(g_plainH), 0, 1};
    D3D12_RECT sc{0, 0, LONG(g_plainW), LONG(g_plainH)};
    g_list->RSSetViewports(1, &vp);
    g_list->RSSetScissorRects(1, &sc);
    g_list->SetGraphicsRootSignature(g_fx.rs);
    g_list->SetPipelineState(g_plainPso);
    ID3D12DescriptorHeap* heaps[] = {g_plainSrvHeap};
    g_list->SetDescriptorHeaps(1, heaps);
    float k[32] = {f.rtL, f.rtR, f.rtU, f.rtD, f.tanL, f.tanR, f.tanU, f.tanD, sinf(f.pcant), cosf(f.pcant), 1.f, 1.f};
    if (g_trimPrevOn) {   // trim preview: the new trim's bounds and the untrimmed ones, in the picture's plane (0 = none)
        float t[4] = {f.tanL, f.tanR, f.tanU, f.tanD};
        if (!TrimBounds(e, t, k + 12, k + 16)) memset(k + 12, 0, 8 * sizeof(float));
    }
    if (to) TurnRows({f.oqx, f.oqy, f.oqz, f.oqw}, to->orientation, k + 20);
    g_list->SetGraphicsRoot32BitConstants(0, 32, k, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_plainSrvHeap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += UINT64(g_plainSrvBase[e] + idx) * g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    g_list->SetGraphicsRootDescriptorTable(1, g);
    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_list->DrawInstanced(3, 1, 0, 0);
    Barrier(img, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_plainPose[e] = to ? *to : XrPosef{{f.oqx, f.oqy, f.oqz, f.oqw}, {f.rpx, f.rpy, f.rpz}};
    g_plainFov[e] = {atanf(-f.rtL), atanf(f.rtR), atanf(f.rtU), atanf(-f.rtD)};
    return true;
}

// The panel shader's constants for panel i, its cut w x h (layer: cut from the HUD layer).
void PanelConsts(int i, UINT w, UINT h, bool layer, float* out)
{
    const PanelCfg& c = g_panels[i];
    float k[12] = {float(w) / float(PanelTexW(i)), float(h) / float(PanelTexH(i)), c.round, PanelAlwaysOn(c.name) ? c.alpha : 1.f, g_sceneNoBacking ? 1.f : c.dim, c.lo, c.hi,
                   (layer ? 1.f : 0.f) + (i == g_calibSel && !PanelAlwaysOn(c.name) ? 10.f : 0.f)};
    if (c.round > 0.5f && c.round < 3.5f && w > 0 && h > 0) k[11] = float(w) / float(h);   // (the round shapes' true circle)
    if (c.round > 3.5f && c.round < 4.5f && c.x1 > c.x0 && c.y1 > c.y0) {   // the map panel's circle, in this panel's uv
        const PanelCfg& m = g_panels[0];
        float aw = c.x1 - c.x0, ah = c.y1 - c.y0;
        k[8] = (0.5f * (m.x0 + m.x1) - c.x0) / aw;
        k[9] = (0.5f * (m.y0 + m.y1) - c.y0) / ah;
        k[10] = 0.5f * (m.x1 - m.x0) / aw;
        k[11] = 0.5f * (m.y1 - m.y0) / ah;
        if (m.round > 5.5f) {   // map shape 6: the circle is as wide as the area and starts below the label tab
            float rx = 0.5f * (m.x1 - m.x0), asp = PanelAspect(), lab = floorf((m.round - 6.f) * 100.f + 0.001f) / 100.f;
            k[9] = (m.y0 + (lab * 2.f * rx + rx) * asp - c.y0) / ah;
            k[11] = rx * asp / ah;
            // the map's flat bottom, in this element's uv: the corner below it is left out (see the shader)
            float cutoff = (m.round - 6.f) * 100.f + 0.001f;
            cutoff -= floorf(cutoff);
            float line = (m.y0 + (lab * 2.f * rx + 2.f * rx * (1.f - cutoff)) * asp - c.y0) / ah;
            if (cutoff > 0.005f && line > 0.01f && line < 0.99f) k[2] = 4.f + 0.45f * line;
        }
    }
    if (c.round > 5.5f && w > 0 && h > 0) {   // shape 6.LLCC (see the shader)
        float f = (c.round - 6.f) * 100.f + 0.001f, lab = floorf(f) / 100.f, cutoff = f - floorf(f);
        float r = 0.5f * float(w);
        k[8] = (lab * float(w) + r) / float(h);
        k[9] = r / float(h);
        k[10] = (lab * float(w) + 2.f * r * (1.f - cutoff)) / float(h);
    }
    if (c.round > 4.5f && c.round < 5.5f && c.x1 > c.x0 && c.y1 > c.y0) {   // the "anna" panel's area, in this panel's uv
        for (const PanelCfg& an : g_panels)
            if (!strcmp(an.name, "anna")) {
                k[8] = (an.x1 - c.x0) / (c.x1 - c.x0);
                k[9] = (an.y1 - c.y0) / (c.y1 - c.y0);
            }
    }
    if (g_panelTail[i] && h > g_panelTail[i] && c.x1 > c.x0) {   // shape 7: the strip, and the positions band only at its right end
        k[2] = 7.f;
        k[8] = fminf(1.f, fmaxf(0.f, (kPosColX - c.x0) / (c.x1 - c.x0)));
        k[9] = float(h - g_panelTail[i]) / float(h);
    }
    memcpy(out, k, sizeof(k));
}

// Draw panel i from its staging texture into swapchain image idx (state RENDER_TARGET).
void DrawPanel(int i, uint32_t idx, UINT w, UINT h, bool layer)
{
    const PanelCfg& c = g_panels[i];
    Barrier(g_fx.staging[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_fx.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(g_fx.rtvBase[i] + idx) * g_fx.rtvInc;
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    {   // only the top-left w x h is drawn: wipe the whole texture when the size or the calibration outline changes,
        // or the old picture's edge (the outline's red) stays next to the new one and is filtered in
        static UINT lastW[kPanels], lastH[kPanels];
        static bool lastOutl[kPanels];
        static int wipe[kPanels];
        bool outl = i == g_calibSel && !PanelAlwaysOn(c.name);
        if (w != lastW[i] || h != lastH[i] || outl != lastOutl[i]) {
            lastW[i] = w, lastH[i] = h, lastOutl[i] = outl;
            wipe[i] = 8;   // every image of the swapchain, with some spare
        }
        if (wipe[i] > 0) {
            wipe[i]--;
            const float none[4] = {0.f, 0.f, 0.f, 0.f};
            g_list->ClearRenderTargetView(rtv, none, 0, nullptr);
        }
    }
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    g_list->RSSetViewports(1, &vp);
    g_list->RSSetScissorRects(1, &sc);
    g_list->SetGraphicsRootSignature(g_fx.rs);
    g_list->SetPipelineState(g_fx.pso);
    ID3D12DescriptorHeap* heaps[] = {g_fx.srvHeap};
    g_list->SetDescriptorHeaps(1, heaps);
    float k[12];
    PanelConsts(i, w, h, layer, k);
    g_list->SetGraphicsRoot32BitConstants(0, 12, k, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_fx.srvHeap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += UINT64(i) * g_fx.srvInc;
    g_list->SetGraphicsRootDescriptorTable(1, g);
    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_list->DrawInstanced(3, 1, 0, 0);
    Barrier(g_fx.staging[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
}

bool EyeDumpCopy(ID3D12Resource* src, int k)
{
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    UINT64 total = 0;
    g_dev->GetCopyableFootprints(&sd, 0, 1, 0, &g_eyeDumpFp[k], nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                              IID_PPV_ARGS(&g_eyeDumpBuf[k])))) {
        g_eyeDumpBuf[k] = nullptr;
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dd{g_eyeDumpBuf[k], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dd.PlacedFootprint = g_eyeDumpFp[k];
    D3D12_TEXTURE_COPY_LOCATION ss{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    ss.SubresourceIndex = 0;
    g_list->CopyTextureRegion(&dd, 0, 0, 0, &ss, nullptr);
    return true;
}

void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    g_list->ResourceBarrier(1, &b);
}

#define GH_GAME L"FH6"
// Panel i's quad in g_space: fixed in the cockpit relative to the recentered seat pose (c, yaw), facing the neutral head.
// The quad layers (SubmitStereoEye) and the panels drawn into the eye pictures (PanelsIntoEye).
void PanelQuadPose(int i, float yaw, const XrVector3f& c, XrPosef& pose, XrExtent2Df& size)
{
    PanelCfg p = g_panels[i];
    if (g_panelTail[i] && g_panelW[i]) p.py -= 0.5f * p.width * float(g_panelTail[i]) / float(g_panelW[i]);   // (the positions band below)
    float cs = cosf(yaw), sn = sinf(yaw);
    pose.position = {c.x + p.px * cs + p.pz * sn, c.y + p.py, c.z - p.px * sn + p.pz * cs};
    // face the head: +Z of the quad points from the panel back to the neutral head
    float dx = -p.px, dy = -p.py, dz = -p.pz, dl = sqrtf(dx * dx + dy * dy + dz * dz);
    float y2 = 0.5f * (yaw + atan2f(dx, dz)), p2 = 0.5f * asinf(dl > 0 ? -dy / dl : 0.f);
    pose.orientation = {cosf(y2) * sinf(p2), sinf(y2) * cosf(p2), -sinf(y2) * sinf(p2), cosf(y2) * cosf(p2)};
    size = {p.width, p.width * float(g_panelH[i]) / float(g_panelW[i])};
}

// hud_panels_in_eye (2026-12-05): the HUD panels drawn into an eye picture where their quads are, seen from the pose and
// FOV that picture goes to the runtime with - instead of up to 8 quad layers. Each layer costs an acquire / wait / release
// a frame, and the runtime and every API layer (ReShade, OpenXR Toolkit) handle each one in xrEndFrame: ~0.7 ms of the
// Present thread a frame in FH6 with ReShade (GrayHorizon's HUD on / off drive, 2026-12-05). The panels then go through ReShade
// with the picture, and the compositor reprojects them with it.
// A panel the trim cuts off (a user's 33% / 34% trims, FH4 and FH5 2026-12-14: "the HUD was lost"): drawn into the eye
// picture, a panel past the trimmed edge is not drawn at all, though the lens shows that part of the view (black). The
// first time one is, the HUD goes back to quad layers, until the trims change.
volatile bool g_panelsTrimCut;
float g_panelsTrimCutAt[2];
bool PanelsTrimCut()
{
    if (g_panelsTrimCut && (g_panelsTrimCutAt[0] != g_trimTop || g_panelsTrimCutAt[1] != g_trimBot)) {
        g_panelsTrimCut = false;
        Log("xr: HUD panels: the trims changed - drawn into the eye pictures again (hud_panels_in_eye)");
    }
    return g_panelsTrimCut;
}
bool PanelsInEyeOn() { return (g_panelsInEye || !g_panelSwap[0].h) && g_fx.ok && g_fx.psoEye && g_fx.psoHud && g_fx.eyeRtvHeap && g_panelMode != 3 && !PanelsTrimCut(); }
XrVector3f QRotate(const XrQuaternionf& q, const XrVector3f& v)
{
    XrVector3f t{2.f * (q.y * v.z - q.z * v.y), 2.f * (q.z * v.x - q.x * v.z), 2.f * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + (q.y * t.z - q.z * t.y), v.y + q.w * t.y + (q.z * t.x - q.x * t.z), v.z + q.w * t.z + (q.x * t.y - q.y * t.x)};
}
// Eye e's swapchain image idx (state RENDER_TARGET), shown at eyePose with the FOV tangents tanL..tanD (all positive).
void PanelsIntoEye(int e, uint32_t idx, const XrPosef& eyePose, float tanL, float tanR, float tanU, float tanD)
{
    if (!PanelsInEyeOn() || tanL + tanR <= 0.f || tanU + tanD <= 0.f) return;
    AcquireSRWLockShared(&g_lock);
    float yaw = g_refYaw;
    XrVector3f c = g_refPos;
    ReleaseSRWLockShared(&g_lock);
    const XrQuaternionf qi{-eyePose.orientation.x, -eyePose.orientation.y, -eyePose.orientation.z, eyePose.orientation.w};
    bool set = false;
    for (int i = 0; i < kPanels; i++) {
        if (!PanelOn(i) || !g_panelCut[i] || !g_panelW[i] || !g_panelH[i]) continue;
        XrPosef qp;
        XrExtent2Df sz;
        PanelQuadPose(i, yaw, c, qp, sz);
        float k[28];
        PanelConsts(i, g_panelW[i], g_panelH[i], g_panelCutLayer[i], k);
        int behind = 0;
        for (int n = 0; n < 4; n++) {   // top-left, top-right, bottom-left, bottom-right (uv 0,0 .. 1,1)
            XrVector3f l{(n & 1 ? 0.5f : -0.5f) * sz.width, (n & 2 ? -0.5f : 0.5f) * sz.height, 0.f};
            XrVector3f wv = QRotate(qp.orientation, l);
            XrVector3f d{qp.position.x + wv.x - eyePose.position.x, qp.position.y + wv.y - eyePose.position.y,
                         qp.position.z + wv.z - eyePose.position.z};
            XrVector3f v = QRotate(qi, d);   // in the eye's view: -Z ahead
            float wc = -v.z;
            if (wc <= 0.001f) behind++;
            k[12 + 4 * n + 0] = (2.f * v.x + (tanL - tanR) * wc) / (tanL + tanR);
            k[12 + 4 * n + 1] = (2.f * v.y + (tanD - tanU) * wc) / (tanU + tanD);
            k[12 + 4 * n + 2] = 0.f;
            k[12 + 4 * n + 3] = wc;
        }
        if (behind == 4) continue;
        if (!g_panelsTrimCut && g_panelSwap[0].h && g_trimTop + g_trimBot > 0.f && g_trimTop + g_trimBot < 0.95f) {
            // past the trimmed picture's top / bottom, but inside the untrimmed one (what the lens shows): cut by the trim.
            // Seen from the straight-ahead head (the recentred place, the reference yaw), not this frame's eye: the panels
            // stay put while the head turns - looking down put the top cards past a 27% trim and the HUD went to quad
            // layers for the rest of the session (GrayHorizon's FH6 stunt parties, 2026-12-16)
            const XrQuaternionf qr{0.f, -sinf(0.5f * yaw), 0.f, cosf(0.5f * yaw)};
            float hf = (tanU + tanD) / (1.f - g_trimTop - g_trimBot), fU = tanU + g_trimTop * hf, fD = tanD + g_trimBot * hf;
            for (int n = 0; n < 4; n++) {
                XrVector3f l{(n & 1 ? 0.5f : -0.5f) * sz.width, (n & 2 ? -0.5f : 0.5f) * sz.height, 0.f};
                XrVector3f wv = QRotate(qp.orientation, l);
                XrVector3f v = QRotate(qr, XrVector3f{qp.position.x + wv.x - c.x, qp.position.y + wv.y - c.y, qp.position.z + wv.z - c.z});
                if (v.z > -0.001f) continue;   // (behind the straight-ahead head)
                float tx = v.x / -v.z, ty = v.y / -v.z;
                bool inX = tx > -tanL && tx < tanR, cut = (ty > tanU && ty < fU) || (ty < -tanD && ty > -fD);
                if (inX && cut) {
                    g_panelsTrimCutAt[0] = g_trimTop, g_panelsTrimCutAt[1] = g_trimBot;
                    g_panelsTrimCut = true;
                    Log("xr: HUD panels: panel %d is past the trimmed picture (trims %.0f%% / %.0f%%) - shown as quad layers instead",
                        i, g_trimTop * 100.f, g_trimBot * 100.f);
                    break;
                }
            }
        }
        if (!set) {
            set = true;
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_fx.eyeRtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += SIZE_T(g_fx.eyeRtvBase[e] + idx) * g_fx.rtvInc;
            g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            D3D12_VIEWPORT vp{0, 0, float(g_ow), float(g_oh), 0, 1};
            D3D12_RECT sc{0, 0, LONG(g_ow), LONG(g_oh)};
            g_list->RSSetViewports(1, &vp);
            g_list->RSSetScissorRects(1, &sc);
            g_list->SetGraphicsRootSignature(g_fx.rsEye);
            g_list->SetPipelineState(g_fx.psoEye);
            ID3D12DescriptorHeap* heaps[] = {g_fx.srvHeap};
            g_list->SetDescriptorHeaps(1, heaps);
            g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        }
        Barrier(g_fx.staging[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g_list->SetGraphicsRoot32BitConstants(0, 28, k, 0);
        D3D12_GPU_DESCRIPTOR_HANDLE g = g_fx.srvHeap->GetGPUDescriptorHandleForHeapStart();
        g.ptr += UINT64(i) * g_fx.srvInc;
        g_list->SetGraphicsRootDescriptorTable(1, g);
        g_list->DrawInstanced(4, 1, 0, 0);
        Barrier(g_fx.staging[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    }
}

#include "ghshot.inc"   // the screenshot hotkey
#include "ghwarp.inc"   // afr_warp

// --- headset notifications ------------------------------------------------------------------
// One line of text (hotkey results, VR start) on a quad in VIEW space, i.e. fixed to the head,
// a little below the centre of view. GDI draws it into a CPU bitmap when the text changes;
// that goes into an upload buffer (one per text version, so a copy still in flight keeps its
// own) and is copied into the quad's swapchain image every frame it shows.
constexpr UINT kToastW = 1024, kToastH = 512, kToastPitch = kToastW * 4;   // pitch is 256-aligned
SRWLOCK g_toastLock = SRWLOCK_INIT;
char g_toastText[700];
LONG g_toastVer;
ULONGLONG g_toastT, g_toastMs;
Swap g_toastSwap;
DXGI_FORMAT g_toastFmt;
XrSpace g_viewSpace = XR_NULL_HANDLE;
ID3D12Resource* g_toastUp[kFrames];
// xr_extra_layer (EndXrFrame): its own tiny swapchain, cleared to transparent once - the toast's held the last
// notification, and SteamVR showed it while the menu was open (GrayHorizon 2026-12-16; from FH3)
Swap g_keepSwap;
ID3D12Resource* g_keepUp;
bool g_keepReady, g_keepInFrame;
bool g_toastInFrame;       // recorded into the current frame's copy: add the layer

bool ToastInit()
{
    // 8-bit RGBA / BGRA; the text is grey on black, so the channel order doesn't matter
    uint32_t n = 0;
    p_xrEnumerateSwapchainFormats(g_sess, 0, &n, nullptr);
    std::vector<int64_t> fmts(n);
    p_xrEnumerateSwapchainFormats(g_sess, n, &n, fmts.data());
    for (DXGI_FORMAT want : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM,
                             DXGI_FORMAT_B8G8R8A8_UNORM}) {
        for (int64_t f : fmts)
            if (f == want) g_toastFmt = want;
        if (g_toastFmt) break;
    }
    if (!g_toastFmt || !MakeSwap(g_toastSwap, kToastW, kToastH, g_toastFmt)) return false;
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    rs.poseInReferenceSpace.orientation.w = 1.f;
    if (!Check(p_xrCreateReferenceSpace(g_sess, &rs, &g_viewSpace), "view space")) return false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(kToastPitch) * kToastH;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (auto& u : g_toastUp)
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&u))))
            return false;
    g_keepReady = false;
    if (MakeSwap(g_keepSwap, 16, 16, g_toastFmt) && !g_keepUp) {
        D3D12_RESOURCE_DESC kd = bd;
        kd.Width = 256 * 16;
        if (SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &kd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&g_keepUp)))) {
            void* m = nullptr;
            D3D12_RANGE none{0, 0};
            if (SUCCEEDED(g_keepUp->Map(0, &none, &m))) memset(m, 0, 256 * 16), g_keepUp->Unmap(0, nullptr);
        }
    }
    Log("xr: headset notifications ready (format %d)", (int)g_toastFmt);
    return true;
}

// White text on a rounded dark box, premultiplied alpha, into dst (kToastPitch rows).
bool ToastDraw(const char* text, uint8_t* dst)
{
    static HDC dc;
    static uint32_t* bits;
    if (!dc) {
        dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(kToastW), -LONG(kToastH), 1, 32, BI_RGB};
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (!dc || !bmp) {
            dc = nullptr;
            return false;
        }
        SelectObject(dc, bmp);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
    }
    memset(bits, 0, kToastW * kToastH * 4);
    wchar_t w[700];
    MultiByteToWideChar(CP_UTF8, 0, text, -1, w, 700);
    RECT r{0, 0, LONG(kToastW), LONG(kToastH)}, m;
    // two lines (the performance summary): smaller fonts, both lines centred
    bool multi = wcschr(w, L'\n') != nullptr;
    const UINT fl = multi ? DT_NOPREFIX : DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS;
    // largest font (64 px down to 36; two lines: down to 28) whose text fits inside the box
    static HFONT fonts[10];
    for (int i = multi ? 4 : 0; i < (multi ? 10 : 8); i++) {
        if (!fonts[i])
            fonts[i] = CreateFontW(-(64 - 4 * i), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, GhLangFontFace(L"Segoe UI"));
        SelectObject(dc, fonts[i]);
        m = r;
        DrawTextW(dc, w, -1, &m, fl | DT_CALCRECT);
        if (m.right - m.left <= LONG(kToastW) - 64 && (!multi || m.bottom - m.top <= LONG(kToastH) - 24)) break;
    }
    if (multi) {
        LONG th = (std::min)(m.bottom - m.top, LONG(kToastH));
        RECT rr{0, (LONG(kToastH) - th) / 2, LONG(kToastW), LONG(kToastH)};
        DrawTextW(dc, w, -1, &rr, fl | DT_CENTER);
    } else
        DrawTextW(dc, w, -1, &r, fl | DT_CENTER | DT_VCENTER);
    GdiFlush();
    int tw = (std::min)(int(m.right - m.left), int(kToastW) - 48);
    int x0 = (int(kToastW) - tw) / 2 - 24, x1 = (int(kToastW) + tw) / 2 + 24;
    int th = (std::min)(int(m.bottom - m.top), int(kToastH) - 44);
    int y0 = (int(kToastH) - th) / 2 - 22, y1 = (int(kToastH) + th) / 2 + 22;
    const int R = 24;
    for (int y = 0; y < int(kToastH); y++) {
        uint32_t* row = (uint32_t*)(dst + size_t(y) * kToastPitch);
        for (int x = 0; x < int(kToastW); x++) {
            uint32_t c = (bits[y * kToastW + x] >> 8) & 0xFF;   // coverage (grey text on black)
            int dx = (std::max)({x0 + R - x, 0, x - (x1 - 1 - R)}), dy = (std::max)({y0 + R - y, 0, y - (y1 - 1 - R)});
            bool box = x >= x0 && x < x1 && y >= y0 && y < y1 && dx * dx + dy * dy <= R * R;
            uint32_t a = box ? c + 170 * (255 - c) / 255 : c;
            row[x] = c | c << 8 | c << 16 | a << 24;
        }
    }
    return true;
}

// --- the menu: a panel like the notifications, taller, above them -------------------------------
constexpr UINT kMenuW = 1344, kMenuH = 896, kMenuPitch = kMenuW * 4;   // pitch is 256-aligned (2026-12-11: 1344 wide for the sidebar)
SRWLOCK g_menuLock = SRWLOCK_INIT;
char g_menuText[4096];   // (4096 since the welcome pages, 2026-12-04)
LONG g_menuVer;
Swap g_menuSwap;
ID3D12Resource* g_menuUp[kFrames];
bool g_menuInFrame;

bool MenuInit()
{
    if (!g_toastFmt || !MakeSwap(g_menuSwap, kMenuW, kMenuH, g_toastFmt)) return false;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(kMenuPitch) * kMenuH;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    for (auto& u : g_menuUp)
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&u))))
            return false;
    return true;
}

// The menu (see XrMenuSet) in the Settings' look (ghmenudraw.inc, 2026-12-11), premultiplied alpha, into dst
// (kMenuPitch rows). In colour now, so the swapchain's channel order counts.
#include "ghmenudraw.inc"
bool g_menuRgba;   // the menu's channel order (MenuShotSave)
namespace photo { bool BlitPanel(uint8_t* dst); }   // (ghphoto.inc, below)
bool MenuDraw(const char* text, uint8_t* dst)
{
    if (text[0] == '\x02') return photo::BlitPanel(dst);   // "\x02photos": the 3D photo browser's panel, drawn by its own thread
    bool rgba = g_menuRgba = g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (strstr(text, "\n=")) return GhMenuDraw(text, dst, int(kMenuPitch), int(kMenuW), int(kMenuH), rgba);   // the sidebar
    // a page of words (the welcome, the summary): the single panel, 1024 wide in the middle as before
    const UINT kOne = 1024, x0 = (kMenuW - kOne) / 2;
    memset(dst, 0, size_t(kMenuPitch) * kMenuH);
    return GhMenuDraw(text, dst + x0 * 4, int(kMenuPitch), int(kOne), int(kMenuH), rgba);
}

// The screenshot hotkey while the menu is up also saves the menu on its own, as a PNG with a transparent background
// (from FH3, 2026-12-11; the eye screenshot leaves it out: it is a layer of its own in the headset). Drawn on the render thread (MenuDraw's
// DC is that thread's), written by a thread of its own.
volatile LONG g_menuShotReq;
DWORD WINAPI MenuShotSave(LPVOID arg)
{
    auto* px = static_cast<std::vector<uint8_t>*>(arg);
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (size_t i = 0; i + 3 < px->size(); i += 4) {   // RGBA / BGRA premultiplied -> BGRA straight (what PNG takes everywhere)
        uint8_t* p = px->data() + i;
        uint32_t a = p[3], r = p[g_menuRgba ? 0 : 2], g = p[1], b = p[g_menuRgba ? 2 : 0];
        if (a) r = r * 255 / a, g = g * 255 / a, b = b * 255 / a;
        p[0] = uint8_t(b > 255 ? 255 : b), p[1] = uint8_t(g > 255 ? 255 : g), p[2] = uint8_t(r > 255 ? 255 : r);
    }
    // only the rows the panel covers (it does not fill the layer's height)
    UINT top = 0, bottom = kMenuH;
    auto rowEmpty = [&](UINT y) {
        for (UINT x = 0; x < kMenuW; x++)
            if ((*px)[size_t(y) * kMenuPitch + x * 4 + 3]) return false;
        return true;
    };
    while (top < bottom && rowEmpty(top)) top++;
    while (bottom > top && rowEmpty(bottom - 1)) bottom--;
    if (bottom <= top) top = 0, bottom = kMenuH;
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    shot::PicturesDir(dir);
    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf_s(path, L"%s\\%s menu %04u-%02u-%02u %02u-%02u-%02u.png", dir, GH_GAME, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    bool ok = false;
    IWICImagingFactory* f = nullptr;
    IWICStream* s = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path, GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && SUCCEEDED(enc->Initialize(s, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, nullptr)) && SUCCEEDED(fr->Initialize(nullptr))) {
        WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
        ok = SUCCEEDED(fr->SetSize(kMenuW, bottom - top)) && SUCCEEDED(fr->SetPixelFormat(&pf)) && IsEqualGUID(pf, GUID_WICPixelFormat32bppBGRA) &&
             SUCCEEDED(fr->WritePixels(bottom - top, kMenuPitch, UINT(size_t(bottom - top) * kMenuPitch), px->data() + size_t(top) * kMenuPitch)) &&
             SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (s) s->Release();
    if (f) f->Release();
    Log("screenshot: the menu %s %ls", ok ? "saved to" : "could NOT be saved to", path);
    delete px;
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

// Inside CopyBackBuffer (g_list open): the menu into its swapchain, redrawn only when its text changed.
void MenuRecord()
{
    g_menuInFrame = false;
    if (InterlockedExchange(&g_menuShotReq, 0) && g_menuSwap.h) {
        char shotText[4096];
        AcquireSRWLockShared(&g_menuLock);
        strcpy_s(shotText, g_menuText);
        ReleaseSRWLockShared(&g_menuLock);
        if (shotText[0]) {
            auto* px = new std::vector<uint8_t>(size_t(kMenuPitch) * kMenuH);
            if (MenuDraw(shotText, px->data())) CloseHandle(CreateThread(nullptr, 0, MenuShotSave, px, 0, nullptr));
            else delete px;
        }
    }
    if (!g_menuSwap.h) return;
    static LONG drawn;
    static int slot;
    char text[4096];
    AcquireSRWLockShared(&g_menuLock);
    LONG ver = g_menuVer;
    strcpy_s(text, g_menuText);
    ReleaseSRWLockShared(&g_menuLock);
    if (!text[0]) return;
    if (drawn != ver) {
        int next = (slot + 1) % kFrames;
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(g_menuUp[next]->Map(0, &none, &p))) return;
        bool ok = MenuDraw(text, (uint8_t*)p);
        g_menuUp[next]->Unmap(0, nullptr);
        if (!ok) return;
        slot = next;
        drawn = ver;
    }
    uint32_t idx;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(p_xrAcquireSwapchainImage(g_menuSwap.h, nullptr, &idx), "acquire menu")) return;
    if (!Check(p_xrWaitSwapchainImage(g_menuSwap.h, &wi), "wait menu")) return;
    ID3D12Resource* img = g_menuSwap.images[idx].texture;
    D3D12_TEXTURE_COPY_LOCATION dst{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src{g_menuUp[slot], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = {0, {img->GetDesc().Format, kMenuW, kMenuH, 1, kMenuPitch}};
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_menuInFrame = true;
}

void MenuRelease()
{
    if (!g_menuInFrame) return;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_menuSwap.h, &ri);
}

// The flat-screen image can be bigger than what goes in its corner (a live resize to a smaller size - learning mode -
// keeps the bigger image), and the rest still holds an older picture. The headset samples a little past the rect's right
// and bottom edges (its lens colour correction samples red and blue apart), so that old picture showed as a thin red or
// blue line along them (FH6 3D menu screen, GrayHorizon 2026-12-17). A transparent strip past the rect clears it (img in
// COPY_DEST; nothing when the rect fills the image).
ID3D12Resource* g_edgeZero;   // a zeroed upload buffer the strips are copied from
void FlatEdgeWipe(ID3D12Resource* img, UINT w, UINT h)
{
    D3D12_RESOURCE_DESC d = img->GetDesc();
    UINT W = UINT(d.Width), H = d.Height;
    if (w >= W && h >= H) return;
    const UINT kEdge = 16;
    const UINT64 kSize = 8ull << 20;
    if (!g_edgeZero) {
        static bool failed;
        if (failed) return;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = kSize;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                  IID_PPV_ARGS(&g_edgeZero))) ||
            FAILED(g_edgeZero->Map(0, &none, &p))) {
            if (g_edgeZero) g_edgeZero->Release(), g_edgeZero = nullptr;
            failed = true;
            Log("xr: no buffer for the flat-screen image's edge strip");
            return;
        }
        memset(p, 0, size_t(kSize));
        g_edgeZero->Unmap(0, nullptr);
    }
    UINT bpp = d.Format >= DXGI_FORMAT_R32G32B32A32_TYPELESS && d.Format <= DXGI_FORMAT_R32G32B32A32_SINT ? 16
             : d.Format >= DXGI_FORMAT_R16G16B16A16_TYPELESS && d.Format <= DXGI_FORMAT_R16G16B16A16_SINT ? 8 : 4;
    auto strip = [&](UINT x, UINT y, UINT sw, UINT sh) {
        if (!sw || !sh) return;
        UINT pitch = (sw * bpp + 255) & ~255u;
        if (UINT64(pitch) * sh > kSize) return;
        D3D12_TEXTURE_COPY_LOCATION dst{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{g_edgeZero, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint = {0, {d.Format, sw, sh, 1, pitch}};
        g_list->CopyTextureRegion(&dst, x, y, 0, &src, nullptr);
    };
    UINT x1 = (std::min)(w + kEdge, W), y1 = (std::min)(h + kEdge, H);
    if (w < W) strip(w, 0, x1 - w, y1);   // right (and the corner)
    if (h < H) strip(0, h, (std::min)(w, W), y1 - h);   // bottom
}

// 3D menu screen (menu_view, 2026-12-08). Laid over each eye picture the menu was drawn in that eye's own (canted) image
// plane, so each eye saw it turned a few degrees its own way (GrayHorizon: "like they are on a vertical post in the center").
// Now the HUD layer - the menu - goes to the headset as a screen of its own (the flat swapchain), where the flat screen
// would be, and the runtime shows it right to both eyes; the 3D world goes on behind it.
volatile bool g_hudQuadWant;
bool g_hudQuadForce;   // FrozenHudRecord: the 3D menu screen whatever camhook last said
volatile float g_hudQuadScale = 1.f;
bool g_hudQuadInFrame;
UINT g_hudQuadW, g_hudQuadH;
uint32_t g_hudQuadIdx;   // the 3D menu screen's image this frame
void HudQuadRecord()
{
    g_hudQuadInFrame = false;
    if ((!g_hudQuadWant && !g_hudQuadForce) || !g_swap[2].h) return;
    unsigned hw = 0, hh = 0;
    ID3D12Resource* hud = DxHudLayer(&hw, &hh);
    if (!hud || !hw || !hh || hw > g_flatCapW || hh > g_flatCapH) {
        static int n;
        if (hud && n++ < 5) Log("xr: 3D menu screen: the HUD layer %ux%u does not fit the flat swapchain %ux%u", hw, hh, g_flatCapW, g_flatCapH);
        return;
    }
    uint32_t idx;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(p_xrAcquireSwapchainImage(g_swap[2].h, nullptr, &idx), "acquire menu screen")) return;
    if (!Check(p_xrWaitSwapchainImage(g_swap[2].h, &wi), "wait menu screen")) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_swap[2].h, &ri);
        return;
    }
    g_hudQuadIdx = idx;
    ID3D12Resource* img = g_swap[2].images[idx].texture;
    D3D12_TEXTURE_COPY_LOCATION dst{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, src{hud, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = src.SubresourceIndex = 0;
    D3D12_BOX box{0, 0, 0, UINT(hw), UINT(hh), 1};
    Barrier(hud, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    FlatEdgeWipe(img, hw, hh);   // (an older picture past the rect showed as a red or blue edge)
    Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Barrier(hud, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_hudQuadW = hw, g_hudQuadH = hh;
    g_hudQuadInFrame = true;
    static bool said;
    if (!said) said = true, Log("xr: 3D menu screen: the HUD layer %ux%u as its own screen (menu_view; menu_scale %.2f)", hw, hh, g_hudQuadScale);
}
void HudQuadRelease()
{
    if (!g_hudQuadInFrame) return;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_swap[2].h, &ri);
}
// where the flat screen is: in front of the recentered head, facing it, the flat screen's size x menu_scale
bool HudQuadLayer(XrCompositionLayerQuad* q, float yaw, XrVector3f c)
{
    if (!g_hudQuadInFrame) return false;
    *q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // premultiplied (as BlendHud: ONE, INV_SRC_ALPHA)
    q->space = g_space;
    q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = g_swap[2].h;
    q->subImage.imageRect.extent = {int32_t(g_hudQuadW), int32_t(g_hudQuadH)};
    float width = 3.0f * powf(1.1f, float(XrFlatZoom() + XrMenuZoom() - 5)) * g_hudQuadScale;   // (VR menu > Video > Menu size: its 0 is 59 %)
    q->pose.orientation = {0.f, sinf(yaw * 0.5f), 0.f, cosf(yaw * 0.5f)};
    q->pose.position = {c.x - 2.5f * sinf(yaw), c.y, c.z - 2.5f * cosf(yaw)};
    q->size = {width, width * float(g_hudQuadH) / float(g_hudQuadW)};
    return true;
}

// The menu quad: 0.55 m wide (0.42 m before the sidebar: the same size of words), 1 m ahead, in the lower third of the view (its centre 0.30 m below the eyes, ~17 deg,
// so the windshield stays in sight), tilted up to face the eyes.
bool MenuLayer(XrCompositionLayerQuad* q)
{
    if (!g_menuInFrame) return false;
    *q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // premultiplied
    q->space = g_viewSpace;
    q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = g_menuSwap.h;
    q->subImage.imageRect.extent = {int32_t(kMenuW), int32_t(kMenuH)};
    const float y = -0.30f, z = -1.f, tilt = atanf(-y / -z);   // turned about x so its face points back at the eyes
    q->pose.orientation = {sinf(-tilt * 0.5f), 0.f, 0.f, cosf(tilt * 0.5f)};
    q->pose.position = {0.f, y, z};
    q->size = {0.42f * kMenuW / 1024.f, 0.42f * kMenuH / 1024.f};
    return true;
}

#include "ghsmooth.inc"   // the NVIDIA Smooth Motion warning (2026-12-29)
#include "ghphoto.inc"   // the 3D photo viewer (2026-12-11)
#include "ghrsui.inc"   // ReShade's menu in the headset (2026-12-21)

// Inside CopyBackBuffer (g_list open): copy the current notification into its swapchain.
bool g_keepLayer;   // xr_extra_layer (see EndXrFrame)
void ToastRecord()
{
    g_keepInFrame = false;
    if (g_keepLayer && !g_keepReady && g_keepSwap.h && g_keepUp) {   // (once: one image cleared and released)
        uint32_t ki;
        XrSwapchainImageWaitInfo kw{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        kw.timeout = XR_INFINITE_DURATION;
        if (Check(p_xrAcquireSwapchainImage(g_keepSwap.h, nullptr, &ki), "acquire extra layer") &&
            Check(p_xrWaitSwapchainImage(g_keepSwap.h, &kw), "wait extra layer")) {
            ID3D12Resource* img = g_keepSwap.images[ki].texture;
            D3D12_TEXTURE_COPY_LOCATION dst{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION src{g_keepUp, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            src.PlacedFootprint = {0, {img->GetDesc().Format, 16, 16, 1, 256}};
            Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
            g_keepInFrame = true;
        }
    }
    g_toastInFrame = false;
    if (!g_toastSwap.h || !g_osd) return;
    // a new text's time starts when it first reaches the headset (VR start can take seconds)
    static LONG drawn;
    static int slot;
    char text[700];
    AcquireSRWLockShared(&g_toastLock);
    LONG ver = g_toastVer;
    bool on = ver && (ver != drawn || GetTickCount64() - g_toastT < g_toastMs);
    strcpy_s(text, g_toastText);
    ReleaseSRWLockShared(&g_toastLock);
    if (!on) return;
    if (drawn != ver) {
        int next = (slot + 1) % kFrames;
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(g_toastUp[next]->Map(0, &none, &p))) return;
        bool ok = ToastDraw(text, (uint8_t*)p);
        g_toastUp[next]->Unmap(0, nullptr);
        if (!ok) return;
        slot = next;
        drawn = ver;
        AcquireSRWLockExclusive(&g_toastLock);
        if (g_toastVer == ver) g_toastT = GetTickCount64();
        ReleaseSRWLockExclusive(&g_toastLock);
    }
    uint32_t idx;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(p_xrAcquireSwapchainImage(g_toastSwap.h, nullptr, &idx), "acquire toast")) return;
    if (!Check(p_xrWaitSwapchainImage(g_toastSwap.h, &wi), "wait toast")) return;
    ID3D12Resource* img = g_toastSwap.images[idx].texture;
    D3D12_TEXTURE_COPY_LOCATION dst{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src{g_toastUp[slot], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = {0, {img->GetDesc().Format, kToastW, kToastH, 1, kToastPitch}};   // may be TYPELESS
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_toastInFrame = true;
}

void ToastRelease()
{
    if (g_keepInFrame) {
        XrSwapchainImageReleaseInfo kr{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        g_keepReady = XR_SUCCEEDED(p_xrReleaseSwapchainImage(g_keepSwap.h, &kr));
        g_keepInFrame = false;
    }
    if (!g_toastInFrame) return;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    p_xrReleaseSwapchainImage(g_toastSwap.h, &ri);
}

// The notification quad: 0.56 m wide, 1 m ahead of the eyes, 0.16 m below their centre (~9 deg).
bool ToastLayer(XrCompositionLayerQuad* q)
{
    if (!g_toastInFrame) return false;
    *q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // premultiplied
    q->space = g_viewSpace;
    q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = g_toastSwap.h;
    q->subImage.imageRect.extent = {int32_t(kToastW), int32_t(kToastH)};
    q->pose.orientation.w = 1.f;
    // with the menu open (MenuLayer, 0.30 m down), just above its top edge: frame rate, "Screenshot", "HUD saved" ...
    // stay readable next to it. The text's box is far smaller than the quad, so the quads may overlap.
    q->pose.position = {0.f, g_menuInFrame ? -0.095f : -0.16f, -1.f};
    q->size = {0.56f, 0.56f * kToastH / kToastW};
    return true;
}

// --- startup summary --------------------------------------------------------------------------
// One block in gh6vr.log at VR start with what a bug report needs: GPU and driver, headset and
// runtime, API layers, sizes, game / Windows version and every [settings] value.
void LogSummary(bool sameGpu)
{
    Log("==== summary: FH6 VR %s%s ====", FH4VR_VERSION, g_safeMode ? "  (SAFE MODE)" : "");
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    char gameVer[32] = "?";
    DWORD vh = 0, vs = GetFileVersionInfoSizeW(exe, &vh);
    if (vs) {
        std::vector<BYTE> vb(vs);
        VS_FIXEDFILEINFO* fi = nullptr;
        UINT fl = 0;
        if (GetFileVersionInfoW(exe, 0, vs, vb.data()) && VerQueryValueW(vb.data(), L"\\", (void**)&fi, &fl) && fi)
            sprintf_s(gameVer, "%u.%u.%u.%u", HIWORD(fi->dwFileVersionMS), LOWORD(fi->dwFileVersionMS),
                      HIWORD(fi->dwFileVersionLS), LOWORD(fi->dwFileVersionLS));
    }
    RTL_OSVERSIONINFOW ov{sizeof(ov)};
    using RtlGetVersionFn = LONG(WINAPI*)(RTL_OSVERSIONINFOW*);
    if (auto f = (RtlGetVersionFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion")) f(&ov);
    Log(" Game:      FH6 %s   Windows build %lu", gameVer, ov.dwBuildNumber);

    IDXGIFactory4* fac = nullptr;
    DXGI_ADAPTER_DESC1 gd{};
    LARGE_INTEGER umd{};
    std::string all;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) {
        IDXGIAdapter1* a = nullptr;
        if (SUCCEEDED(fac->EnumAdapterByLuid(g_dev->GetAdapterLuid(), IID_PPV_ARGS(&a)))) {
            a->GetDesc1(&gd);
            a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
            a->Release();
        }
        std::vector<LUID> seen;
        for (UINT i = 0; fac->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            a->Release();
            if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            bool dup = false;
            for (const LUID& l : seen) dup |= l.LowPart == d.AdapterLuid.LowPart && l.HighPart == d.AdapterLuid.HighPart;
            if (dup) continue;
            seen.push_back(d.AdapterLuid);
            char n8[128];
            WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, n8, sizeof(n8), nullptr, nullptr);
            if (!all.empty()) all += " | ";
            all += n8;
        }
        fac->Release();
    }
    char drv[48];
    sprintf_s(drv, "%u.%u.%u.%u", HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
    if (gd.VendorId == 0x10DE)   // NVIDIA: 32.0.15.8157 -> 581.57
        sprintf_s(drv + strlen(drv), sizeof(drv) - strlen(drv), " (%u.%02u)",
                  ((HIWORD(umd.LowPart) % 10) * 10000 + LOWORD(umd.LowPart)) / 100, LOWORD(umd.LowPart) % 100);
    Log(" GPU:       %ls, %llu MB, driver %s%s", gd.Description, (unsigned long long)(gd.DedicatedVideoMemory >> 20), drv,
        sameGpu ? "" : "   << NOT the GPU the headset runtime wants (laptop: set FH6 to the discrete GPU)");
    Log(" All GPUs:  %s", all.c_str());

    XrSystemProperties sp{XR_TYPE_SYSTEM_PROPERTIES};
    p_xrGetSystemProperties(g_inst, g_sys, &sp);
    XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    uint32_t nv = 0;
    p_xrEnumerateViewConfigurationViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &nv, vcv);
    if (int fm = XrFovMutable(); fm >= 0)
        Log("xr: runtime says the app %s choose its own field of view (fovMutable %d)", fm ? "MAY" : "may NOT", fm);
    else
        Log("xr: view configuration properties not available");
    Log(" Headset:   %s (vendor 0x%x), recommended %ux%u per eye (max %ux%u)", sp.systemName, sp.vendorId,
        vcv[0].recommendedImageRectWidth, vcv[0].recommendedImageRectHeight, vcv[0].maxImageRectWidth,
        vcv[0].maxImageRectHeight);
    Log(" Runtime:   %s %s", g_runtimeName, g_runtimeVer);
    Log(" API layers: %s", g_layerList.c_str());
    Log(" Render:    game %ux%u, headset images %ux%u, format %d", g_w, g_h, g_ow, g_oh, (int)g_fmt);
    wchar_t ini[MAX_PATH];
    std::vector<wchar_t> secBuf(4096);   // (not on the stack: runs on the game's Present thread)
    const wchar_t* sec = secBuf.data();
    XrSettingsPath(ini);
    DWORD n = GetPrivateProfileSectionW(L"settings", secBuf.data(), 4096, ini);
    std::string line;
    for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
        char kv[128];
        WideCharToMultiByte(CP_UTF8, 0, p, -1, kv, sizeof(kv), nullptr, nullptr);
        if (line.size() + strlen(kv) > 100) {
            Log(" Settings:  %s", line.c_str());
            line.clear();
        }
        if (!line.empty()) line += "  ";
        line += kv;
    }
    if (!line.empty()) Log(" Settings:  %s", line.c_str());
    Log("==== end of summary (headset FOV and IPD follow once tracking starts) ====");
}

// Copy the current back buffer into the next image of swapchain `s`.
// frame timing buckets (FtMark, below); dxhook passes FT_PRE / FT_XR as 1 / 7
enum { FT_GAME, FT_PRE, FT_CAP, FT_WAIT, FT_BEGIN, FT_IMAGE, FT_FENCE, FT_XR, FT_END, FT_PRESENT, FT_N };
void FtMark(int b);

bool CopyBackBuffer(IDXGISwapChain3* sc, Swap& s, const EyeRender* panelEye = nullptr, const EyeRender* eyeFrame = nullptr,
                    bool toast = false)
{
    uint32_t idx;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (&s == &g_swap[0]) WarpRelease();   // a kept left image whose pair never got its right eye
    FtMark(FT_XR);
    if (!Check(p_xrAcquireSwapchainImage(s.h, nullptr, &idx), "acquire")) return false;
    bool imgOk = Check(p_xrWaitSwapchainImage(s.h, &wi), "wait image");
    FtMark(FT_IMAGE);
    if (!imgOk) return false;
    s.last = int(idx);

    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 1000);
    }
    FtMark(FT_FENCE);
    if (g_hudDumpReq == 2 && g_hudDumpBuf && g_fence->GetCompletedValue() >= g_hudDumpFence) HudDumpWrite();
    if (g_eyeDumpReq == 2 && g_fence->GetCompletedValue() >= g_eyeDumpFence) EyeDumpWrite();
    shot::Poll();
    ID3D12Resource* bb = nullptr;
    sc->GetBuffer(sc->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&bb));
    ID3D12Resource* img = s.images[idx].texture;
    {   // GitHub #27: the device checks run for a while from the first eye frame of each 3D spell; images described once
        static ULONGLONG lastEyeMs;   // an eye frame after 2 s without one = a new 3D spell
        bool eyeNow = eyeFrame && (&s == &g_swap[0] || &s == &g_swap[1]);
        if (eyeNow) {
            ULONGLONG now = GetTickCount64();
            if (now - lastEyeMs > 2000) GhDevCheckArm();
            lastEyeMs = now;
            GhDescOnce("game back buffer", bb);
            GhDescOnce(&s == &g_swap[0] ? "headset image, left eye" : "headset image, right eye", img);
        }
    }
    g_alloc[slot]->Reset();
    g_list->Reset(g_alloc[slot], nullptr);
    Barrier(bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE);
    // HUD panels: cut the map / speedo out of this eye's image. The UI was shifted per eye
    // (x_ndc -> a*x_ndc + b), so map the source rectangle the same way.
    bool panelUsed[kPanels] = {};
    uint32_t panelIdx[kPanels] = {};
    if (panelEye) {
        // hud_layer: FH6's UI went into our headset-size layer, not into the game frame - cut the
        // panels from that (full resolution, and only the HUD: no scene behind it)
        unsigned hudW = 0, hudH = 0;
        ID3D12Resource* hud = DxHudLayer(&hudW, &hudH);
        // the layer is in use but this frame's HUD is not in it: nothing to cut the panels from
        // (the game frame would give pieces of the scene)
        // (the cinematic view without the HUD layer: a cut would be a piece of the scene, nothing to take a background from)
        bool noHud = !hud && (DxHudLayerLive() || g_sceneNoBacking);
        UINT srcW = hud ? hudW : g_w, srcH = hud ? hudH : g_h;
        if (hud) Barrier(hud, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        float a = 1.f, b = 0.f;
        if (g_perEye && g_hudMode != 0) a = panelEye->hudA, b = panelEye->hudB * g_hudShift;
        b += panelEye->hudDepthB;
        if (hud) a = 1.f, b = 0.f;   // the layer holds the HUD unshifted
        if (hud && g_hudDumpReq == 1 && !g_hudDumpBuf) {
            D3D12_RESOURCE_DESC hd = hud->GetDesc();
            UINT64 total = 0;
            g_dev->GetCopyableFootprints(&hd, 0, 1, 0, &g_hudDumpFp, nullptr, nullptr, &total);
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = total;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                         IID_PPV_ARGS(&g_hudDumpBuf)))) {
                D3D12_TEXTURE_COPY_LOCATION dd{g_hudDumpBuf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                dd.PlacedFootprint = g_hudDumpFp;
                D3D12_TEXTURE_COPY_LOCATION ss{hud, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                ss.SubresourceIndex = 0;
                g_list->CopyTextureRegion(&dd, 0, 0, 0, &ss, nullptr);
                g_hudDumpEye = panelEye->eye, g_hudDumpA = a, g_hudDumpB = b;
                g_hudDumpNew = true;
            } else {
                g_hudDumpBuf = nullptr;
                InterlockedExchange(&g_hudDumpReq, 0);
            }
        }
        bool inEye = PanelsInEyeOn();
        for (int i = 0; i < kPanels; i++) g_panelCut[i] = false;
        for (int i = 0; i < kPanels; i++) {
            if (!PanelOn(i) || noHud) continue;
            const PanelCfg& c = g_panels[i];
            float u0 = a * (2.f * c.x0 - 1.f) + b, u1 = a * (2.f * c.x1 - 1.f) + b;
            LONG l = LONG((u0 + 1.f) * 0.5f * srcW), r = LONG((u1 + 1.f) * 0.5f * srcW);
            LONG t = LONG(c.y0 * srcH), btm = LONG(c.y1 * srcH), strip = btm;
            if (float tv = PanelTailV(i)) btm = LONG((c.y1 + tv * PanelAspect()) * srcH);   // (the positions band)
            {
                static int nLogged;
                if (nLogged < 12) {
                    nLogged++;
                    Log("xr: panel %d eye %d: source %s %ux%u, rect %ld,%ld - %ld,%ld (a %.3f b %.3f)%s", i, panelEye->eye,
                        hud ? "HUD layer" : "game frame", srcW, srcH, l, t, r, btm, a, b,
                        (min(r, LONG(srcW)) - max(l, 0L) < 8 || min(btm, LONG(srcH)) - max(t, 0L) < 8) ? " - outside the picture, skipped"
                        : (l < 0 || t < 0 || r > LONG(srcW) || btm > LONG(srcH)) ? " - trimmed to the picture" : "");
                }
            }
            if (l < 0) l = 0;
            if (t < 0) t = 0;
            if (r > LONG(srcW)) r = LONG(srcW);
            if (btm > LONG(srcH)) btm = LONG(srcH);
            if (r - l < 8 || btm - t < 8) continue;
            if (r - l > LONG(PanelTexW(i))) r = l + PanelTexW(i);
            if (btm - t > LONG(PanelTexH(i))) btm = t + PanelTexH(i);
            g_panelTail[i] = btm > strip && strip - t >= 8 ? UINT(btm - strip) : 0;
            if (inEye) {   // hud_panels_in_eye: the cut alone - drawn into the eye pictures (PanelsIntoEye)
                D3D12_TEXTURE_COPY_LOCATION dst{g_fx.staging[i], D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                D3D12_TEXTURE_COPY_LOCATION src{hud ? hud : bb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
                dst.SubresourceIndex = src.SubresourceIndex = 0;
                D3D12_BOX box{UINT(l), UINT(t), 0, UINT(r), UINT(btm), 1};
                g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                g_panelW[i] = UINT(r - l);
                g_panelH[i] = UINT(btm - t);
                g_panelCut[i] = true, g_panelCutLayer[i] = hud != nullptr;
                continue;
            }
            Swap& ps = g_panelSwap[i];
            if (!ps.h) continue;   // (not made: hud_panels_in_eye at the VR start, and the panel shader unavailable)
            XrSwapchainImageWaitInfo pw{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            pw.timeout = XR_INFINITE_DURATION;
            if (!Check(p_xrAcquireSwapchainImage(ps.h, nullptr, &panelIdx[i]), "acquire panel")) continue;
            if (!Check(p_xrWaitSwapchainImage(ps.h, &pw), "wait panel")) continue;
            ID3D12Resource* pimg = ps.images[panelIdx[i]].texture;
            D3D12_TEXTURE_COPY_LOCATION dst{pimg, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION src{hud ? hud : bb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.SubresourceIndex = src.SubresourceIndex = 0;
            D3D12_BOX box{UINT(l), UINT(t), 0, UINT(r), UINT(btm), 1};
            if (g_fx.ok) {
                dst.pResource = g_fx.staging[i];
                g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                DrawPanel(i, panelIdx[i], UINT(r - l), UINT(btm - t), hud != nullptr);
            } else {
                Barrier(pimg, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
                g_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                Barrier(pimg, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
            g_panelW[i] = UINT(r - l);
            g_panelH[i] = UINT(btm - t);
            panelUsed[i] = true;
        }
        if (hud) Barrier(hud, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    // hud_hide_panels: the panels' capture areas are wiped from the HUD layer (every eye frame,
    // after the panels were cut from it), so it is not in the main view a second time. The eye
    // image is built only now, from the layer as it is left.
    // a menu / announcement in 3D (menu_view, 2026-12-08): the layer holds the menu - nothing wiped (GrayHorizon: it showed only
    // with the HUD shown, and only outside the panels' areas)
    // a screenshot without the HUD (the default; screenshot_hud=1 keeps it): this frame's HUD layer is wiped the same way.
    // A 3D menu's stays - the picture is of the menu then
    const bool shotNoHud = eyeFrame && shot::NoHud();
    if ((g_hudHidden || shotNoHud) && eyeFrame && !g_scenePanelsOff) {   // Hide HUD: the game's HUD out of the view too (the whole HUD layer wiped)
        unsigned hw = 0, hh = 0;
        if (DxHudLayer(&hw, &hh)) {
            D3D12_RECT all{0, 0, LONG(hw), LONG(hh)};
            DxHudLayerErase(g_list, &all, 1);
        }
    }
    if (g_hudHidePanels && eyeFrame && !g_scenePanelsOff) {
        unsigned hw = 0, hh = 0;
        if (DxHudLayer(&hw, &hh)) {
            D3D12_RECT rc[kPanels + 1];
            UINT n = 0;
            // every panel's area, also of panels switched off: an element nobody wants as a
            // panel is not wanted in the main view either (GrayHorizon, 2026-10-03). Panel mode "off"
            // leaves the game's HUD as it is.
            for (int i = 0; i < kPanels && g_panelMode != 3; i++) {
                const PanelCfg& c = g_panels[i];
                LONG l = LONG(c.x0 * hw), r = LONG(c.x1 * hw), t = LONG(c.y0 * hh), btm = LONG(c.y1 * hh);
                if (l < 0) l = 0;
                if (t < 0) t = 0;
                if (r > LONG(hw)) r = LONG(hw);
                if (btm > LONG(hh)) btm = LONG(hh);
                if (r - l < 8 || btm - t < 8) continue;
                rc[n++] = {l, t, r, btm};
                if (float tv = PanelTailV(i)) {   // the positions band below the top strip's right end
                    LONG bl = LONG(fmaxf(kPosColX, c.x0) * hw), bb = LONG((c.y1 + tv * PanelAspect()) * hh);
                    if (bb > LONG(hh)) bb = LONG(hh);
                    if (r - bl >= 8 && bb - btm >= 8) rc[n++] = {bl, btm, r, bb};
                }
            }
            if (n) DxHudLayerErase(g_list, rc, n);
        }
    }
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    // (with an upscaler on, also at the same size: upscale_scale=1.0 is DLAA - anti-aliasing only)
    bool upRec = false;   // DxUpscaleRecord made this eye picture (the warp's layers come from it)
    // no upscaler at the headset's size: the frame goes there too when it has name tags (they are in the tag layer, kept
    // out of the game's frame - laid back on there; 2026-11-16, until then no tags at all without DLSS / FSR)
    if (eyeFrame && (DlssActive() || g_ow != g_w || g_oh != g_h || DxTagLayerNow())) {
        DxSetWarpLayers(g_halfPace && g_afrWarp && (&s == &g_swap[0] || &s == &g_swap[1]));
        DxUpscaleRecord(g_list, bb, img, *eyeFrame);   // DLSS / bilinear to the headset size
        upRec = true;
    } else if (&s == &g_swap[2] && (g_flatCapW != g_w || g_flatCapH != g_h)) {   // the flat screen: its corner
        D3D12_TEXTURE_COPY_LOCATION fd{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, fs{bb, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        fd.SubresourceIndex = fs.SubresourceIndex = 0;
        D3D12_BOX fb{0, 0, 0, UINT(g_w), UINT(g_h), 1};
        g_list->CopyTextureRegion(&fd, 0, 0, 0, &fs, &fb);
        FlatEdgeWipe(img, UINT(g_w), UINT(g_h));
    } else {
        g_list->CopyResource(img, bb);
    }
    // afr_warp without an upscaler (2026-11-13): this frame's depth snapshot (TAA's, or one taken for the warp alone)
    if (eyeFrame && (&s == &g_swap[0] || &s == &g_swap[1])) {
        DxSetWarpDepth(g_afrWarp);   // (half rate too: spike 2026-11-15)
        if (!DlssActive()) DxWarpDepthNoUpscale();
    }
    Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    // nothing upscaled (TAA at the headset's size): the HUD layer goes over the eye image here
    if (eyeFrame && g_fx.psoHud && !upRec && g_ow == g_w && g_oh == g_h && (&s == &g_swap[0] || &s == &g_swap[1]) &&
        !g_hudQuadWant) {   // (not: 3D menu screen - the menu showed twice, on its screen and in the eye picture, GrayHorizon 2026-12-09)
        unsigned hw = 0, hh = 0;
        if (ID3D12Resource* hud = DxHudLayer(&hw, &hh))
            if (hw == g_ow && hh == g_oh) BlendHud(hud, int(&s - g_swap), idx, *eyeFrame);
    }
    if (g_eyeMarks && eyeFrame && g_fx.eyeRtvHeap && (&s == &g_swap[0] || &s == &g_swap[1])) {
        int e = int(&s - g_swap);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_fx.eyeRtvHeap->GetCPUDescriptorHandleForHeapStart();
        rtv.ptr += SIZE_T(g_fx.eyeRtvBase[e] + idx) * g_fx.rtvInc;
        LONG sz = LONG(g_ow / 16), cx = LONG(g_ow / 2), cy = LONG(g_oh / 2);
        D3D12_RECT rc = e == 0 ? D3D12_RECT{cx - sz, cy - 3 * sz, cx + sz, cy - sz} : D3D12_RECT{cx - sz, cy + sz, cx + sz, cy + 3 * sz};
        const float red[4] = {1.f, 0.f, 0.f, 1.f}, green[4] = {0.f, 1.f, 0.f, 1.f};
        g_list->ClearRenderTargetView(rtv, e == 0 ? red : green, 1, &rc);
    }
    // trim preview (the Trim page): the edges the trims set there will cut, black, before the warp / plain views / ReShade copy
    if (g_trimPrevOn && eyeFrame && g_fx.eyeRtvHeap && (&s == &g_swap[0] || &s == &g_swap[1]))
        ::TrimPreviewRecord(int(&s - g_swap), idx);
    // screenshot without the HUD: before the elements are drawn into the eye, and without their quad layers
    if (shotNoHud) shot::OnImage(img, false, &s == &g_swap[1], &s == &g_swap[0], nullptr, panelIdx, g_panelSwap);
    // afr_warp: keep the left eye's picture and depth until the right eye's frame (with or without an upscaler)
    // half rate (spike 2026-11-15): every eye frame is kept, and moved on at the other eye's frame (ghwarp.inc)
    if (g_halfPace) {
        if (eyeFrame && (&s == &g_swap[0] || &s == &g_swap[1])) {
            int ke = int(&s - g_swap);
            if (g_afrWarp && eyeFrame->eye == ke)
                WarpKeep(img, *eyeFrame, upRec);
            else
                g_warp.have[ke] = false;
            g_warp.plainLate = false;
        }
    } else if (&s == &g_swap[0]) {
        if (g_afrWarp && eyeFrame && eyeFrame->eye == 0)
            WarpKeep(img, *eyeFrame);
        else
            g_warp.have[0] = false;
        g_warp.plainLate = g_plain && g_warp.have[0];   // plain views + warp: the left redraw comes after the warp (ghwarp.inc)
    }
    // hud_panels_in_eye: the panels over this eye's picture - after frame generation kept it (the moved picture gets them
    // drawn again, ghwarp.inc), before ReShade's clean copy and the plain views
    if (eyeFrame && (&s == &g_swap[0] || &s == &g_swap[1]))
        PanelsIntoEye(int(&s - g_swap), idx, XrPosef{{eyeFrame->rqx, eyeFrame->rqy, eyeFrame->rqz, eyeFrame->rqw}, {eyeFrame->rpx, eyeFrame->rpy, eyeFrame->rpz}},
                      eyeFrame->tanL, eyeFrame->tanR, eyeFrame->tanU, eyeFrame->tanD);
    // screenshot: the flat screen, or (screenshot_hud=1) the finished eye image with the HUD elements - after PanelsIntoEye
    if (!eyeFrame || shot::g_withHud)
        shot::OnImage(img, &s == &g_swap[2], eyeFrame && &s == &g_swap[1], eyeFrame && &s == &g_swap[0], panelUsed, panelIdx, g_panelSwap);
    // ReShade, half rate: a clean copy of the eye as drawn (ghreshade.inc RsKeepClean)
    if (eyeFrame && (&s == &g_swap[0] || &s == &g_swap[1])) RsKeepClean(img, int(&s - g_swap));
    int plainEye = -1;   // the plain swapchain acquired for this frame (released after the list has run)
    if (g_plain && eyeFrame && (&s == &g_swap[0] || &s == &g_swap[1]) && !(&s == &g_swap[0] && g_warp.plainLate) &&
        PlainRecord(img, int(&s - g_swap), idx, *eyeFrame))
        plainEye = int(&s - g_swap);
    if (g_eyeDumpReq == 1 && eyeFrame) {
        // three eye frames in a row: right, left, right (stereo match and frame-to-frame stability)
        int k = g_eyeDumpStep == 0 && eyeFrame->eye == 1 ? 0 : g_eyeDumpStep == 1 && eyeFrame->eye == 0 ? 2
                : g_eyeDumpStep == 2 && eyeFrame->eye == 1 ? 3 : -1;
        if (k >= 0) {
            Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            EyeDumpCopy(img, k);
            Barrier(img, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (k == 0) {
                // half rate with the warp: the left eye's moved picture of this same frame takes the game frame's place
                // (gh6vr_game_N.raw) - the capture then holds what the headset showed in between, to measure from
                g_eyeDumpWarp = g_halfPace && g_afrWarp;
                if (!g_eyeDumpWarp) EyeDumpCopy(bb, 1);
            } else {
                g_eyeDumpWarp = false;
            }
            g_eyeDumpStep++;
            if (k == 3) g_eyeDumpNew = true;
        }
    }
    Barrier(bb, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_PRESENT);
    if (toast) {
        ToastRecord();
        MenuRecord();
        photo::Record();
        if (eyeFrame) HudQuadRecord();   // 3D menu: its own screen
    }
    {   // GitHub #27: a list closed with errors is not sent (executing it removes the device)
        const char* what = &s == &g_swap[0] ? "the mod's eye picture list, left eye (copy / upscaler / HUD / plain views)"
                           : &s == &g_swap[1] ? "the mod's eye picture list, right eye (copy / upscaler / HUD / plain views)"
                           : "the mod's flat-screen copy list";
        if (GhCloseList(g_list, what)) {
            ID3D12CommandList* lists[] = {g_list};
            g_queue->ExecuteCommandLists(1, lists);
            GhDevCheck(what);
        }
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    shot::OnSignal(g_fenceVal[slot]);
    if (g_eyeDumpNew) {
        g_eyeDumpNew = false;
        g_eyeDumpFence = g_fenceVal[slot];
        InterlockedExchange(&g_eyeDumpReq, 2);
    }
    if (g_hudDumpNew) {
        g_hudDumpNew = false;
        g_hudDumpFence = g_fenceVal[slot];
        InterlockedExchange(&g_hudDumpReq, 2);
    }
    bb->Release();
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (!g_halfPace && &s == &g_swap[0] && g_warp.have[0]) {
        g_warp.held = true, g_warp.heldIdx = idx;   // afr_warp: released once the warped picture is in it
    } else {
        p_xrReleaseSwapchainImage(s.h, &ri);
    }
    if (plainEye >= 0) {
        p_xrReleaseSwapchainImage(g_plainSwap[plainEye].h, &ri);
        g_plainHave[plainEye] = true;
    }
    if (toast) {
        ToastRelease();
        MenuRelease();
        photo::Release();
        HudQuadRelease();
    }
    for (int i = 0; i < kPanels; i++)
        if (panelUsed[i]) {
            p_xrReleaseSwapchainImage(g_panelSwap[i].h, &ri);
            g_panelHave[i] = true;
        } else if (panelEye)
            g_panelHave[i] = false;   // not redrawn on its eye frame: its last image is an old one
    return true;
}

// The rate the runtime paces us at (xrWaitFrame's predictedDisplayPeriod). SteamVR's throttling and motion smoothing
// stretch it to 2-3x the refresh; the game then runs slow with the GPU and CPU half idle (issue #15, Pico Connect).
XrDuration g_periodMin, g_periodMax, g_periodLogged;
XrDuration g_periodRef;   // the shortest period seen this session: the headset's own refresh
unsigned g_periodChanges;

void NotePeriod(XrDuration p)
{
    if (p <= 0) return;
    if (!g_periodMin || p < g_periodMin) g_periodMin = p;
    if (p > g_periodMax) g_periodMax = p;
    if (!g_periodRef || p < g_periodRef) g_periodRef = p;
    // A slower refresh chosen while the game runs (issue #36, 2026-12-20: SteamVR at 120 Hz for minutes, then 90 - the
    // summary said "wants 120" for the rest of the session): the shortest period of each 10 s window. SteamVR's throttling
    // stretches the period to 2-5x the refresh, while a lower refresh is under 2x (144 -> 90, 120 -> 72 ...): a window whose
    // shortest period is 5% - 1.9x longer than the reference is the new refresh. (Should a slow stretch ever pass for one,
    // the next frame at the true refresh takes the reference back down, above.)
    static XrDuration winMin;
    static ULONGLONG winStart;
    ULONGLONG now = GetTickCount64();
    if (!winStart) winStart = now;
    if (!winMin || p < winMin) winMin = p;
    if (now - winStart >= 10000) {
        XrDuration ref = g_periodRef;
        if (winMin * 20 > ref * 21 && winMin * 20 < ref * 38) {
            g_periodRef = winMin;
            Log("xr: headset refresh now %.1f Hz (was %.1f) - the rate it holds for 10 s", 1e9 / double(winMin), 1e9 / double(ref));
            XrPerfRestart("headset refresh changed");
        }
        winMin = 0, winStart = now;
    }
    if (g_periodLogged && llabs(p - g_periodLogged) * 20 < g_periodLogged) return;   // within 5%: the same rate
    if (++g_periodChanges <= 30)
        Log("xr: headset rate %.1f Hz (frame period %.2f ms)%s", 1e9 / double(p), double(p) / 1e6,
            g_periodLogged ? "" : " - the rate the runtime paces the game at");
    else if (g_periodChanges == 31)
        Log("xr: headset rate keeps changing - from now on only in the 5 s report");
    g_periodLogged = p;
}

// frame_cap (gh*vr.ini, re-read every 5 s, default on): no XR frame starts sooner than the headset's refresh after the
// last one - a safety net (2026-11-06). It looked as if SteamVR let FH3 run 85-90 pairs/s at 72 Hz, but that was a misread
// of the 5-6 s report windows: xrWaitFrame paces FH3 and FH4 alike (logged). Frames above the refresh are never shown.
// Frame timing (2026-11-17): where the presenting thread's time goes, frame by frame, for the 5 s report. In FH6 the
// game's busiest thread also presents, and Present runs the mod's XR work (frame cap, xrWaitFrame, copies, xrEndFrame),
// so 88 of 90 pairs with nothing at 100% needs the split: the game's own part (and how much of it is CPU work vs
// waiting), each mod step, and the monitor Present. A running stopwatch: FtMark(b) books the time since the last mark.
DWORD g_ftTid;
LONGLONG g_ftLast;
LONGLONG g_ftCur[FT_N];                  // this frame's parts (QPC ticks), for the late-frame lines
volatile LONG64 g_ftLateBy[FT_N];        // late frames by their longest part (5 s)
LONG g_ftLateLogged5s, g_ftLateLoggedAll;
double g_ftPrevGameMs;   // the game part of the previous frame (a headset wait often pays for it)
unsigned g_ftStereoRun;  // presents in a row that submitted an eye
const char* const kFtName[FT_N] = {"game", "mod before XR", "frame cap", "headset wait", "begin+views", "image wait",
                                   "copy fence", "copy/HUD/warp", "xrEndFrame", "monitor Present"};
volatile LONG64 g_ftSum[FT_N], g_ftFrames, g_ftWaited, g_ftLate, g_ftGameCyc, g_ftGameTsc;
// the Present thread's own CPU time per game frame in the last 5 s report (-1 = not measured): the game's CPU work plus
// the mod's work on that thread, waits left out (rate check, 2026-11-30). In this mod each game frame renders one eye at
// either rate, so this is what a game frame costs at full rate too - a floor: other game threads can hold it back more.
float g_ftCpuMs = -1.f;
LONGLONG g_ftEntry;           // QPC at the previous Present entry
ULONG64 g_ftCycAtReturn;      // thread cycles when the previous Present returned
unsigned long long g_ftTscAtReturn;
double FtFreq()
{
    static double f;
    if (!f) {
        LARGE_INTEGER q;
        QueryPerformanceFrequency(&q);
        f = double(q.QuadPart);
    }
    return f;
}
void FtMark(int b)
{
    if (GetCurrentThreadId() != g_ftTid || !g_ftLast) return;
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    InterlockedAdd64(&g_ftSum[b], t.QuadPart - g_ftLast);
    g_ftCur[b] += t.QuadPart - g_ftLast;
    if (b == FT_WAIT && double(t.QuadPart - g_ftLast) > FtFreq() / 1000.0) InterlockedIncrement64(&g_ftWaited);
    g_ftLast = t.QuadPart;
}
void FtPresentEnter()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    DWORD tid = GetCurrentThreadId();
    if (tid != g_ftTid) {   // first Present, or the game moved presenting to another thread: start over
        g_ftTid = tid;
        g_ftLast = 0;
        g_ftEntry = 0;
        g_ftCycAtReturn = 0;
    }
    if (g_ftLast) {
        InterlockedAdd64(&g_ftSum[FT_GAME], t.QuadPart - g_ftLast);
        g_ftCur[FT_GAME] += t.QuadPart - g_ftLast;
        double gameBusy = -1.0;
        if (g_ftCycAtReturn) {
            ULONG64 cyc = 0;
            QueryThreadCycleTime(GetCurrentThread(), &cyc);
            LONG64 dc = LONG64(cyc - g_ftCycAtReturn), dt = LONG64(__rdtsc() - g_ftTscAtReturn);
            InterlockedAdd64(&g_ftGameCyc, dc);
            InterlockedAdd64(&g_ftGameTsc, dt);
            if (dt > 0) gameBusy = fmin(1.0, double(dc) / double(dt));
        }
        InterlockedIncrement64(&g_ftFrames);
        XrDuration per = g_periodRef;
        double frameMs = g_ftEntry ? double(t.QuadPart - g_ftEntry) * 1000.0 / FtFreq() : 0.0;
        if (per > 0 && g_ftEntry && frameMs > double(per) * 1.25e-6) {
            InterlockedIncrement64(&g_ftLate);
            // late frame: which part ran long. The parts of one frame, biggest first, in the log (10 per 5 s, 300 a session)
            int order[FT_N], top = 0;
            for (int i = 0; i < FT_N; i++) order[i] = i;
            std::sort(order, order + FT_N, [](int a, int b) { return g_ftCur[a] > g_ftCur[b]; });
            top = order[0];
            InterlockedIncrement64(&g_ftLateBy[top]);
            // per-frame lines only while driving in 3D (5 s of eye frames in a row) and not for load stalls of 4+
            // headset frames: the first try spent all 300 on the loading screen (the headset at ~13 Hz there)
            if (g_ftStereoRun >= 450 && frameMs < double(per) * 4e-6 && g_ftLateLogged5s < 10 && g_ftLateLoggedAll < 300) {
                g_ftLateLogged5s++;
                g_ftLateLoggedAll++;
                char parts[512];
                int len = 0;
                for (int j = 0; j < FT_N && len < int(sizeof parts) - 64; j++) {
                    int i = order[j];
                    double ms = double(g_ftCur[i]) * 1000.0 / FtFreq();
                    if (ms < 0.05) break;
                    if (i == FT_GAME && gameBusy >= 0)
                        len += snprintf(parts + len, sizeof parts - len, "%sgame %.2f (CPU work %.2f, waiting %.2f)",
                                        j ? ", " : "", ms, ms * gameBusy, ms * (1.0 - gameBusy));
                    else
                        len += snprintf(parts + len, sizeof parts - len, "%s%s %.2f", j ? ", " : "", kFtName[i], ms);
                }
                Log("late frame: %.2f ms (%.1f headset frames): %s | game part of the frame before %.2f", frameMs,
                    frameMs / (double(per) * 1e-6), parts, g_ftPrevGameMs);
            }
        }
    }
    g_ftPrevGameMs = double(g_ftCur[FT_GAME]) * 1000.0 / FtFreq();
    g_ftStereoRun = g_lastWasStereo ? g_ftStereoRun + 1 : 0;
    memset(g_ftCur, 0, sizeof g_ftCur);
    g_ftEntry = t.QuadPart;
    g_ftLast = t.QuadPart;
}
void FtPresentReturn()
{
    if (GetCurrentThreadId() != g_ftTid) return;
    FtMark(FT_PRESENT);
    QueryThreadCycleTime(GetCurrentThread(), &g_ftCycAtReturn);
    g_ftTscAtReturn = __rdtsc();
}

volatile bool g_frameCap = true;
volatile LONG g_capHeld;
double g_capMsSum;
void FrameCapWait()
{
    static ULONGLONG lastIni;
    ULONGLONG nowMs = GetTickCount64();
    if (nowMs - lastIni >= 5000) {
        lastIni = nowMs;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        bool on = GetPrivateProfileIntW(L"settings", L"frame_cap", 1, ini) != 0;
        if (on != g_frameCap) Log("xr: frame cap %s (frame_cap)", on ? "on" : "OFF");
        g_frameCap = on;
        bool inEye = GetPrivateProfileIntW(L"settings", L"hud_panels_in_eye", 1, ini) != 0;
        if (inEye != g_panelsInEye)
            Log("xr: HUD panels %s (hud_panels_in_eye)%s", inEye ? "drawn into the eye pictures" : "as quad layers",
                !inEye && !g_panelSwap[0].h ? " - from the next VR start (F8 off / on): their swapchains were not made" : "");
        g_panelsInEye = inEye;
    }
    static LARGE_INTEGER freq, last;
    static HANDLE timer;
    if (!freq.QuadPart) {
        QueryPerformanceFrequency(&freq);
        timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    XrDuration per = g_periodRef;
    if (g_frameCap && per > 0 && last.QuadPart) {
        LONGLONG target = last.QuadPart + LONGLONG(double(per) * 0.97e-9 * double(freq.QuadPart));
        if (t.QuadPart < target) {
            double waitMs = double(target - t.QuadPart) * 1000.0 / double(freq.QuadPart);
            for (;;) {
                QueryPerformanceCounter(&t);
                double left = double(target - t.QuadPart) * 1000.0 / double(freq.QuadPart);
                if (left <= 0.0) break;
                if (left > 1.5 && timer) {
                    LARGE_INTEGER due;
                    due.QuadPart = -LONGLONG((left - 1.0) * 10000.0);   // 100 ns units, relative
                    SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
                    WaitForSingleObject(timer, 30);
                } else {
                    Sleep(0);
                }
            }
            InterlockedIncrement(&g_capHeld);
            g_capMsSum += waitMs;
        }
    }
    last = t;
}

// Start an XR frame (paces us to the HMD) and refresh the eye poses for future game frames.
// wait_thread ([settings], default on, read once; 2026-11-17): xrWaitFrame runs on its own thread, one frame ahead.
// FH6's render thread also presents, and blocked in xrWaitFrame there: a frame done 0.3 ms after the headset's slot
// then waited a whole period for the next one (frame timing: late frames were FH6 at 10-11 ms instead of 8, each
// costing 11 ms - 86-88 of 90 pairs). Now the wait for the next slot runs while the game renders; Present takes the
// frame state it left (blocking only when the game is ahead of the headset) and goes straight on to xrBeginFrame.
// The spec allows this: xrWaitFrame from any thread, the next one blocking in the runtime until xrBeginFrame.
int g_waitThread = -1;
HANDLE g_wtReady, g_wtConsumed, g_wtThread;
XrFrameState g_wtFs;
XrResult g_wtRes;
LONGLONG g_wtAt;   // QPC when that frame state arrived

// end_thread: the frame's layers, copied (Present's are on its stack)
constexpr uint32_t kEndMax = 2 + kPanels + 2;   // trim preview underlay + main layer + panels + menu + toast
struct EndJob {
    XrTime displayTime;
    uint32_t count;
    union Layer {
        XrCompositionLayerBaseHeader base;
        XrCompositionLayerProjection proj;
        XrCompositionLayerQuad quad;
    } layer[kEndMax];
    XrCompositionLayerProjectionView pv[2][2];   // (two projection layers: the trim preview's underlay and the picture)
    const XrCompositionLayerBaseHeader* list[kEndMax];
} g_endJob;

void PostEndFrame(XrTime displayTime, const XrCompositionLayerBaseHeader* const* layers, uint32_t n)
{
    if (g_endPending) WaitForSingleObject(g_endDone, 1000);   // never expected: Begin waits for the previous end
    EndJob& j = g_endJob;
    j.displayTime = displayTime;
    j.count = 0;
    int np = 0;
    for (uint32_t i = 0; i < n && j.count < kEndMax; i++) {
        const XrCompositionLayerBaseHeader* l = layers[i];
        if (!l) continue;
        EndJob::Layer& d = j.layer[j.count];
        if (l->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            if (np >= 2) continue;
            d.proj = *reinterpret_cast<const XrCompositionLayerProjection*>(l);
            uint32_t vc = d.proj.viewCount < 2 ? d.proj.viewCount : 2;
            for (uint32_t v = 0; v < vc; v++) j.pv[np][v] = d.proj.views[v];
            d.proj.viewCount = vc;
            d.proj.views = j.pv[np++];
        } else if (l->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            d.quad = *reinterpret_cast<const XrCompositionLayerQuad*>(l);
        } else {
            continue;   // (no other layer types are submitted)
        }
        j.list[j.count] = &d.base;
        j.count++;
    }
    ResetEvent(g_endDone);
    InterlockedExchange(&g_endPending, 1);
    SetEvent(g_wtConsumed);   // the wait thread: end this frame, then wait for the next
}

// xrEndFrame failing with XR_ERROR_RUNTIME_FAILURE frame after frame (OpenXR Toolkit out of timer slots, FH5 2026-12-16:
// a blank headset from then on): XrOnPresent restarts the session
volatile LONG g_endFailRun;
void XrEndResult(XrResult r) { if (r == XR_ERROR_RUNTIME_FAILURE) InterlockedIncrement(&g_endFailRun); else if (XR_SUCCEEDED(r)) InterlockedExchange(&g_endFailRun, 0); }
void EndJobRun()
{
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = g_endJob.displayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = g_endJob.count;
    ei.layers = g_endJob.list;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    XrResult r = g_sess ? p_xrEndFrame(g_sess, &ei) : XR_ERROR_HANDLE_INVALID;
    QueryPerformanceCounter(&t1);
    GhDevCheck("the runtime's xrEndFrame (wait thread)");   // GitHub #27
    InterlockedAdd64(&g_endTicks, t1.QuadPart - t0.QuadPart);
    InterlockedIncrement64(&g_endN);
    if (XR_FAILED(r)) {
        static LONG said;
        if (InterlockedIncrement(&said) <= 20) Check(r, "xrEndFrame (wait thread)");
    }
    XrEndResult(r);
    InterlockedExchange(&g_endPending, 0);
    SetEvent(g_endDone);
}

DWORD WINAPI WaitThreadMain(LPVOID)
{
    for (;;) {
        // the previous frame state was taken (xrBeginFrame called); end_thread: its frame was posted to end here
        WaitForSingleObject(g_wtConsumed, INFINITE);
        if (g_endPending) EndJobRun();
        while (!g_running || !g_sess) Sleep(5);
        FrameCapWait();
        XrFrameState fs{XR_TYPE_FRAME_STATE};
        XrResult r = p_xrWaitFrame(g_sess, nullptr, &fs);
        g_wtFs = fs;
        g_wtRes = r;
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        g_wtAt = t.QuadPart;
        SetEvent(g_wtReady);
    }
}

bool BeginXrFrame()
{
    FtMark(FT_XR);
    if (g_waitThread < 0) {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        g_waitThread = GetPrivateProfileIntW(L"settings", L"wait_thread", 1, ini) != 0;
        if (g_waitThread) {
            g_wtReady = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            g_wtConsumed = CreateEventW(nullptr, FALSE, TRUE, nullptr);
            g_wtThread = g_wtReady && g_wtConsumed ? CreateThread(nullptr, 0, WaitThreadMain, nullptr, 0, nullptr) : nullptr;
            if (g_wtThread) SetThreadPriority(g_wtThread, THREAD_PRIORITY_ABOVE_NORMAL);
            else g_waitThread = 0;
        }
        if (g_waitThread) {
            g_endDone = CreateEventW(nullptr, TRUE, TRUE, nullptr);
            // SteamVR: on in FH6 too (2026-11-28, GrayHorizon, FH6 Steam on SteamVR 2.19 at 90 Hz half rate: 89.6 pairs/s, 94% of
            // 5 s windows full, against 87.3 and 33% with it off). FH3 keeps it off there (11-18: ~100 ms per xrEndFrame).
            g_endSteamVR = strstr(g_runtimeName, "SteamVR") != nullptr;
            g_keepLayer = GetPrivateProfileIntW(L"settings", L"xr_extra_layer", strstr(g_runtimeName, "SteamVR") ? 1 : 0, ini) != 0;
            // ReShade: never (2026-11-20, FH5 Steam crashed in nvwgf2umx under ReShade's xrEndFrame on this thread - its
            // queue wrapper shares one command list with the game's render thread, which keeps using that queue)
            // end_thread_reshade=1 (test, 2026-12-05): on with ReShade too - with ReShade it cost the Present thread ~1.5-2.3 ms
            // a frame in FH6 (GrayHorizon's HUD test); whether FH6 has FH5's crash is what the test finds out
            bool rsEnd = GetPrivateProfileIntW(L"settings", L"end_thread_reshade", 0, ini) != 0;
            g_endThread = g_endDone && (!GhReShadeModule() || rsEnd) &&
                          GetPrivateProfileIntW(L"settings", L"end_thread", 1, ini) != 0;
        }
        Log("xr: headset wait %s (wait_thread)", g_waitThread ? "on its own thread, one frame ahead" : "on the Present thread");
        Log("xr: xrEndFrame %s (end_thread%s)", g_endThread ? "on the wait thread" : "on the Present thread", GhReShadeModule() ? (g_endThread ? "; ReShade too: end_thread_reshade=1 (test)" : "; off with ReShade") : g_endSteamVR ? "; SteamVR" : "");
    }
    bool waited;
    if (g_waitThread) {
        DWORD w = WaitForSingleObject(g_wtReady, 1000);
        // a frame state left waiting 50 ms or more (XR paused, a load stall) is for a moment long gone: used up with an
        // empty frame, and the next one taken
        if (w == WAIT_OBJECT_0 && XR_SUCCEEDED(g_wtRes)) {
            LARGE_INTEGER t;
            QueryPerformanceCounter(&t);
            if (double(t.QuadPart - g_wtAt) / FtFreq() > 0.05) {
                XrFrameState old = g_wtFs;
                if (XR_SUCCEEDED(p_xrBeginFrame(g_sess, nullptr))) {
                    if (g_endThread) {
                        PostEndFrame(old.predictedDisplayTime, nullptr, 0);
                    } else {
                        SetEvent(g_wtConsumed);
                        XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
                        ei.displayTime = old.predictedDisplayTime;
                        ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                        p_xrEndFrame(g_sess, &ei);
                    }
                } else {
                    SetEvent(g_wtConsumed);
                }
                w = WaitForSingleObject(g_wtReady, 1000);
            }
        }
        FtMark(FT_WAIT);
        if (w != WAIT_OBJECT_0) {
            static LONG said;
            if (InterlockedIncrement(&said) <= 10) Log("xr: no frame state from the wait thread in 1 s - frame skipped");
            return false;
        }
        g_fs = g_wtFs;
        waited = Check(g_wtRes, "xrWaitFrame (wait thread)");
        if (!waited) SetEvent(g_wtConsumed);   // let it try again
    } else {
        FrameCapWait();
        FtMark(FT_CAP);
        g_fs = {XR_TYPE_FRAME_STATE};
        waited = Check(p_xrWaitFrame(g_sess, nullptr, &g_fs), "xrWaitFrame");
        FtMark(FT_WAIT);
    }
    if (!waited) return false;
    NotePeriod(g_fs.predictedDisplayPeriod);
    bool begun = Check(p_xrBeginFrame(g_sess, nullptr), "xrBeginFrame");
    // xrBeginFrame done: the next xrWaitFrame may start (end_thread: once this frame is posted to end there; a frame
    // that did not begin has nothing to end)
    if (g_waitThread && (!g_endThread || !begun)) SetEvent(g_wtConsumed);
    FtMark(FT_BEGIN);
    if (!begun) return false;
    g_frameBegun = true;

    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = g_fs.predictedDisplayTime;
    li.space = g_space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t n = 0;
    if (Check(p_xrLocateViews(g_sess, &li, &vs, 2, &n, views), "xrLocateViews") && n == 2
        && (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT)) {
        TrimProbe(views);   // once per session: the trim the lens outline asks for (log only)
        // one symmetric frustum that covers both eyes
        float hx = 0, hy = 0;
        for (auto& v : views) {
            hx = fmaxf(hx, fmaxf(fabsf(v.fov.angleLeft), fabsf(v.fov.angleRight)));
            hy = fmaxf(hy, fmaxf(fabsf(v.fov.angleUp), fabsf(v.fov.angleDown)));
        }
        // Once per session: the settings resolution that matches this headset in per-eye mode
        // (recommended per-eye height x scale, width from the eye's own FOV shape). Saved as
        // auto_detected in gh6vr.ini; with resolution=auto the DLL applies it at the next launch.
        static bool detected;
        if (!detected) {
            detected = true;
            XrViewConfigurationView vcv[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
            uint32_t nv = 0;
            if (XR_SUCCEEDED(p_xrEnumerateViewConfigurationViews(g_inst, g_sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO,
                                                                 2, &nv, vcv)) && nv == 2) {
                wchar_t ini[MAX_PATH], buf[32];
                XrSettingsPath(ini);
                GetPrivateProfileStringW(L"settings", L"scale", L"1.0", buf, 32, ini);
                float scale = float(_wtof(buf));
                if (scale < 0.25f || scale > 3.f) scale = 1.f;
                const XrFovf& fv = views[0].fov;
                float aspect = (tanf(-fv.angleLeft) + tanf(fv.angleRight)) / (tanf(fv.angleUp) + tanf(-fv.angleDown));
                float cantK = 1.f;   // canted: taller by the frustum's own factor, as [full_sizes] below
                if (g_perEye && g_canted) {   // the canted image's own shape (taller than wide)
                    float aL = -fv.angleLeft, aR = fv.angleRight, half = 0.5f * (aL + aR);
                    float k = fmaxf(cosf(aL), cosf(aR)) / cosf(half);
                    aspect = 2.f * tanf(half) / (k * (tanf(fv.angleUp) + tanf(-fv.angleDown)));
                    cantK = k;
                }
                UINT h = UINT(float(vcv[0].recommendedImageRectHeight) * scale * cantK + 0.5f) & ~1u;
                UINT w = UINT(float(h) * aspect + 0.5f) & ~1u;
                swprintf_s(buf, L"%ux%u", w, h);
                WritePrivateProfileStringW(L"settings", L"auto_detected", buf, ini);
                const XrFovf& f0 = views[0].fov;
                swprintf_s(g_headsetNow, L"L%d_R%d_U%d_D%d", int(-f0.angleLeft * 57.2958f + 0.5f),
                           int(f0.angleRight * 57.2958f + 0.5f), int(f0.angleUp * 57.2958f + 0.5f),
                           int(-f0.angleDown * 57.2958f + 0.5f));
                WritePrivateProfileStringW(L"settings", L"headset", g_headsetNow, ini);
                {   // [full_sizes]: this headset's 100% size in each per-eye mode, whichever is on now (GrayHorizon Settings'
                    // size slider, resolution=auto, XrFixShape). Off-center: the recommended height, the width from that
                    // picture's shape. Canted: as many pixels per tangent as that, so the height is the recommended one times
                    // the canted frustum's vertical factor k (it reaches further up and down to cover the outer corners).
                    // Without k the canted 100% was 1/k as sharp per side: 79% on a Crystal Super UW (L67 R45, k 1.265),
                    // so its slider reached the recommended sharpness only near 129% (GrayHorizon, 2026-11-04). k = 1 for a
                    // symmetric field of view. Both eyes: one picture over both eyes' field of view, with as many pixels
                    // per degree in the middle as each eye's own picture.
                    const XrFovf& e = views[0].fov;
                    float tv = tanf(e.angleUp) + tanf(-e.angleDown), rh = float(vcv[0].recommendedImageRectHeight);
                    float offA = (tanf(-e.angleLeft) + tanf(e.angleRight)) / tv;
                    float aL = -e.angleLeft, aR = e.angleRight, half = 0.5f * (aL + aR);
                    float cantK = fmaxf(cosf(aL), cosf(aR)) / cosf(half), cantA = 2.f * tanf(half) / (cantK * tv);
                    float ppt = rh / tv;   // pixels per unit of tangent
                    wchar_t fs[128];
                    swprintf_s(fs, L"canted %ux%u, off-center %ux%u, both eyes %ux%u", UINT(rh * cantK * cantA + 0.5f) & ~1u,
                               UINT(rh * cantK + 0.5f) & ~1u,
                               UINT(rh * offA + 0.5f) & ~1u, UINT(rh) & ~1u, UINT(ppt * 2.f * tanf(hx) + 0.5f) & ~1u,
                               UINT(ppt * 2.f * tanf(hy) + 0.5f) & ~1u);
                    WritePrivateProfileStringW(L"full_sizes", g_headsetNow, fs, ini);
                }
                // its recommended image size: the shape tells the headsets apart at the next launch
                swprintf_s(buf, L"%ux%u", vcv[0].recommendedImageRectWidth, vcv[0].recommendedImageRectHeight);
                WritePrivateProfileStringW(L"headsets", g_headsetNow, buf, ini);
                wchar_t mode[32];
                GetPrivateProfileStringW(L"settings", L"resolution", L"auto", mode, 32, ini);
                // Live module swap (GrayHorizon 2026-12-04): another headset than the one whose settings the game started with
                // (the launch probe did not know this one, or could not tell them apart) - its own size, trim, render scale
                // and rate apply now (camhook LiveScaleTick, XrTakeHeadsetSwitch), no second start.
                if (XrCfgHs()[0] && _wcsicmp(g_headsetNow, XrCfgHs())) {
                    Log("xr: this headset is %ls - the game started with %ls's settings: switching to its own now (live)", g_headsetNow, XrCfgHs());
                    XrCfgHeadset(g_headsetNow);
                    InterlockedExchange(&g_hsSwitch, 1);
                } else if (!XrCfgHs()[0]) {
                    XrCfgHeadset(g_headsetNow);   // (a headset never seen before: its sections from now on)
                    InterlockedExchange(&g_hsSwitch, 1);
                } else if (XrSetupStartNow()) {
                    InterlockedExchange(&g_hsSwitch, 1);   // (setup start: measured now - camhook starts learning mode live)
                }
                if (!_wcsicmp(mode, L"auto")) {
                    int tw = int(w), th = int(h);
                    // as camhook picks it at start: the table's size, else XrAutoFull (the measured size, or the full size
                    // brought to the card), else the detected one brought to the card. (Without the card's part, every card
                    // below the table's top asked for a restart at every start that never changed the size.)
                    if (!LookupResolution(ini, g_headsetNow, &tw, &th) && !XrAutoFull(ini, g_headsetNow, &tw, &th, nullptr, nullptr))
                        XrGpuScale(ini, &tw, &th);
                    if (g_fullH) th = int(float(th) * (1.f - g_trimTop - g_trimBot) + 0.5f);
                    if (g_fullW) tw = int(float(tw) * (1.f - g_trimIn - g_trimOut) + 0.5f);
                    tw = (tw + 4) & ~7, th = (th + 4) & ~7;   // as camhook rounds the size at start
                    if (tw > 0 && th > 0 && (tw < 640 || th < 640)) {   // as camhook raises it: at least 640 on both sides
                        float k = fmaxf(640.f / float(tw), 640.f / float(th));
                        tw = (int(ceilf(float(tw) * k)) + 7) & ~7, th = (int(ceilf(float(th) * k)) + 7) & ~7;
                    }
                    if (UINT(tw) != g_ow || UINT(th) != g_oh)   // headset image size (upscaling: not the game's)
                        Log("xr: this headset (%ls) wants %dx%d, the game started at %ux%u - applied live (no restart)",
                            g_headsetNow, tw, th, g_w, g_h);
                }
                Log("xr: headset recommends %ux%u per eye; FH6 settings resolution for per-eye mode = %ux%u "
                    "(scale %.2f; applied at next launch when resolution=auto)",
                    vcv[0].recommendedImageRectWidth, vcv[0].recommendedImageRectHeight, w, h, scale);
                const XrVector3f &pa = views[0].pose.position, &pb = views[1].pose.position;
                const XrFovf& f1 = views[1].fov;
                Log("summary: headset FOV left eye L%.1f R%.1f U%.1f D%.1f, right eye L%.1f R%.1f U%.1f D%.1f deg, "
                    "IPD %.1f mm, id %ls", -f0.angleLeft * 57.2958f, f0.angleRight * 57.2958f, f0.angleUp * 57.2958f,
                    -f0.angleDown * 57.2958f, -f1.angleLeft * 57.2958f, f1.angleRight * 57.2958f, f1.angleUp * 57.2958f,
                    -f1.angleDown * 57.2958f,
                    1000.f * sqrtf((pa.x - pb.x) * (pa.x - pb.x) + (pa.y - pb.y) * (pa.y - pb.y) + (pa.z - pb.z) * (pa.z - pb.z)),
                    g_headsetNow);
            }
        }
        AcquireSRWLockExclusive(&g_lock);
        g_latestViews[0] = views[0];
        g_latestViews[1] = views[1];
        // Overscan: render a bit beyond the headset FOV so the compositor's reprojection
        // has real pixels at the edges during fast head turns (F11 cycles it).
        // FH6: the game renders at its own window aspect (no aspect setter found yet), so
        // grow the symmetric frustum until that shape covers both eyes.
        if (g_fixedAspect > 0.1f) {
            float tv = fmaxf(tanf(hy), tanf(hx) / g_fixedAspect);
            hx = atanf(tv * g_fixedAspect);
            hy = atanf(tv);
        }
        float k = 1.f + g_overscan;
        hx = atanf(tanf(hx) * k);
        hy = atanf(tanf(hy) * k);
        g_renderFov = {-hx, hx, hy, -hy};
        g_haveViews = true;
        ReleaseSRWLockExclusive(&g_lock);
    }
    return true;
}

// A 3D layer's views name eye / plain swapchains with a picture in them and a rectangle inside their images - else the
// runtime refuses the whole frame (XR_ERROR_LAYER_INVALID), the quads with it. Logged once per stretch, with why.
bool EyeLayerReady(const XrCompositionLayerBaseHeader* layer)
{
    static ULONGLONG heldFrames;   // frames that went without the 3D layer in this stretch
    static int said;
    char why[200] = "";
    if (layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
        auto* p = reinterpret_cast<const XrCompositionLayerProjection*>(layer);
        for (uint32_t v = 0; v < p->viewCount && !why[0]; v++) {
            const XrSwapchainSubImage& si = p->views[v].subImage;
            const char* name[4] = {"left eye", "right eye", "left plain view", "right plain view"};
            Swap* all[4] = {&g_swap[0], &g_swap[1], &g_plainSwap[0], &g_plainSwap[1]};
            for (int k = 0; k < 4 && !why[0]; k++) {
                Swap& s = *all[k];
                if (!si.swapchain || s.h != si.swapchain) continue;
                D3D12_RESOURCE_DESC d{};
                if (!s.images.empty() && s.images[0].texture) d = s.images[0].texture->GetDesc();
                if (!s.given)
                    sprintf_s(why, "view %u names the %s's swapchain (%llux%u), which has no picture since it was made", v, name[k],
                              d.Width, d.Height);
                else if (d.Width && (si.imageRect.offset.x < 0 || si.imageRect.offset.y < 0 ||
                                     UINT64(si.imageRect.offset.x) + UINT64(si.imageRect.extent.width) > d.Width ||
                                     UINT(si.imageRect.offset.y + si.imageRect.extent.height) > d.Height))
                    sprintf_s(why, "view %u's rectangle %d,%d %dx%d is outside the %s's images (%llux%u)", v, si.imageRect.offset.x,
                              si.imageRect.offset.y, si.imageRect.extent.width, si.imageRect.extent.height, name[k], d.Width, d.Height);
            }
        }
    }
    if (why[0]) {
        if (!heldFrames++ && said++ < 40)
            Log("xr: 3D layer held back - %s (it would fail the frame: XR_ERROR_LAYER_INVALID); frames go without it until it has one", why);
        return false;
    }
    if (heldFrames && layer && layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
        if (said <= 40) Log("xr: 3D layer back after %llu frame(s) without it", heldFrames);
        heldFrames = 0;
    }
    return true;
}
void EndXrFrame(const XrCompositionLayerBaseHeader* layer, const XrCompositionLayerBaseHeader* const* extra = nullptr,
                uint32_t extraCount = 0, const XrCompositionLayerBaseHeader* under = nullptr)
{
    constexpr uint32_t kMaxExtra = kPanels + 2;   // panels + menu + toast (runtimes take at least 16 layers)
    // the 3D photo viewer: its two quads in place of the game's picture, the HUD and the menu; the messages stay
    XrCompositionLayerQuad photoQ[2];
    const XrCompositionLayerBaseHeader* photoX[kMaxExtra];
    if (layer && photo::Layers(photoQ)) {
        uint32_t k = 0;
        photoX[k++] = (XrCompositionLayerBaseHeader*)&photoQ[1];
        for (uint32_t i = 0; i < extraCount && k < kMaxExtra; i++)
            if (extra[i] && extra[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD &&
                reinterpret_cast<const XrCompositionLayerQuad*>(extra[i])->subImage.swapchain == g_toastSwap.h)
                photoX[k++] = extra[i];
        layer = (XrCompositionLayerBaseHeader*)&photoQ[0];
        extra = photoX, extraCount = k, under = nullptr;
    }
    // xr_extra_layer (from FH3, a player 2026-12-16, SteamVR, Quest 3 and Steam Frame): at half rate one eye stuttered /
    // smeared - until the mod's menu was open, then both were smooth. The menu adds one quad layer, and SteamVR paced the
    // frames differently with it (its wait in xrBeginFrame, not xrWaitFrame). A tiny transparent quad behind the eyes every
    // frame, its own 16x16 swapchain, so SteamVR always sees more than the projection layer. SteamVR: on by default.
    static XrCompositionLayerQuad keepQ;
    const XrCompositionLayerBaseHeader* keepX[kMaxExtra + 1];
    if (layer && g_keepLayer && g_keepReady && g_keepSwap.h) {
        static bool said;
        if (!said) said = true, Log("xr: extra layer on (xr_extra_layer) - a hidden quad every frame, as with the menu open");
        keepQ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        keepQ.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        keepQ.space = g_viewSpace;
        keepQ.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        keepQ.subImage.swapchain = g_keepSwap.h;
        keepQ.subImage.imageRect.extent = {16, 16};
        keepQ.pose.orientation.w = 1.f;
        keepQ.pose.position = {0.f, 0.f, 1.f};   // (behind the eyes)
        keepQ.size = {0.001f, 0.001f};
        uint32_t k = 0;
        for (uint32_t i = 0; i < extraCount && k < kMaxExtra; i++) keepX[k++] = extra[i];
        if (k < kMaxExtra) keepX[k++] = (XrCompositionLayerBaseHeader*)&keepQ;
        extra = keepX, extraCount = k;
    }
    // ReShade's menu (ghrsui.inc, 2026-12-21): its panel over the game's picture and the HUD, under the mod's menu and
    // the messages - put in before the first of those
    static XrCompositionLayerQuad rsQ;
    const XrCompositionLayerBaseHeader* rsX[kMaxExtra + 2];
    if (layer && g_fs.shouldRender) {
        rsuixr::Record();
        if (rsuixr::Layer(&rsQ)) {
            uint32_t k = 0, at = extraCount;
            for (uint32_t i = 0; i < extraCount; i++) {
                if (extra[i] && extra[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                    XrSwapchain h = reinterpret_cast<const XrCompositionLayerQuad*>(extra[i])->subImage.swapchain;
                    if (h == g_menuSwap.h || h == g_toastSwap.h) { at = i; break; }
                }
            }
            for (uint32_t i = 0; i <= extraCount && k < kMaxExtra + 2; i++) {
                if (i == at) rsX[k++] = (XrCompositionLayerBaseHeader*)&rsQ;
                if (i < extraCount && k < kMaxExtra + 2) rsX[k++] = extra[i];
            }
            extra = rsX, extraCount = k;
        }
    }
    const XrCompositionLayerBaseHeader* layers[2 + kMaxExtra + 2] = {};
    uint32_t nl = 0;
    bool layerOk = EyeLayerReady(layer);   // (not: the quads go alone this frame)
    if (under && layer && layerOk) layers[nl++] = under;   // (the trim preview's underlay: behind the picture)
    if (layerOk) layers[nl++] = layer;
    for (uint32_t i = 0; i < extraCount && i < kMaxExtra + 2; i++) layers[nl++] = extra[i];
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = g_fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = (layer && g_fs.shouldRender) ? nl : 0;
    g_nothingNamed = ei.layerCount == 0;   // (MakeSwapRoom: what may be destroyed at the swapchain limit)
    ei.layers = layers;
    FtMark(FT_XR);
    if (g_endThread) {
        PostEndFrame(ei.displayTime, layers, ei.layerCount);
    } else {
        {
            XrResult er = p_xrEndFrame(g_sess, &ei);
            Check(er, "xrEndFrame");
            XrEndResult(er);
        }
        GhDevCheck("the runtime's xrEndFrame (it copies the eye images on the game's queue)");   // GitHub #27
    }
    FtMark(FT_END);
    g_frameBegun = false;
    g_haveEye[0] = g_haveEye[1] = false;
}
// Two empty frames (no layers) handed over, and the end thread waited for: after this the runtime and the API layers
// name none of our swapchains, so MakeSwapRoom may destroy them. Between frames only (not inside a begun one).
bool XrFlushFrames()
{
    if (g_frameBegun || !g_sess) return false;
    int n = 0;
    for (int i = 0; i < 2; i++)
        if (BeginXrFrame()) EndXrFrame(nullptr, nullptr, 0, nullptr), n++;
    if (g_endPending && g_endDone) WaitForSingleObject(g_endDone, 1000);
    static int said;
    if (said++ < 10) Log("xr: swapchain limit - %d empty frame(s) handed over first, so nothing old is in use", n);
    return n > 0 && g_nothingNamed;
}

// Neutral pose = current head centre + facing (yaw only, horizon stays level). Used by the
// stereo path and the flat-screen quad alike, so Ctrl+Space recenters both. Caller holds g_lock.
void ApplyPendingRecenter()
{
    if (!g_recenterPending || !g_haveViews) return;
    const XrVector3f& a = g_latestViews[0].pose.position;
    const XrVector3f& b = g_latestViews[1].pose.position;
    const XrQuaternionf& q = g_latestViews[0].pose.orientation;
    float fx = -(2 * (q.x * q.z + q.y * q.w));
    float fz = -(1 - 2 * (q.x * q.x + q.y * q.y));
    g_refYaw = atan2f(-fx, -fz);
    g_refPos = {(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f};
    g_recenterPending = false;
    g_recentered = true;
}

bool g_stereoSinceMono;    // a full 3D frame (both eyes) was handed over since the last flat-screen frame / session start
// The kept 3D picture (GrayHorizon 2026-12-10): the last frames before the camera stops were already spoiled - crushed darks,
// speckle, flat colour (the game's pause effect / the upscaler as the camera stops). So a copy of both eye pictures
// every 8 pairs, two copies taking turns; a paused 3D menu shows the newest one at least 4 pairs before the last 3D frame.
struct KeepPic { ID3D12Resource* tex[2] = {}; XrPosef pose[2]; XrFovf fov[2]; LONG64 no = -1000; };
KeepPic g_keep[2];
LONG64 g_pairNo;
bool g_keepShown;   // the paused picture is a kept copy (its own poses; no plain views)
bool g_wasFrozen;   // the last flat-screen frame was a paused 3D menu - reset by 3D frames (a rewind played between two pauses)
template <class F> void OwnList(const char* what, F record)
{
    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 1000);
    }
    g_alloc[slot]->Reset();
    g_list->Reset(g_alloc[slot], nullptr);
    record();
    if (GhCloseList(g_list, what)) {
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck(what);
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
}
bool KeepTex(ID3D12Resource*& t, ID3D12Resource* like)
{
    D3D12_RESOURCE_DESC d = like->GetDesc();
    if (t) {
        D3D12_RESOURCE_DESC k = t->GetDesc();
        if (k.Width == d.Width && k.Height == d.Height && k.Format == d.Format) return true;
        t->Release(), t = nullptr;
    }
    d.MipLevels = 1, d.DepthOrArraySize = 1, d.SampleDesc = {1, 0}, d.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t)))) {
        t = nullptr;
        return false;
    }
    return true;
}
void CopySub0(ID3D12Resource* dst, ID3D12Resource* src)
{
    D3D12_TEXTURE_COPY_LOCATION d{dst, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, s{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    d.SubresourceIndex = s.SubresourceIndex = 0;
    g_list->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
}
// SubmitStereoEye, a full pair handed over (its images final in queue order)
bool KeepSnap(KeepPic& k, LONG64 n)
{
    ID3D12Resource* src[2];
    for (int i = 0; i < 2; i++) {
        Swap& s = g_swap[i];
        if (s.last < 0 || size_t(s.last) >= s.images.size()) return false;
        src[i] = s.images[s.last].texture;
        if (!KeepTex(k.tex[i], src[i])) return false;
    }
    OwnList("the mod's kept 3D picture copy", [&] {
        for (int i = 0; i < 2; i++) {
            Barrier(src[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            CopySub0(k.tex[i], src[i]);
            Barrier(src[i], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }
    });
    for (int i = 0; i < 2; i++) k.pose[i] = g_eyePose[i], k.fov[i] = g_eyeFov[i];
    k.no = n;
    return true;
}
void KeepRecord()
{
    LONG64 n = ++g_pairNo;
    if (n % 8 == 0) KeepSnap(g_keep[(n / 8) & 1], n);
}
KeepPic g_keepNow;     // no older copy yet: the last picture, taken when the camera stopped
KeepPic* g_keepSel;    // the copy shown while paused
// SubmitMono, every paused frame: the chosen copy into new eye images, shown with the poses it was drawn for. Every frame
// (GrayHorizon 2026-12-10): ReShade's OpenXR layer runs its effects on the submitted images in place - the same image handed
// over again and again got them again each frame (crushed darks, speckle, flat colour).
bool KeepPush(KeepPic* best)
{
    if (!best || !best->tex[0] || !best->tex[1]) return false;
    WarpRelease();
    uint32_t idx[2];
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    int got = 0;
    bool ok = true;
    for (int i = 0; i < 2 && ok; i++) {
        ok = Check(p_xrAcquireSwapchainImage(g_swap[i].h, nullptr, &idx[i]), "acquire (kept picture)");
        if (!ok) break;
        got++;
        ok = Check(p_xrWaitSwapchainImage(g_swap[i].h, &wi), "wait image (kept picture)");
        if (ok) {
            D3D12_RESOURCE_DESC a = g_swap[i].images[idx[i]].texture->GetDesc(), b = best->tex[i]->GetDesc();
            ok = a.Width == b.Width && a.Height == b.Height && a.Format == b.Format;
        }
    }
    if (ok) {
        OwnList("the mod's kept 3D picture, back into the eye images", [&] {
            for (int i = 0; i < 2; i++) {
                ID3D12Resource* img = g_swap[i].images[idx[i]].texture;
                Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
                Barrier(best->tex[i], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                CopySub0(img, best->tex[i]);
                Barrier(best->tex[i], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
            }
        });
    }
    for (int i = 0; i < got; i++) p_xrReleaseSwapchainImage(g_swap[i].h, &ri);
    if (!ok) return false;
    for (int i = 0; i < 2; i++) {
        g_swap[i].last = int(idx[i]);
        g_eyePose[i] = best->pose[i], g_eyeFov[i] = best->fov[i];
    }
    return true;
}
// the first paused frame: the newest copy at least 4 pairs before the last 3D frame (the last ones were spoiled - pause effect)
bool KeepRestore()
{
    KeepPic* best = nullptr;
    for (KeepPic& k : g_keep)
        if (k.tex[0] && k.tex[1] && g_pairNo - k.no >= 4 && (!best || k.no > best->no)) best = &k;
    if (!best && KeepSnap(g_keepNow, g_pairNo)) best = &g_keepNow;
    g_keepSel = best;
    if (!best) return false;
    static int said;
    if (said++ < 20) Log("xr: paused 3D menu - the picture from %lld pair(s) before the camera stopped, a fresh copy each frame", g_pairNo - best->no);
    return KeepPush(best);
}
// The camera stopped under a 3D menu and the menu went into the HUD layer (UiRedirectWanted): that layer, the menu
// alone, to the 3D menu screen (g_swap[2]) - the game's picture (its paused screen) is not used. Toast and VR menu too.
bool FrozenHudRecord()
{
    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 1000);
    }
    shot::Poll();   // (a screenshot's earlier copy, ready now: to the worker)
    g_alloc[slot]->Reset();
    g_list->Reset(g_alloc[slot], nullptr);
    ToastRecord();
    MenuRecord();
    photo::Record();
    g_hudQuadForce = true;
    HudQuadRecord();
    g_hudQuadForce = false;
    {   // screenshot: the kept 3D picture (each eye's last image) and this menu screen
        auto lastImg = [](Swap& s) -> ID3D12Resource* {
            return s.last >= 0 && size_t(s.last) < s.images.size() ? s.images[s.last].texture : nullptr;
        };
        shot::OnFrozen(lastImg(g_swap[0]), lastImg(g_swap[1]), g_hudQuadInFrame ? g_swap[2].images[g_hudQuadIdx].texture : nullptr);
    }
    const char* what = "the mod's 3D menu screen list (camera stopped)";
    if (GhCloseList(g_list, what)) {
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck(what);
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    shot::OnSignal(g_fenceVal[slot]);
    ToastRelease();
    MenuRelease();
    photo::Release();
    HudQuadRelease();
    return g_hudQuadInFrame;
}
void SubmitMono(IDXGISwapChain3* sc)
{
    if (!g_frameBegun && !BeginXrFrame()) return;
    // a 3D menu with the camera stopped (GrayHorizon 2026-12-10): the last 3D picture stays (each eye's swapchain shows its last
    // released image, with the pose it was drawn for) and the game's screen - the menu - floats in front of it at the
    // menu size, instead of the flat screen alone. Only straight from 3D frames: never an old 3D picture after a loading
    // screen or another flat stretch.
    int fz = g_stereoSinceMono ? CamFrozenMenu3D() : 0;
    bool frozen = fz == 1;
    // -1: flat this frame, the 3D picture kept for the next - unless the camera keeps running 300 ms (a view kept flat
    // on purpose: its picture is not to come back later)
    static ULONGLONG fzUnknownSince;
    if (fz == -1 && !fzUnknownSince) fzUnknownSince = GetTickCount64();
    if (fz != -1) fzUnknownSince = 0;
    if (fz == 0 || (fz == -1 && GetTickCount64() - fzUnknownSince > 300)) g_stereoSinceMono = false;
    {   // the first paused frame: a clean copy from a little earlier (KeepRestore); then a fresh copy each frame (KeepPush)
        if (frozen && !g_wasFrozen) g_keepShown = KeepRestore();
        else if (frozen && g_keepShown) g_keepShown = KeepPush(g_keepSel);
        if (!frozen) g_keepShown = false;
        g_wasFrozen = frozen;
    }
    // the menu in the HUD layer this frame (UiRedirectWanted): it alone over the kept picture; else the game's screen
    unsigned hlw = 0, hlh = 0;
    bool menuLayer = frozen && g_fs.shouldRender && DxHudLayer(&hlw, &hlh) != nullptr;
    {
        static int said = -1;
        int now = !frozen ? (g_stereoSinceMono ? 10 : 20) + (fz + 1) : menuLayer ? 2 : 1;
        if (now != said) Log("xr: %s", now == 2 ? "3D menu with the camera stopped - the last 3D picture kept, the menu as its own screen over it"
                                     : now == 1 ? "3D menu with the camera stopped - the last 3D picture kept behind the game's screen"
                                                : now == 10 ? "flat frames: the flat screen alone for now (the camera may still run)"
                                                            : "flat frames: the flat screen alone (a flat screen, or no 3D picture to keep)");
        said = now;
    }
    if (menuLayer) {
        g_toastInFrame = g_menuInFrame = false;
        bool hq = FrozenHudRecord();
        XrCompositionLayerProjectionView pv[2];
        for (int i = 0; i < 2; i++) {
            pv[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            pv[i].pose = g_eyePose[i];
            pv[i].fov = g_eyeFov[i];
            pv[i].subImage.swapchain = g_swap[i].h;
            pv[i].subImage.imageRect.extent = {int32_t(g_ow), int32_t(g_oh)};
            if (g_plain && g_plainHave[0] && g_plainHave[1] && !g_keepShown) {
                pv[i].pose = g_plainPose[i];
                pv[i].fov = g_plainFov[i];
                pv[i].subImage.swapchain = g_plainSwap[i].h;
                pv[i].subImage.imageRect.extent = {int32_t(g_plainW), int32_t(g_plainH)};
            }
        }
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.space = g_space;
        proj.viewCount = 2;
        proj.views = pv;
        AcquireSRWLockExclusive(&g_lock);
        ApplyPendingRecenter();
        float yaw = g_refYaw;
        XrVector3f c = g_refPos;
        ReleaseSRWLockExclusive(&g_lock);
        XrCompositionLayerQuad q[3];
        const XrCompositionLayerBaseHeader* ex[3];
        uint32_t n = 0;
        if (hq && HudQuadLayer(&q[n], yaw, c)) {
            shot::OnPanel(kPanels, q[n], g_hudQuadW, g_hudQuadH);
            ex[n] = (XrCompositionLayerBaseHeader*)&q[n], n++;
        }
        shot::OnEye(pv[1].pose, pv[1].fov, false, pv[0].pose, pv[0].fov);
        if (MenuLayer(&q[n])) ex[n] = (XrCompositionLayerBaseHeader*)&q[n], n++;
        if (ToastLayer(&q[n])) ex[n] = (XrCompositionLayerBaseHeader*)&q[n], n++;   // on top
        EndXrFrame((XrCompositionLayerBaseHeader*)&proj, ex, n);
        g_monoFrames++;
        g_totMono++;
        return;
    }
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    g_toastInFrame = false;
    g_menuInFrame = false;
    bool ok = g_fs.shouldRender && CopyBackBuffer(sc, g_swap[2], nullptr, nullptr, true);
    if (ok) {
        // 3 m wide, 2.5 m in front of the recentered head, facing it, at eye level
        AcquireSRWLockExclusive(&g_lock);
        ApplyPendingRecenter();
        float yaw = g_refYaw;
        XrVector3f c = g_refPos;
        ReleaseSRWLockExclusive(&g_lock);
        float width = 3.0f * powf(1.1f, float(XrFlatZoom() + (frozen ? XrMenuZoom() - 5 : 0)));   // the menu's "Flat screen size" (+ "Menu size")
        quad.space = g_space;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage.swapchain = g_swap[2].h;
        quad.subImage.imageRect.extent = {int32_t(g_w), int32_t(g_h)};
        quad.pose.orientation = {0.f, sinf(yaw * 0.5f), 0.f, cosf(yaw * 0.5f)};
        quad.pose.position = {c.x - 2.5f * sinf(yaw), c.y, c.z - 2.5f * cosf(yaw)};
        quad.size = {width, width * g_h / g_w};
    }
    XrCompositionLayerQuad tq[2];
    const XrCompositionLayerBaseHeader* extra[3];
    uint32_t nx = 0;
    XrCompositionLayerProjectionView pv[2];
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    if (ok && frozen) {   // the last 3D picture underneath, the game's screen over it
        for (int i = 0; i < 2; i++) {
            pv[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            pv[i].pose = g_eyePose[i];
            pv[i].fov = g_eyeFov[i];
            pv[i].subImage.swapchain = g_swap[i].h;
            pv[i].subImage.imageRect.extent = {int32_t(g_ow), int32_t(g_oh)};
            if (g_plain && g_plainHave[0] && g_plainHave[1] && !g_keepShown) {
                pv[i].pose = g_plainPose[i];
                pv[i].fov = g_plainFov[i];
                pv[i].subImage.swapchain = g_plainSwap[i].h;
                pv[i].subImage.imageRect.extent = {int32_t(g_plainW), int32_t(g_plainH)};
            }
        }
        proj.space = g_space;
        proj.viewCount = 2;
        proj.views = pv;
        extra[nx++] = (XrCompositionLayerBaseHeader*)&quad;
    }
    if (ok && MenuLayer(&tq[0])) extra[nx++] = (XrCompositionLayerBaseHeader*)&tq[0];
    if (ok && ToastLayer(&tq[1])) extra[nx++] = (XrCompositionLayerBaseHeader*)&tq[1];   // on top
    EndXrFrame(ok ? (frozen ? (XrCompositionLayerBaseHeader*)&proj : (XrCompositionLayerBaseHeader*)&quad) : nullptr, extra, nx);
    g_monoFrames++;
    g_totMono++;
}

// half_rate: one headset frame per game frame instead of per pair. Each frame updates the eye
// just rendered and shows the other eye's previous image again (a projection view shows its
// swapchain's most recently released image); every view carries the pose it was rendered for,
// so the compositor reprojects each one on its own.
bool g_eyeKept[2];

// Half rate, the older eye was not moved (frame generation off, or this pair skipped): its picture as drawn, redrawn into
// its plain view turned to the new frame's head direction (see half_one_pose above)
void PlainTurnKept(const EyeRender& e)
{
    const int ke = 1 - e.eye;
    const EyeRender& f = g_lastDrawn[ke];
    Swap& s = g_swap[ke];
    if (!g_plain || !g_plainHave[ke] || !g_eyeKept[ke] || f.eye != ke || f.frameNo + 1 != e.frameNo || s.last < 0 ||
        s.last >= int(s.images.size()) || !OnePoseOn())
        return;
    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 1000);
    }
    g_alloc[slot]->Reset();
    g_list->Reset(g_alloc[slot], nullptr);
    XrPosef to{{e.wqx, e.wqy, e.wqz, e.wqw}, {f.rpx, f.rpy, f.rpz}};
    bool acq = PlainRecord(s.images[s.last].texture, ke, uint32_t(s.last), f, &to);
    if (GhCloseList(g_list, "half rate's older eye, plain view")) {   // GitHub #27
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck("half rate's older eye, plain view");
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    if (acq) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_plainSwap[ke].h, &ri);
    }
}

void SubmitStereoEye(IDXGISwapChain3* sc, const EyeRender& e)
{
    if (!g_frameBegun) {
        if (e.eye != 0 && !g_halfPace) {   // a pair must start with the left eye
            g_desync++;
            return;
        }
        if (!BeginXrFrame()) return;
    }
    bool rsDrawn = false, rsWarped = false;   // ReShade, half rate: whether the other eye got a new picture
    bool toast = e.eye == 1 || g_halfPace;
    if (toast) g_toastInFrame = g_menuInFrame = g_hudQuadInFrame = false;
    if (g_fs.shouldRender && CopyBackBuffer(sc, g_swap[e.eye], e.eye == 1 ? &e : nullptr, &e, toast)) {
        g_haveEye[e.eye] = true;
        g_eyeKept[e.eye] = true;
        // the compositor gets the raw tracked pose this frame was rendered for, so its
        // reprojection only corrects head motion since then (recentering is ours alone)
        g_eyePose[e.eye] = {{e.rqx, e.rqy, e.rqz, e.rqw}, {e.rpx, e.rpy, e.rpz}};
        g_eyeFov[e.eye] = {atanf(-e.tanL), atanf(e.tanR), atanf(e.tanU), atanf(-e.tanD)};
        // the left picture moved to this frame's moment (half rate: the other eye's, whichever it is)
        g_warpKPosOk = false;
        bool warped = (e.eye == 1 || g_halfPace) && g_afrWarp && WarpApply(e);
        rsDrawn = true, rsWarped = warped;
        // head move: the moved picture goes with the older eye's head position of this frame (orientation as drawn)
        if (g_halfPace && warped && g_warpKPosOk) g_eyePose[1 - e.eye].position = g_warpKPos;
        if (g_halfPace && !warped) PlainTurnKept(e);
        if (g_halfPace) g_lastDrawn[e.eye] = e;
    }
    if (e.eye == 0 && !g_halfPace) return;   // wait for the right eye
    WarpPlainLate();   // plain views: the left picture into its plain image if the warp did not do it
    if (g_halfPace && rsDrawn && !rsWarped) RsRefreshEye(1 - e.eye);   // ReShade: no picture twice (ghreshade.inc)
    WarpRelease();     // afr_warp: the left image, warped or not, before the frame is submitted

    XrCompositionLayerProjectionView pv[2];
    for (int i = 0; i < 2; i++) {
        pv[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        pv[i].pose = g_eyePose[i];
        pv[i].fov = g_eyeFov[i];
        pv[i].subImage.swapchain = g_swap[i].h;
        pv[i].subImage.imageRect.extent = {int32_t(g_ow), int32_t(g_oh)};
        if (g_plain && g_plainHave[0] && g_plainHave[1]) {   // the runtime's own view, exactly
            pv[i].pose = g_plainPose[i];
            pv[i].fov = g_plainFov[i];
            pv[i].subImage.swapchain = g_plainSwap[i].h;
            pv[i].subImage.imageRect.extent = {int32_t(g_plainW), int32_t(g_plainH)};
        }
    }
    XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    proj.space = g_space;
    proj.viewCount = 2;
    proj.views = pv;
    bool both = g_halfPace ? g_eyeKept[0] && g_eyeKept[1] : g_haveEye[0] && g_haveEye[1];
    if (both) g_stereoSinceMono = true, KeepRecord();   // (SubmitMono: a 3D menu with the camera stopped keeps this picture)
    g_keepShown = g_wasFrozen = false;
    // HUD panels, fixed in the cockpit relative to the recentered seat pose, facing the head
    XrCompositionLayerQuad quads[kPanels + 3];
    const XrCompositionLayerBaseHeader* extra[kPanels + 3];
    uint32_t nq = 0;
    AcquireSRWLockShared(&g_lock);
    float yaw = g_refYaw;
    XrVector3f c = g_refPos;
    ReleaseSRWLockShared(&g_lock);
    for (int i = 0; i < kPanels; i++) {
        if (!PanelOn(i) || !g_panelHave[i] || !g_panelW[i]) continue;
        XrCompositionLayerQuad& q = quads[nq];
        q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        q.space = g_space;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        if (g_fx.ok) q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;   // premultiplied
        q.subImage.swapchain = g_panelSwap[i].h;
        q.subImage.imageRect.extent = {int32_t(g_panelW[i]), int32_t(g_panelH[i])};
        PanelQuadPose(i, yaw, c, q.pose, q.size);
        extra[nq] = (XrCompositionLayerBaseHeader*)&q;
        nq++;
        shot::OnPanel(i, q, g_panelW[i], g_panelH[i]);
    }
    shot::OnEye(g_eyePose[1], g_eyeFov[1], g_fx.ok, g_eyePose[0], g_eyeFov[0]);
    if (HudQuadLayer(&quads[nq], yaw, c)) {   // 3D menu screen (under the mod's menu and messages)
        extra[nq] = (XrCompositionLayerBaseHeader*)&quads[nq];
        nq++;
    }
    if (MenuLayer(&quads[nq])) {
        extra[nq] = (XrCompositionLayerBaseHeader*)&quads[nq];
        nq++;
    }
    if (ToastLayer(&quads[nq])) {   // on top of everything
        extra[nq] = (XrCompositionLayerBaseHeader*)&quads[nq];
        nq++;
    }
    // trim preview: what a smaller trim will add, as a plain yellow layer behind the picture over the wider view - only
    // the ring the picture does not cover shows (not with plain views: those fill the whole view themselves)
    XrCompositionLayerProjection under{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView upv[2];
    bool useUnder = both && g_trimPrevOn && !(g_plain && g_plainHave[0] && g_plainHave[1]) && TrimUnderViews(upv);
    if (!g_trimPrevOn && g_trimSwap.h) TrimUnderDrop();
    if (useUnder) {
        under.space = g_space;
        under.viewCount = 2;
        under.views = upv;
    }
    EndXrFrame(both ? (XrCompositionLayerBaseHeader*)&proj : nullptr, extra, nq, useUnder ? (XrCompositionLayerBaseHeader*)&under : nullptr);
    g_pairs++;
    g_totPairs++;
}

// Live headset image size (FH4 port, 2026-12-04), on the present thread before anything of this frame is recorded: the eye
// swapchains, the HUD blend's targets, the plain views and the warp's pictures are made again at ow x oh. Waits for every
// list the mod sent so far; the old swapchains are destroyed 30 presents later (a frame in flight on the end thread may
// still name them). Until both eyes have a picture in the new ones, frames go without the 3D layer (a blink).
LONG g_trimLiveSeq;   // XrSetTrimLive calls: a headset resize after one keeps the untrimmed size it gave (2026-12-04)
bool g_trimFresh;   // XrSetTrimLive set the untrimmed size for the resize under way (camhook PausedResize)
// The trims are shares of the untrimmed picture: it scales with a new headset image size (not when a trim was just set
// live). XrHeadsetResize, and Init when VR restarted for a new size.
void HeadsetTrimFollow(UINT wasW, UINT wasH, UINT ow, UINT oh)
{
    static LONG seenTrimSeq;
    bool trimNew = g_trimLiveSeq != seenTrimSeq;
    seenTrimSeq = g_trimLiveSeq;
    if (!g_trimFresh && !trimNew) {
        if (g_fullW && wasW) g_fullW = UINT(double(g_fullW) * ow / wasW + 4) & ~7u;
        if (g_fullH && wasH) g_fullH = UINT(double(g_fullH) * oh / wasH + 4) & ~7u;
    }
}
// Before a headset size change that will need the VR restart (OpenXR Toolkit's timer slots): the headset says so for
// 3.5 s first, the picture still there (GrayHorizon 2026-12-16: "The user just gets a black screen out of nowhere"). Called by
// the size change itself, on its own thread (camhook LiveApply / the paused resize job), so the change waits for it.
void ToolkitRestartWarnIn(UINT ow, UINT oh)
{
    if (!g_sess || !g_xrEnabled || (ow == g_ow && oh == g_oh)) return;
    int imgs = int(g_swap[0].images.size() + g_swap[1].images.size()) * (g_plain ? 2 : 1) + 3;
    if (!ToolkitSlotsShort(imgs)) return;
    XrToastFor(5000, "Restarting VR to work around\nan OpenXR Toolkit bug");
    Log("xr: headset images %ux%u will need a VR restart (OpenXR Toolkit's timer slots) - the headset says so first, 3.5 s", ow, oh);
    Sleep(3500);
    g_restartWarnedAt = GetTickCount64();
}
bool XrHeadsetResize(UINT ow, UINT oh)
{
    if (!ow || !oh || !g_sess) return false;
    {   // the eyes and the plain views made again, and room for the trim underlay
        int imgs = int(g_swap[0].images.size() + g_swap[1].images.size()) * (g_plain ? 2 : 1) + 3;
        if (ToolkitSlotsShort(imgs)) {
            if (!g_xrRestartWanted)
                Log("xr: headset images %ux%u - OpenXR Toolkit's GPU timer slots would run out (%d of 512 used): VR restarts with a new session instead",
                    ow, oh, 12 + 8 * g_swapImagesMade);
            g_xrRestartWanted = true;
            return false;
        }
    }
    static ULONGLONG failAt;   // (a refused size: tried again after a second, not every frame - 5773 tries in one SteamVR log)
    static UINT failW, failH;
    if (failAt && ow == failW && oh == failH && GetTickCount64() - failAt < 1000) return false;
    UINT64 last = g_fenceNext - 1;
    if (last && g_fence->GetCompletedValue() < last) {
        g_fence->SetEventOnCompletion(last, g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 2000);
    }
    WarpRelease();   // a kept left image still acquired in the old swapchain
    Swap ne[2];
    bool remade = false;   // refused after an old eye image went first: the old size made again, and everything below redone for it
    for (int i = 0; i < 2; i++)
        if (!MakeSwapRoom(ne[i], &g_swap[i], ow, oh)) {
            for (int j = 0; j < 2; j++) {
                if (ne[j].h) p_xrDestroySwapchain(ne[j].h), ne[j] = Swap();
                if (!g_swap[j].h) {
                    remade = true;
                    if (!MakeSwap(g_swap[j], g_ow, g_oh)) Log("xr: eye %d's image could not be made again at %ux%u either", j, g_ow, g_oh);
                }
            }
            failAt = GetTickCount64(), failW = ow, failH = oh;
            Log("xr: headset images %ux%u could not be made - kept at %ux%u (nothing goes to the headset until the sizes match)", ow, oh,
                g_ow, g_oh);
            if (!remade) return false;
            ow = g_ow, oh = g_oh;
            break;
        }
    if (!remade) failAt = 0;
    UINT wasW = g_ow, wasH = g_oh;
    for (int i = 0; i < 2; i++) {
        if (!ne[i].h) continue;   // (remade: already in place)
        SwapRetire(g_swap[i].h);
        g_swap[i] = std::move(ne[i]);
    }
    // the trims are shares of the untrimmed picture: it scales with the new size (not when the trim was just set live -
    // XrSetTrimLive gave the untrimmed size for this resize)
    // (2026-12-04: g_trimFresh alone raced - camhook ended it a moment before this resize ran, and 40% trims made the
    // untrimmed size 1144x1512, so every later trim started from that. A trim set live since the last resize counts too.)
    HeadsetTrimFollow(wasW, wasH, ow, oh);
    g_ow = ow, g_oh = oh;
    // the HUD blend's render targets: one per eye image
    if (g_fx.eyeRtvHeap) {
        UINT nEye = UINT(g_swap[0].images.size() + g_swap[1].images.size());
        ID3D12DescriptorHeap* heap = nullptr;
        D3D12_DESCRIPTOR_HEAP_DESC eh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, nEye, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (nEye && SUCCEEDED(g_dev->CreateDescriptorHeap(&eh, IID_PPV_ARGS(&heap)))) {
            D3D12_RENDER_TARGET_VIEW_DESC rvd{};
            rvd.Format = g_fmt;
            rvd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
            UINT at = 0;
            for (int e = 0; e < 2; e++) {
                g_fx.eyeRtvBase[e] = at;
                for (auto& img : g_swap[e].images) {
                    D3D12_CPU_DESCRIPTOR_HANDLE r = heap->GetCPUDescriptorHandleForHeapStart();
                    r.ptr += SIZE_T(at++) * g_fx.rtvInc;
                    g_dev->CreateRenderTargetView(img.texture, &rvd, r);
                }
            }
            g_fx.eyeRtvHeap->Release();
            g_fx.eyeRtvHeap = heap;
        } else {
            g_fx.psoHud = nullptr;
            Log("xr: HUD layer blend: no targets for the new headset images - off");
        }
    }
    // plain views: made again at the next eye frame (their size follows the picture's pixels per tangent)
    if (g_plainSwap[0].h || g_plainSwap[1].h) {
        for (auto& ps : g_plainSwap) {
            SwapRetire(ps.h);
            ps = Swap();
        }
        if (g_plainRtvHeap) g_plainRtvHeap->Release(), g_plainRtvHeap = nullptr;
        if (g_plainSrvHeap) g_plainSrvHeap->Release(), g_plainSrvHeap = nullptr;
    }
    g_plainFailed = false;
    g_plainHave[0] = g_plainHave[1] = false;
    g_haveEye[0] = g_haveEye[1] = false;
    g_eyeKept[0] = g_eyeKept[1] = false;
    g_rsCleanHave[0] = g_rsCleanHave[1] = false;   // ReShade's clean copies: the old size
    {   // the paused 3D menu's kept pictures: the old size (KeepPush refused them - the new eye swapchains stayed empty)
        KeepPic* kp[3] = {&g_keep[0], &g_keep[1], &g_keepNow};
        for (KeepPic* k : kp) {
            for (auto& t : k->tex)
                if (t) t->Release(), t = nullptr;
            k->no = -1000;
        }
        g_keepSel = nullptr;
        g_keepShown = false;
        if (g_wasFrozen) Log("xr: headset images made again under a paused 3D menu - no 3D picture behind the menu until the camera runs");
    }
    WarpOutputResize();
    Log("xr: headset images %ux%u -> %ux%u (live) - VRAM %d MB", wasW, wasH, ow, oh, DxVramMB());
    return !remade;
}

// Half rate on / off live (the menu, FH4 port 2026-12-04). At the start of a present, between headset frames, once every
// list sent so far has finished. The warp keeps one eye's picture at full rate and both at half rate: its slots are made
// again (slot 1's descriptors set to null first - WarpInit set slot 0's only at full rate). Each eye starts over (a blink).
// Frame generation / the eye timing warp follow the ini as at start. Half rate's own size table and render scale then
// apply (camhook g_rateApply -> ResMenuApply).
volatile LONG g_halfReq = -1;
volatile bool g_paceFull;          // camhook asks for full rate (drone / 3D menu)
volatile LONG g_paceReq = -1;      // a change of g_paceFull to apply between headset frames
void ApplyPace(bool on, bool quiet)
{
    if (on == g_halfPace) return;
    Warp& w = g_warp;
    if (w.ok && w.heap && on) {
        auto at = [&](UINT i) { D3D12_CPU_DESCRIPTOR_HANDLE h = w.heap->GetCPUDescriptorHandleForHeapStart(); h.ptr += SIZE_T(i) * w.inc; return h; };
        auto srv = [&](DXGI_FORMAT f, UINT i) {
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = f;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sv.Texture2D.MipLevels = 1;
            g_dev->CreateShaderResourceView(nullptr, &sv, at(i));
        };
        const UINT b = 16;
        for (UINT z : {3u, 4u, 5u, 10u, 11u, 12u, 13u}) srv(g_fmt, b + z);
        srv(DXGI_FORMAT_R32G32B32A32_FLOAT, b + 6);
        srv(DXGI_FORMAT_R32G32B32A32_FLOAT, b + 14);
        srv(DXGI_FORMAT_R16G16_FLOAT, b + 9);
    }
    if (w.ok && !on) {   // slot 1 goes (GPU idle: the caller waited)
        if (w.src[1]) w.src[1]->Release(), w.src[1] = nullptr;
        if (w.depth[1]) w.depth[1]->Release(), w.depth[1] = nullptr;
    }
    g_halfPace = on;
    if (w.ok) {
        WarpOutputResize();
        if (w.ok) WarpRenderResize(w.rw, w.rh);
    }
    g_haveEye[0] = g_haveEye[1] = false;
    g_eyeKept[0] = g_eyeKept[1] = false;
    g_rsCleanHave[0] = g_rsCleanHave[1] = false;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    g_afrWarp = on ? GetPrivateProfileIntW(L"settings", L"frame_gen", 1, ini) != 0
                   : GetPrivateProfileIntW(L"settings", L"warp_off", 0, ini) == 0;
    XrPerfRestart("half rate changed");
    Log("xr: half rate %s (live%s)%s", on ? "ON - one stereo pair per two headset refreshes" : "off - full rate",
        quiet ? (on ? ": back from drone / menu" : ": drone / 3D menu, at the half-rate size") : "",
        on ? (g_afrWarp ? ", frame generation on" : ", frame generation off") : "");
}
void XrApplyHalfRate(bool on)
{
    if (on == g_halfRate) return;
    g_halfRate = on;
    ApplyPace(on && !g_paceFull, false);
}


}   // namespace

// the headset's session has the input focus: the player is in VR with this game (camhook WelcomeReady / LearnDoneReady -
// the desktop window's focus alone kept the welcome waiting, 2026-12-17: the game was not the foreground window)
bool XrHeadsetFocused() { return g_sess && g_state == XR_SESSION_STATE_FOCUSED; }

// frame timing hooks for dxhook's Present (see FtMark)
void XrFramePresentEnter() { FtPresentEnter(); }
void XrFrameMark(int b) { FtMark(b); }
void XrFramePresentReturn() { FtPresentReturn(); }

// The 5 s "frame timing" line: average ms per presented frame for each part of the presenting thread's loop.
void XrFrameTimingReport()
{
    LONG64 n = InterlockedExchange64(&g_ftFrames, 0);
    LONG64 s[FT_N];
    for (int i = 0; i < FT_N; i++) s[i] = InterlockedExchange64(&g_ftSum[i], 0);
    LONG64 waited = InterlockedExchange64(&g_ftWaited, 0), late = InterlockedExchange64(&g_ftLate, 0);
    LONG64 cyc = InterlockedExchange64(&g_ftGameCyc, 0), tsc = InterlockedExchange64(&g_ftGameTsc, 0);
    g_ftCpuMs = -1.f;
    if (n < 10) return;
    double k = 1000.0 / FtFreq() / double(n);   // QPC ticks -> ms per frame
    double ms[FT_N], total = 0;
    for (int i = 0; i < FT_N; i++) total += (ms[i] = double(s[i]) * k);
    double busy = tsc > 0 ? double(cyc) / double(tsc) : -1.0;
    if (busy > 1.0) busy = 1.0;
    g_ftCpuMs = busy >= 0 ? float(ms[FT_GAME] * busy + ms[FT_PRE] + ms[FT_XR] + ms[FT_END] + ms[FT_PRESENT]) : -1.f;
    char game[64];
    if (busy >= 0)
        snprintf(game, sizeof game, "game %.2f (CPU work %.2f, waiting %.2f)", ms[FT_GAME], ms[FT_GAME] * busy,
                 ms[FT_GAME] * (1.0 - busy));
    else
        snprintf(game, sizeof game, "game %.2f", ms[FT_GAME]);
    LONG64 endT = InterlockedExchange64(&g_endTicks, 0), endN = InterlockedExchange64(&g_endN, 0);
    char endTh[64] = "";
    if (g_endThread)
        snprintf(endTh, sizeof endTh, " (posted; %.2f on the wait thread)",
                 endN ? 1000.0 * double(endT) / FtFreq() / double(endN) : 0.0);
    Log("frame timing (5s, present thread %lu, ms per frame): %s | mod: before XR %.2f, frame cap %.2f, headset wait "
        "(xrWaitFrame) %.2f, begin+views %.2f, image wait %.2f, copy fence %.2f, copy/HUD/warp %.2f, xrEndFrame %.2f%s | "
        "monitor Present %.2f | total %.2f (%.1f fps) | headset wait over 1 ms on %.0f%% of frames, frame over 1.25 "
        "periods on %.0f%%",
        g_ftTid, game, ms[FT_PRE], ms[FT_CAP], ms[FT_WAIT], ms[FT_BEGIN], ms[FT_IMAGE], ms[FT_FENCE], ms[FT_XR], ms[FT_END],
        endTh, ms[FT_PRESENT], total, total > 0 ? 1000.0 / total : 0.0, 100.0 * double(waited) / double(n),
        100.0 * double(late) / double(n));
    LONG64 by[FT_N];
    for (int i = 0; i < FT_N; i++) by[i] = InterlockedExchange64(&g_ftLateBy[i], 0);
    if (late) {
        char list[256];
        int len = 0;
        for (int i = 0; i < FT_N; i++)
            if (by[i] && len < int(sizeof list) - 40)
                len += snprintf(list + len, sizeof list - len, "%s%s x%lld", len ? ", " : "", kFtName[i], by[i]);
        Log("late frames (5s): %lld of %lld, longest part: %s%s", late, n, list,
            g_ftLateLoggedAll >= 300 ? " (per-frame lines stopped at 300 this session)" : "");
    }
    g_ftLateLogged5s = 0;
}

bool XrSafeSizing(const wchar_t* ini)
{
    return GetPrivateProfileIntW(L"settings", L"safe_mode", 0, ini) != 0;
}

volatile bool g_osd = true;
volatile bool g_safeMode;
volatile bool g_halfRate;
// The rate in use (from FH4 2026-12-09, GrayHorizon: drone mode "does best with full frame rate"; the GPU has room there).
// g_halfRate is the rate chosen - its own size, render scale, learning mode, the readouts; g_halfPace is how frames go to
// the headset now (the submit, the warp's slots, ReShade). The same but while camhook asks for full rate
// (XrRequestFullPace): then full rate at the half-rate size, no resize, no toast.
volatile bool g_halfPace;
volatile bool g_afrWarp;

const bool kLiveDrives = true;   // learning mode's next drive applies at once (FH5 / FH6), not at a pause (FH3 / FH4)
// half_rate=auto (FH6 2026-11-30; all four mods the same since 2026-12-16 - GrayHorizon: "take the best of all 4 and get them
// all the exact same"). No half_rate line (or half_rate=auto) lets learning mode choose the rate per headset: its first
// drive checks whether full rate can fit (RateCheck) and the drives go on at the rate that does; a full-rate result is
// followed by a half-rate one (TuneTryHalf), so the summary can offer both. The choice is kept per headset
// ([headset_<id>] rate=half / full). A half_rate=0 or 1 the player set is never changed. Order: a learning plan in
// progress for this headset (its half=), the headset's kept choice, else kHalfRateDefault (FH6: the game alone takes 8-9 ms
// of CPU per frame on a 9950X3D, so full rate at 90 Hz - 5.6 ms a frame - is out of reach on any PC today; the others
// start at full rate). The result goes to [settings] half_rate_auto for GrayHorizon Settings.
// kHalfRateMove: a half_rate=0 / 1 from before this - FH3 / FH4 / FH5 shipped half_rate=0, and FH3 / FH4's learning mode
// wrote it itself - becomes auto once (half_rate_moved=1), its rate kept as the headset's own choice.
const bool kHalfRateDefault = true;
const bool kHalfRateMove = false;
bool g_halfRateAuto;
bool XrHalfRateFor(const wchar_t* ini, const wchar_t* id)
{
    wchar_t v[16];
    GetPrivateProfileStringW(L"settings", L"half_rate", L"auto", v, 16, ini);
    if (kHalfRateMove && id && id[0] && v[0] && _wcsicmp(v, L"auto") && !GetPrivateProfileIntW(L"settings", L"half_rate_moved", 0, ini)) {
        bool was = _wtoi(v) != 0;
        wchar_t sec[96];
        swprintf_s(sec, L"headset_%ls", id);
        WritePrivateProfileStringW(sec, L"rate", was ? L"half" : L"full", ini);
        WritePrivateProfileStringW(L"settings", L"half_rate", nullptr, ini);
        Log("config: half_rate=%d from before -> auto, kept as headset %ls's own rate", was ? 1 : 0, id);
        wcscpy_s(v, L"auto");
    }
    if (kHalfRateMove && id && id[0]) WritePrivateProfileStringW(L"settings", L"half_rate_moved", L"1", ini);
    g_halfRateAuto = !_wcsicmp(v, L"auto") || !v[0];
    if (!g_halfRateAuto) return _wtoi(v) != 0;
    bool half = kHalfRateDefault;
    const char* why = "the default";
    wchar_t hs[64], sec[96], r[16];
    GetPrivateProfileStringW(L"tune", L"headset", L"", hs, 64, ini);
    if (id && id[0] && GetPrivateProfileIntW(L"tune", L"step", 0, ini) >= 1 && !_wcsicmp(hs, id)) {
        half = GetPrivateProfileIntW(L"tune", L"half", 0, ini) != 0;
        why = "the learning drive planned";
    } else if (id && id[0]) {
        swprintf_s(sec, L"headset_%ls", id);
        GetPrivateProfileStringW(sec, L"rate", L"", r, 16, ini);
        if (!_wcsicmp(r, L"half")) half = true, why = "learning mode's choice for this headset";
        else if (!_wcsicmp(r, L"full")) half = false, why = "learning mode's choice for this headset";
    }
    WritePrivateProfileStringW(L"settings", L"half_rate_auto", half ? L"1" : L"0", ini);
    Log("config: half_rate auto -> %s (%s%s%ls)", half ? "half rate" : "full rate", why, id && id[0] ? ", headset " : "",
        id && id[0] ? id : L"");
    return half;
}

// Half rate keeps its own learned size, render scale and fit. A half-rate size used at full rate drops frames,
// and a 10 ms half-rate sample mixed into a full-rate fit aims high. A plan with no half= line is a full-rate plan.
const wchar_t* SuggestSec() { return g_halfRate ? L"suggest_half" : L"suggest"; }
const wchar_t* ResSlot(int mode)
{
    if (g_halfRate) return mode == 0 ? L"resolutions_canted_half" : L"resolutions_half";
    return mode == 0 ? L"resolutions_canted" : L"resolutions";
}
bool TuneHalfOk(const wchar_t* ini)
{
    return (GetPrivateProfileIntW(L"tune", L"half", 0, ini) != 0) == g_halfRate;
}
float EyesPerFrame() { return g_halfPace ? 1.f : 2.f; }   // full rate counts a pair; half rate counts one eye
// PerfTarget stays at half the refresh in half rate, so the ms budget stays one refresh. The pairs counter is one
// submit per refresh then, so the rate it should hit is twice that target.
float SubmitAim(float pairTarget) { return g_halfPace && pairTarget > 0.f ? pairTarget * 2.f : pairTarget; }
// What the readouts show: the stereo pairs the headset shows. With frame generation (half rate) one eye is rendered per
// refresh and the other generated, so every submit is a whole pair.
float PairsShown(float submits) { return submits; }   // (2026-11-16) frame generation: every submit shows a whole pair
// the headset's rate in shown pairs (PerfTarget is in rendered pairs: half the refresh with frame generation)
float TargetShown(float pairTarget) { return SubmitAim(pairTarget); }

bool XrSmoothOn() { return g_smoothOn; }   // (ghsmooth.inc)

void XrToastV(unsigned ms, const char* fmt, va_list ap)
{
    if (g_smoothOn) return;   // ghsmooth.inc: its warning stays, nothing over it
    char buf[700];
    GhVFmt(buf, sizeof(buf), fmt, ap);   // the translated format (ghlang.h)
    // A short notice no longer cuts off a long message still on screen (2026-12-06, GrayHorizon: learning mode's "Unpause to
    // continue" was replaced by the "Resolution ..., render scale ..." notice a second later): it goes on the line under
    // it, and the pair stays until both have had their time. A long one (5 s and up) replaces as before.
    static char s_long[700];        // the long message on screen
    static ULONGLONG s_longEnd;     // when its time is up
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_toastLock);
    if (ms >= 5000) {
        strcpy_s(s_long, buf);
        s_longEnd = now + ms;
        strcpy_s(g_toastText, buf);
        g_toastT = now, g_toastMs = ms;
    } else if (s_long[0] && now < s_longEnd && strlen(s_long) + 1 + strlen(buf) < sizeof(g_toastText)) {
        snprintf(g_toastText, sizeof(g_toastText), "%s\n%s", s_long, buf);
        ULONGLONG end = s_longEnd > now + ms ? s_longEnd : now + ms;
        g_toastT = now, g_toastMs = unsigned(end - now);
    } else {
        s_long[0] = 0;
        strcpy_s(g_toastText, buf);
        g_toastT = now, g_toastMs = ms;
    }
    g_toastVer++;
    ReleaseSRWLockExclusive(&g_toastLock);
}

void XrMenuSet(const char* text)
{
    AcquireSRWLockExclusive(&g_menuLock);
    if (strcmp(g_menuText, text)) {
        strcpy_s(g_menuText, text);
        g_menuVer++;
    }
    ReleaseSRWLockExclusive(&g_menuLock);
}

void XrToast(const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    XrToastV(2500, fmt, ap);
    va_end(ap);
}

void XrToastFor(unsigned ms, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    XrToastV(ms, fmt, ap);
    va_end(ap);
}

volatile bool g_xrEnabled;   // set by the F8 hotkey (camhook.cpp) or auto-start
volatile int g_hudMode = 1;
volatile float g_hudShift = 1.0f;   // gh6vr.ini hud_shift
volatile float g_hudDepth = 1.0f;
void XrPanelNudge(int i, float dx, float dy, float dw, float dh, float dpx, float dpy, float dpz, float dsize)
{
    if (i < 0 || i >= kPanels || !g_w || !g_h) return;
    PanelCfg c = g_panels[i];
    float fx = 1.f / float(g_w), fy = 1.f / float(g_h);
    c.x0 += dx * fx;
    c.x1 += (dx + dw) * fx;
    c.y0 += dy * fy;
    c.y1 += (dy + dh) * fy;
    if (c.x1 - c.x0 < 16 * fx || c.y1 - c.y0 < 16 * fy) return;
    // (an area may reach a little past the picture's edge - the top strip does on a wide picture, where the mod has
    // moved it toward the edge; the part outside is simply not there. Until 2026-10-09 such an area refused every
    // key here, also the ones that only move the element in the cockpit.)
    if ((dx != 0.f || dy != 0.f || dw != 0.f || dh != 0.f) && (c.x0 < -0.05f || c.y0 < -0.05f || c.x1 > 1.05f || c.y1 > 1.05f)) return;
    c.px += dpx;
    c.py += dpy;
    c.pz += dpz;
    c.width = fmaxf(0.03f, c.width + dsize);
    g_panels[i] = c;
}

void XrPanelShowAll() { g_panelMode = 0; g_speedoOff = false; g_speedoOn = false; }
void XrRequestScreenshot()
{
    shot::Request();
    // gh6vr.ini menu_shot=1: the menu on its own as well, if it is up (MenuRecord) - for pictures of it (off by default)
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    if (GetPrivateProfileIntW(L"settings", L"menu_shot", 0, ini)) InterlockedExchange(&g_menuShotReq, 1);
}

void XrRequestHudDump()
{
    InterlockedCompareExchange(&g_hudDumpReq, 1, 0);
    InterlockedCompareExchange(&g_eyeDumpReq, 1, 0);
}

void XrPanelDim(int i, float d)
{
    if (i < 0 || i >= kPanels) return;
    PanelCfg c = g_panels[i];
    if (!PanelAlwaysOn(c.name)) {
        return;   // only the always-on elements have one (the menu row says "always solid" / "none")
    }
    float v = fminf(1.f, fmaxf(0.f, c.dim + d));
    c.dim = floorf(v * 20.f + 0.5f) / 20.f;
    g_panels[i] = c;
}
void XrSetHidePanels(bool on) { g_hudHidePanels = on; }
const char* XrPanelName(int i) { return i >= 0 && i < kPanels ? g_panels[i].name : "?"; }
bool XrPanelEnabled(int i) { return i >= 0 && i < kPanels && g_panels[i].enabled; }
int XrPanelNext(int i) { return (i + 1) % kPanels; }
void LoadCarSpeedo();
void XrCarSpeedoReapply() { LoadCarSpeedo(); }   // camhook: calibration off (its "all panels on" cleared the quick toggle)
bool XrPanelToggle(int i)
{
    if (i < 0 || i >= kPanels) return false;
    if (i == 1) {   // Adjust HUD's On / off for the speedometer: the layout decides from now on, the quick toggle's saved
                    // state for this car goes (LoadCarSpeedo; 2026-12-13)
        g_speedoOn = g_speedoOff = false;
        if (CarIdExact(g_car)) {
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            WritePrivateProfileStringW(L"car_speedo", g_car, nullptr, ini);
        }
    }
    g_panels[i].enabled = !g_panels[i].enabled;
    return g_panels[i].enabled;
}

float XrScreenAspect() { return g_h ? float(g_w) / float(g_h) : 0.f; }

wchar_t g_launchHeadset[64], g_headsetNow[64], g_headsetRestart[64];

bool HeadsetMatch(const wchar_t* a, const wchar_t* b)
{
    float x[4], y[4];
    if (swscanf_s(a, L"L%f_R%f_U%f_D%f", &x[0], &x[1], &x[2], &x[3]) != 4) return false;
    if (swscanf_s(b, L"L%f_R%f_U%f_D%f", &y[0], &y[1], &y[2], &y[3]) != 4) return false;
    for (int i = 0; i < 4; i++)
        if (fabsf(x[i] - y[i]) > 1.5f) return false;
    return true;
}

// gh6vr.ini trim_top / trim_bottom (percent of the full canted picture's height, 0..40 each): that part of the
// picture is not drawn. The eye's frustum is cut there and the picture is that much lower, same sharpness.
// trim_inner / trim_outer (percent of its width, 0..40 each) do the same at the sides of each eye's picture: inner =
// the nose side (the left eye's right edge, the right eye's left edge), outer = the temple side. Per eye rather than
// left / right because the lenses' view is mirrored between the eyes.
// --- settings per headset ---------------------------------------------------------------------------
// [headset_<id>] in the ini: upscale_scale, trim_top, trim_bottom, trim_inner, trim_outer, foveated (and name) for one headset. A key that
// is there wins over [settings] while that headset is the one the game was started for.
wchar_t g_cfgHs[64];
bool XrTakeHeadsetSwitch() { return InterlockedExchange(&g_hsSwitch, 0) != 0; }
void XrCfgHeadset(const wchar_t* hs) { wcscpy_s(g_cfgHs, hs ? hs : L""); }
const wchar_t* XrCfgHs() { return g_cfgHs; }
bool XrResizeSettled() { return SwapGraveEmpty(); }   // (one live size change at a time: SwapGraveEmpty)
bool XrHsOwn(const wchar_t* ini, const wchar_t* key)
{
    if (!g_cfgHs[0]) return false;
    wchar_t sec[96], v[8];
    swprintf_s(sec, L"headset_%ls", g_cfgHs);
    return GetPrivateProfileStringW(sec, key, L"", v, 8, ini) > 0;
}
void XrHsString(const wchar_t* ini, const wchar_t* key, const wchar_t* def, wchar_t* out, unsigned n)
{
    out[0] = 0;
    if (g_cfgHs[0]) {
        wchar_t sec[96];
        swprintf_s(sec, L"headset_%ls", g_cfgHs);
        GetPrivateProfileStringW(sec, key, L"", out, n, ini);
    }
    if (!out[0]) GetPrivateProfileStringW(L"settings", key, def, out, n, ini);
}
// Half rate's learned render scale, on this headset only. A missing or out-of-range key leaves *sc as the full-rate
// scale. Do not read it through XrHsString: that falls through to [settings], and this key is not shared.
void XrHsHalfScale(const wchar_t* ini, float* sc)
{
    if (!g_halfRate || !g_cfgHs[0] || !sc) return;
    wchar_t sec[96], hv[16];
    swprintf_s(sec, L"headset_%ls", g_cfgHs);
    if (!GetPrivateProfileStringW(sec, L"upscale_scale_half", L"", hv, 16, ini)) return;
    float hs = float(_wtof(hv));
    if (hs < 0.33f || hs > 1.f) return;
    *sc = hs;
    Log("config: render scale %.2f from this headset's half-rate setting", *sc);
}
void XrHsWrite(const wchar_t* ini, const wchar_t* key, const wchar_t* value)
{
    wchar_t sec[96] = L"settings";
    if (XrHsOwn(ini, key)) swprintf_s(sec, L"headset_%ls", g_cfgHs);
    WritePrivateProfileStringW(sec, key, value, ini);
}
// ---- for the in-headset Resolution / Trim pages (FH4 port, 2026-12-04) ----
bool XrHsHalfScaleGet(const wchar_t* ini, float* sc)   // (no log: the live render scale reads it every second)
{
    if (!g_halfRate || !g_cfgHs[0] || !sc) return false;
    wchar_t sec[96], hv[16];
    swprintf_s(sec, L"headset_%ls", g_cfgHs);
    if (!GetPrivateProfileStringW(sec, L"upscale_scale_half", L"", hv, 16, ini)) return false;
    float hs = float(_wtof(hv));
    if (hs < 0.33f || hs > 1.f) return false;
    *sc = hs;
    return true;
}
bool XrEyeImageSize(unsigned* w, unsigned* h)
{
    if (!g_ow || !g_oh) return false;
    *w = g_ow, *h = g_oh;
    return true;
}
void XrFullNow(UINT* w, UINT* h) { *w = FullW(), *h = FullH(); }
void XrSetHeadsetResolution(const wchar_t* ini, const wchar_t* headset, int w, int h)
{
    wchar_t mode[32], v[32];
    swprintf_s(v, L"%dx%d", w, h);
    GetPrivateProfileStringW(L"settings", L"resolution", L"auto", mode, 32, ini);
    if (_wcsicmp(mode, L"auto")) {
        WritePrivateProfileStringW(L"settings", L"resolution", v, ini);
        return;
    }
    if (!headset || !headset[0]) return;
    bool canted = GetPrivateProfileIntW(L"settings", L"per_eye", 0, ini) != 0 && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0;
    const wchar_t* name = g_halfRate ? (canted ? L"resolutions_canted_half" : L"resolutions_half")
                                     : (canted ? L"resolutions_canted" : L"resolutions");
    std::vector<wchar_t> secBuf(4096);
    DWORD n = GetPrivateProfileSectionW(name, secBuf.data(), 4096, ini);
    for (const wchar_t* p = secBuf.data(); n && *p; p += wcslen(p) + 1) {
        const wchar_t* eq = wcschr(p, L'=');
        if (!eq || *p == L';') continue;
        wchar_t key[64];
        size_t kl = size_t(eq - p) < 63 ? size_t(eq - p) : 63;
        wcsncpy_s(key, p, kl);
        while (kl && key[kl - 1] == L' ') key[--kl] = 0;
        if (HeadsetMatch(key, headset)) {
            WritePrivateProfileStringW(name, key, v, ini);
            return;
        }
    }
    WritePrivateProfileStringW(name, headset, v, ini);
}
bool XrToastShowing()   // a message is on screen now (a short notice waits instead of cutting it off)
{
    AcquireSRWLockShared(&g_toastLock);
    bool on = g_toastText[0] && GetTickCount64() - g_toastT < g_toastMs;
    ReleaseSRWLockShared(&g_toastLock);
    return on;
}
// live trim (the menu): the trims and the untrimmed size, right before the resize that brings them (camhook)
void XrRequestHalfRate(bool on) { InterlockedExchange(&g_halfReq, on ? 1 : 0); }
void XrRequestFullPace(bool on)
{
    static int last = -1;
    if (int(on) == last) return;
    last = int(on);
    InterlockedExchange(&g_paceReq, on ? 1 : 0);
}
// Trim preview (GrayHorizon 2026-12-04): while the Trim page is open, the trims set there show at once as black edges in the
// eye images - no resize until Apply (or the menu closes). A trim is a straight slice of the untrimmed picture (its share
// of the untrimmed span, in the picture's own plane), so the strip a larger trim takes away is exact: rows / columns of the
// image now. A smaller trim shows more, which is not drawn yet: a thin line at that edge says "more here after Apply".
void XrSetTrimPreview(bool on, const float* t)
{
    if (t) memcpy(g_trimPrev, t, sizeof(g_trimPrev));
    InterlockedExchange(&g_trimPrevOn, on ? 1 : 0);
}
void TrimPreviewRecord(int e, UINT idx)
{
    float cur[4] = {g_trimTop, g_trimBot, g_trimIn, g_trimOut}, want[4];
    memcpy(want, g_trimPrev, sizeof(want));
    float ht = 1.f - cur[0] - cur[1], wt = 1.f - cur[2] - cur[3];
    if (ht <= 0.05f || wt <= 0.05f) return;
    LONG W = LONG(g_ow), H = LONG(g_oh);
    LONG line = (std::max)(LONG(8), H / 70);   // (H / 400 was hardly seen at the picture's edge, 12-04)
    // the edges, in this eye's image: top, bottom, then the nose side (the left eye's right edge, the right eye's left
    // edge) and the outer side
    D3D12_RECT cut[4], more[4];
    UINT nc = 0, nm = 0;
    for (int i = 0; i < 4; i++) {
        float d = want[i] - cur[i];
        if (fabsf(d) < 0.004f) continue;
        bool vert = i < 2;
        LONG len = vert ? H : W;
        LONG px = LONG(fabsf(d) / (vert ? ht : wt) * float(len) + 0.5f);
        if (d < 0.f) continue;             // (more after Apply: the yellow layer behind the picture shows it - TrimUnderViews)
        px = (std::min)(px, len / 2);
        bool low;                          // the strip at the image's low side (top / left)
        if (i == 0) low = true;
        else if (i == 1) low = false;
        else if (i == 2) low = e != 0;     // nose side: the left eye's right edge, the right eye's left edge
        else low = e == 0;                 // outer side
        D3D12_RECT r = vert ? (low ? D3D12_RECT{0, 0, W, px} : D3D12_RECT{0, H - px, W, H})
                            : (low ? D3D12_RECT{0, 0, px, H} : D3D12_RECT{W - px, 0, W, H});
        if (d > 0.f) cut[nc++] = r;
        else more[nm++] = r;
    }
    if (!nc && !nm) return;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_fx.eyeRtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += SIZE_T(g_fx.eyeRtvBase[e] + idx) * g_fx.rtvInc;
    const float black[4] = {0.55f, 0.45f, 0.05f, 1.f}, mark[4] = {0.9f, 0.75f, 0.1f, 1.f};   // (12-04: the cut strips yellow - seen on a dark scene too)
    if (nc) g_list->ClearRenderTargetView(rtv, black, nc, cut);
    if (nm) g_list->ClearRenderTargetView(rtv, mark, nm, more);
}
void XrSetTrimLive(float top, float bottom, float inner, float outer, UINT fullW, UINT fullH)
{
    g_trimTop = top, g_trimBot = bottom, g_trimIn = inner, g_trimOut = outer;
    g_trimLiveSeq++;
    g_fullH = top > 0.f || bottom > 0.f ? fullH : 0;
    g_fullW = inner > 0.f || outer > 0.f ? fullW : 0;
    g_trimFresh = true;
    Log("xr: trim top %.0f%%, bottom %.0f%%, nose side %.0f%%, outer %.0f%% (live; untrimmed %ux%u)", top * 100.f, bottom * 100.f,
        inner * 100.f, outer * 100.f, fullW, fullH);
}
void XrTrimFreshEnd() { g_trimFresh = false; }
void XrHsLog(const wchar_t* ini)
{
    if (!g_cfgHs[0]) return;
    wchar_t sec[96], name[64], sc[16], tt[16], tb[16], ti[16], to[16], fv[8];
    swprintf_s(sec, L"headset_%ls", g_cfgHs);
    GetPrivateProfileStringW(sec, L"name", L"", name, 64, ini);
    XrHsString(ini, L"upscale_scale", L"0.67", sc, 16);
    XrHsString(ini, L"trim_top", L"0", tt, 16);
    XrHsString(ini, L"trim_bottom", L"0", tb, 16);
    XrHsString(ini, L"trim_inner", L"0", ti, 16);
    XrHsString(ini, L"trim_outer", L"0", to, 16);
    XrHsString(ini, L"foveated", L"0", fv, 8);
    Log("config: headset %ls%ls%ls%ls: scale %ls (%s), trim %ls / %ls (%s), side trim %ls / %ls (%s), foveated %ls (%s)", g_cfgHs,
        name[0] ? L" \"" : L"", name, name[0] ? L"\"" : L"", sc, XrHsOwn(ini, L"upscale_scale") ? "its own" : "shared", tt, tb,
        XrHsOwn(ini, L"trim_top") || XrHsOwn(ini, L"trim_bottom") ? "its own" : "shared", ti, to,
        XrHsOwn(ini, L"trim_inner") || XrHsOwn(ini, L"trim_outer") ? "its own" : "shared", fv, XrHsOwn(ini, L"foveated") ? "its own" : "shared");
}

// A headset's 100% size in one per-eye mode (0 canted, 1 off-center, 2 both eyes), from [full_sizes] (written in VR).
bool XrFullSize(const wchar_t* ini, const wchar_t* id, int mode, int* w, int* h)
{
    static const wchar_t* tag[3] = {L"canted ", L"off-center ", L"both eyes "};
    wchar_t v[128];
    if (!id || !id[0] || mode < 0 || mode > 2 || !GetPrivateProfileStringW(L"full_sizes", id, L"", v, 128, ini)) return false;
    const wchar_t* p = wcsstr(v, tag[mode]);
    return p && swscanf_s(p + wcslen(tag[mode]), L"%dx%d", w, h) == 2 && *w >= 64 && *h >= 64;
}

// Automatic's render scales with an upscaler: 67% is DLSS Quality, where it starts; 50% the lowest it goes before the size
// comes down; above 67% only once the size is full and the GPU still has room, up to 100% (DLAA, the upscaler as
// anti-aliasing only). (GrayHorizon's 5090 had room left at the full size and 67%, 2026-10-23.)
constexpr float kScaleMin = 0.5f, kScaleMax = 0.67f, kScaleTop = 1.f;

// DLSS or FSR at the next start, as camhook decides it (DLSS only on an NVIDIA RTX card; none in safe mode)
bool XrUpscalerOn(const wchar_t* ini)
{
    if (GetPrivateProfileIntW(L"settings", L"safe_mode", 0, ini)) return false;
    wchar_t up[16], card[128];
    GetPrivateProfileStringW(L"settings", L"upscale", L"off", up, 16, ini);
    if (!_wcsicmp(up, L"fsr")) return true;
    if (_wcsicmp(up, L"dlss")) return false;
    GetPrivateProfileStringW(L"settings", L"gpu_card", L"", card, 128, ini);
    return !card[0] || wcsstr(card, L"RTX") != nullptr;
}

// resolution=auto for a headset the tables do not have, in the per-eye mode the ini chooses now: the size the mod measured
// on the last drive with this headset in this mode ([suggest]: its suggestion, or with none the size it was measured at,
// which was about right), never past the full size. Without one: the full size at the ini's scale, brought to the
// graphics card. Since learning mode (2026-10-23) this sizes only learning mode's drives (XrStartPlan): a headset with a
// size of its own never gets here.
// (Before [full_sizes] this was auto_detected, the last session's mode only: a mode changed in between started in the
// old mode's shape.) how: what it was, for the log.
// With DLSS or FSR it picks the render scale too (scale; 0 = the upscale_scale setting): the full size, and the scale
// that renders as many pixels as 67% of the card's size would, 50% at the least - only then does the size come down
// (2026-10-22: a sharper picture for the same work). The measured size and scale come from PerfSuggest.
bool XrAutoFull(const wchar_t* ini, const wchar_t* id, int* w, int* h, const char** how, float* scale)
{
    bool upOn = XrUpscalerOn(ini);
    if (scale) *scale = 0.f;
    static const char* names[3][2] = {{"canted mode, sized for the graphics card", "canted mode, measured on the last drive"},
                                      {"off-center mode, sized for the graphics card", "off-center mode, measured on the last drive"},
                                      {"both-eyes mode, sized for the graphics card", "both-eyes mode, measured on the last drive"}};
    int mode = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) == 0 || XrSafeSizing(ini) ? 2
               : GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0 ? 0 : 1;
    int fw = 0, fh = 0;
    if (!XrFullSize(ini, id, mode, &fw, &fh)) return false;
    {   // "Tune for my PC": the planned size and render scale of the drive it is on (TuneTick)
        wchar_t th[64], tm[8], ts[40], tc[16];
        int step = int(GetPrivateProfileIntW(L"tune", L"step", 0, ini)), tw = 0, tt = 0;
        GetPrivateProfileStringW(L"tune", L"headset", L"", th, 64, ini);
        GetPrivateProfileStringW(L"tune", L"mode", L"", tm, 8, ini);
        GetPrivateProfileStringW(L"tune", L"size", L"", ts, 40, ini);
        GetPrivateProfileStringW(L"tune", L"scale", L"", tc, 16, ini);
        if (step >= 1 && TuneHalfOk(ini) && !_wcsicmp(th, id) && tm[0] && _wtoi(tm) == mode && swscanf_s(ts, L"%dx%d", &tw, &tt) == 2 && tw >= 320 && tt >= 320) {
            if (tw > fw || tt > fh) tw = fw, tt = fh;
            *w = tw, *h = tt;
            float f = float(_wtof(tc));
            if (upOn && scale && f >= 0.33f && f <= 1.f) *scale = f;
            static char t[64];
            snprintf(t, sizeof t, "tuning, drive %d", step);
            if (how) *how = t;
            return true;
        }
    }
    {
        wchar_t sh[64], sm[8], sz[40], fr[40];
        GetPrivateProfileStringW(SuggestSec(), L"headset", L"", sh, 64, ini);
        GetPrivateProfileStringW(SuggestSec(), L"mode", L"", sm, 8, ini);
        GetPrivateProfileStringW(SuggestSec(), L"size", L"", sz, 40, ini);
        GetPrivateProfileStringW(SuggestSec(), L"from", L"", fr, 40, ini);
        int mw = 0, mh = 0;
        if (!_wcsicmp(sh, id) && sm[0] >= L'0' && sm[0] <= L'2' && _wtoi(sm) == mode &&
            (swscanf_s(sz, L"%dx%d", &mw, &mh) == 2 || swscanf_s(fr, L"%dx%d", &mw, &mh) == 2) && mw >= 320 && mh >= 320) {
            if (mw > fw || mh > fh) mw = fw, mh = fh;   // never past the full size
            *w = mw, *h = mh;
            if (upOn && scale) {   // its render scale: the suggested one, or with no suggestion the one it was measured at
                wchar_t v[16];
                GetPrivateProfileStringW(SuggestSec(), sz[0] ? L"scale" : L"from_scale", L"", v, 16, ini);
                float f = float(_wtof(v));
                if (f >= 0.33f && f <= 1.f) *scale = f;
            }
            if (how) *how = names[mode][1];
            return true;
        }
    }
    wchar_t b[32];
    GetPrivateProfileStringW(L"settings", L"scale", L"1.0", b, 32, ini);
    float sc = float(_wtof(b));
    if (sc < 0.25f || sc > 3.f) sc = 1.f;
    if (upOn && scale) {   // the full size; the card's share goes into the render scale
        float r = kScaleMax * XrGpuSide(ini, fw, fh) * sc, side = 1.f, rs = r;
        if (r < kScaleMin) rs = kScaleMin, side = r / kScaleMin;
        if (rs > kScaleMax) rs = kScaleMax;
        *w = int(float(fw) * side + 0.5f) & ~1, *h = int(float(fh) * side + 0.5f) & ~1;
        *scale = floorf(rs * 100.f + 0.5f) / 100.f;
        if (how) *how = names[mode][0];
        return true;
    }
    *w = int(float(fw) * sc + 0.5f) & ~1, *h = int(float(fh) * sc + 0.5f) & ~1;
    XrGpuScale(ini, w, h);
    if (how) *how = names[mode][0];
    return true;
}

// A size in the wrong shape for this per-eye mode - a monitor's 2560x1440, or another mode's width (an off-center
// 6448x5984 in canted mode, GrayHorizon's FH4 ini, 2026-10-23): its height is kept (what people mean by "1440"), the width comes
// from the headset's full size in this mode ([full_sizes], written in VR). Within 5% of that shape, with the full size not
// known yet, or in safe mode it is left as it is. what: where the size came from, for the log.
bool XrShapeByHeight(const wchar_t* ini, const wchar_t* id, int* w, int* h, const char* what)
{
    if (*w <= 0 || *h <= 0 || !id || !id[0] || XrSafeSizing(ini)) return false;
    int mode = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) == 0 ? 2 : GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0 ? 0 : 1;
    int fw = 0, fh = 0;
    if (!XrFullSize(ini, id, mode, &fw, &fh)) return false;
    double shape = double(fw) / double(fh), now = double(*w) / double(*h);
    if (fabs(now / shape - 1.0) <= 0.05) return false;
    static const char* names[3] = {"canted", "off-center", "both-eyes"};
    int nw = (int(double(*h) * shape) + 4) & ~7;
    Log("config: %s %dx%d is not this headset's shape in %s mode (%.2f wide for 1 tall) - using %dx%d, the same height, and "
        "saving it", what, *w, *h, names[mode], shape, nw, *h);
    *w = nw;
    return true;
}

// resolution=WIDTHxHEIGHT typed by hand: the headset's shape for the per-eye mode with the height kept (XrShapeByHeight),
// written back so the ini and GrayHorizon Settings show the size used. (A player typed 2560x1440, 2026-10-22.)
void XrFixShape(const wchar_t* ini, int* w, int* h)
{
    if (!XrShapeByHeight(ini, g_cfgHs, w, h, "resolution")) return;
    wchar_t v[32];
    swprintf_s(v, L"%dx%d", *w, *h);
    WritePrivateProfileStringW(L"settings", L"resolution", v, ini);
}

int XrTrimHeight(const wchar_t* ini, int h)
{
    g_trimTop = g_trimBot = 0.f;
    g_fullH = 0;
    bool canted = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) != 0 && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0
                  && !XrSafeSizing(ini);
    wchar_t a[32], b[32];
    XrHsString(ini, L"trim_top", L"0", a, 32);      // per headset, else [settings]
    XrHsString(ini, L"trim_bottom", L"0", b, 32);
    float t = float(_wtof(a)) / 100.f, bo = float(_wtof(b)) / 100.f;
    if (!(t > 0.f)) t = 0.f;
    if (!(bo > 0.f)) bo = 0.f;
    if (t > 0.4f) t = 0.4f;
    if (bo > 0.4f) bo = 0.4f;
    if (!canted || (t == 0.f && bo == 0.f) || h <= 0) {
        if ((t > 0.f || bo > 0.f) && !canted) Log("config: trim_top / trim_bottom need canted per-eye rendering - not used");
        return h;
    }
    g_trimTop = t, g_trimBot = bo;
    g_fullH = UINT((h + 4) & ~7);
    int nh = int(float(h) * (1.f - t - bo) + 0.5f);
    Log("config: trim top %.1f%%, bottom %.1f%%: picture height %d -> %d (%.0f%% of the pixels)", t * 100.f, bo * 100.f, h, nh,
        100.f * (1.f - t - bo));
    return nh;
}

void XrTrim(float* top, float* bottom) { *top = g_trimTop, *bottom = g_trimBot; }

// trim_inner / trim_outer: the same for the sides of each eye's picture (nose side / temple side). The width is cut by
// both shares; the eye's frustum loses that much of its width at each side (XrBeginEyeFrame), so the picture is no
// longer centred on the canted axis.
int XrTrimWidth(const wchar_t* ini, int w)
{
    g_trimIn = g_trimOut = 0.f;
    g_fullW = 0;
    bool canted = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) != 0 && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0
                  && !XrSafeSizing(ini);
    wchar_t a[32], b[32];
    XrHsString(ini, L"trim_inner", L"0", a, 32);    // per headset, else [settings]
    XrHsString(ini, L"trim_outer", L"0", b, 32);
    float in = float(_wtof(a)) / 100.f, out = float(_wtof(b)) / 100.f;
    if (!(in > 0.f)) in = 0.f;
    if (!(out > 0.f)) out = 0.f;
    if (in > 0.4f) in = 0.4f;
    if (out > 0.4f) out = 0.4f;
    if (!canted || (in == 0.f && out == 0.f) || w <= 0) {
        if ((in > 0.f || out > 0.f) && !canted) Log("config: trim_inner / trim_outer need canted per-eye rendering - not used");
        return w;
    }
    g_trimIn = in, g_trimOut = out;
    g_fullW = UINT((w + 4) & ~7);
    int nw = int(float(w) * (1.f - in - out) + 0.5f);
    Log("config: side trim inner (nose side) %.1f%%, outer %.1f%%: picture width %d -> %d (%.0f%% of the pixels)", in * 100.f,
        out * 100.f, w, nw, 100.f * (1.f - in - out));
    return nw;
}

void XrTrimSides(float* inner, float* outer) { *inner = g_trimIn, *outer = g_trimOut; }

// gh6vr.ini [resolutions]: fingerprint=WxH
bool LookupResolution(const wchar_t* ini, const wchar_t* headset, int* w, int* h)
{
    if (!headset[0]) return false;
    // canted per-eye images have their own shape (taller than wide): [resolutions_canted] first.
    // Read from the ini here - this runs before the settings are loaded.
    bool canted = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) != 0 && GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0;
    // Half rate looks only in its own table. resolutions_half also has '_' at [11], so it cannot share the canted
    // test below, and a half-rate start must not fall back to the full-rate size.
    const wchar_t* slot[2];
    int nslot;
    if (g_halfRate) {
        slot[0] = canted ? L"resolutions_canted_half" : L"resolutions_half";
        nslot = 1;
    } else {
        slot[0] = L"resolutions_canted";
        slot[1] = L"resolutions";
        nslot = 2;
    }
    for (int si = 0; si < nslot; si++) {
        const wchar_t* name = slot[si];
        if (!g_halfRate && !canted && name[11] == L'_') continue;
        // canted mode: a [resolutions] entry has another mode's shape. Once [full_sizes] has this headset's canted size,
        // auto uses that instead (XrAutoFull), and GrayHorizon Settings' Automatic means automatic.
        int cw = 0, ch = 0;
        if (!g_halfRate && canted && name[11] != L'_' && XrFullSize(ini, headset, 0, &cw, &ch)) continue;
        std::vector<wchar_t> secBuf(4096);   // (not on the stack: also runs on the game's Present thread)
        const wchar_t* sec = secBuf.data();
        DWORD n = GetPrivateProfileSectionW(name, secBuf.data(), 4096, ini);
        for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
            const wchar_t* eq = wcschr(p, L'=');
            if (!eq || *p == L';') continue;
            wchar_t key[64];
            size_t kl = size_t(eq - p) < 63 ? size_t(eq - p) : 63;
            wcsncpy_s(key, p, kl);
            while (kl && key[kl - 1] == L' ') key[--kl] = 0;
            if (HeadsetMatch(key, headset) && swscanf_s(eq + 1, L" %dx%d", w, h) == 2) {
                // the wrong shape for this mode (another mode's width, a monitor's size): the height kept, and saved
                if (XrShapeByHeight(ini, headset, w, h, "the size")) {
                    wchar_t v[32];
                    swprintf_s(v, L"%dx%d", *w, *h);
                    WritePrivateProfileStringW(name, key, v, ini);
                }
                return true;
            }
        }
    }
    return false;
}

// ---- learning mode (2026-10-23, in place of Automatic) ----
// At every start with resolution=auto, before the size is picked (camhook):
//   a size of the headset's own for this per-eye mode ([resolutions(_canted)], learned or set with the slider): that size,
//   which the mod never changes by itself;
//   none, and the headset's sizes not known yet (never in VR with this version, or a headset not seen before): a setup
//   start - a safe first size, VR measures the headset, and the headset keeps saying to restart (XrSetupNagTick);
//   none, the sizes known: learning mode - TuneTick's planned drives, started here by itself when it is not on already.
// So a new install learns by itself, and so does a new headset, a swapped Pimax module or another per-eye mode. (GrayHorizon:
// Automatic, Manual and the game's own setting were three things to explain; some players try a thing only once, so the
// first start has to tell them to restart.)
bool g_setupStart;
std::wstring TuneFullDrives(const wchar_t* ini, const wchar_t* id, int mode);
void TuneSeedHalf(const wchar_t* ini, const wchar_t* id, int mode, const std::wstring& drives);
void XrStartPlan(const wchar_t* ini, const wchar_t* id)
{
    if (XrSafeSizing(ini)) return;
    int tw = 0, th = 0, fw = 0, fh = 0;
    if (id && id[0] && LookupResolution(ini, id, &tw, &th)) return;
    int mode = GetPrivateProfileIntW(L"settings", L"per_eye", 1, ini) == 0 ? 2 : GetPrivateProfileIntW(L"settings", L"canted", 0, ini) != 0 ? 0 : 1;
    if (!id || !id[0] || !XrFullSize(ini, id, mode, &fw, &fh)) {
        g_setupStart = true;
        Log("learning mode: setup start - this headset's sizes are not known yet; VR measures them, then learning mode starts in the game");
        return;
    }
    wchar_t hs[64], md[8], verdict[16];
    int step = int(GetPrivateProfileIntW(L"tune", L"step", 0, ini));
    GetPrivateProfileStringW(L"tune", L"headset", L"", hs, 64, ini);
    GetPrivateProfileStringW(L"tune", L"mode", L"", md, 8, ini);
    bool same = !_wcsicmp(hs, id) && md[0] && _wtoi(md) == mode;
    if (step >= 1 && same && TuneHalfOk(ini)) {
        // a half-rate run GrayHorizon Settings started: built on full rate before its first drive, as one started here
        if (g_halfRate && step == 1 && !GetPrivateProfileIntW(L"tune", L"seeded", 0, ini))
            TuneSeedHalf(ini, id, mode, TuneFullDrives(ini, id, mode));
        Log("learning mode: drive %d of %d%s", step, int(GetPrivateProfileIntW(L"tune", L"max", 3, ini)),
            g_halfRate ? " at half rate" : "");
        return;
    }
    // Nothing to learn from when GPU monitoring is off. A plan already in progress still runs (above) and stops
    // itself once three minutes pass with no reading. A plan that already stopped that way is not started again;
    // GrayHorizon Settings' Start learning mode clears [tune], so a retry still works.
    if (GetPrivateProfileIntW(L"settings", L"gpu_monitor", 1, ini) == 0) {
        Log("learning mode: not started - gpu_monitor=0, so there is no GPU load to learn from");
        return;
    }
    GetPrivateProfileStringW(L"tune", L"verdict", L"", verdict, 16, ini);
    if (same && TuneHalfOk(ini) && !_wcsicmp(verdict, L"nogpu")) {
        Log("learning mode: not started again - the last drive had no GPU reading (start it from GrayHorizon Settings to retry)");
        return;
    }
    if (step >= 1 && same)
        Log("learning mode: not continuing the %s-rate plan", g_halfRate ? "full" : "half");
    std::wstring full = g_halfRate ? TuneFullDrives(ini, id, mode) : std::wstring();   // (before [tune] goes)
    wchar_t m[8];
    swprintf_s(m, L"%d", mode);
    WritePrivateProfileStringW(L"tune", nullptr, nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"step", L"1", ini);
    WritePrivateProfileStringW(L"tune", L"max", L"3", ini);
    WritePrivateProfileStringW(L"tune", L"headset", id, ini);
    WritePrivateProfileStringW(L"tune", L"mode", m, ini);
    WritePrivateProfileStringW(L"tune", L"half", g_halfRate ? L"1" : L"0", ini);
    if (g_halfRate) TuneSeedHalf(ini, id, mode, full);
    Log("learning mode: starts by itself - headset %ls has no size of its own in this per-eye mode; drive 1 of %d%s", id,
        int(GetPrivateProfileIntW(L"tune", L"max", 3, ini)), g_halfRate ? " at half rate" : "");
}

// The setup start's message: for a minute from the start of VR, and again for a minute each time the driving scene comes
// back after a menu; shown afresh every 5 s, so no other message pushes it away for long.
volatile ULONGLONG g_nagFrom;
void XrSetupNagStart() { if (g_setupStart) g_nagFrom = GetTickCount64(); }
void XrSetupNagScene(const char* scene) { if (g_setupStart && scene && !strcmp(scene, "Hud")) g_nagFrom = GetTickCount64(); }
// The setup start ends once VR has measured the headset (2026-12-04, live sizes): no restart - camhook starts learning
// mode in the game (XrTuneStartLive), from the safe first size that runs now.
bool XrSetupStartNow() { return g_setupStart; }
void XrToolkitRestartWarn(UINT ow, UINT oh) { ToolkitRestartWarnIn(ow, oh); }
bool XrSetupStartEnd()
{
    if (!g_setupStart || !g_headsetNow[0]) return false;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int mode = !g_perEye ? 2 : g_canted ? 0 : 1, fw = 0, fh = 0;
    if (!XrFullSize(ini, g_headsetNow, mode, &fw, &fh)) return false;
    g_setupStart = false;
    {   // the rate for this headset, now that it is known (an old half_rate moves to auto here - GrayHorizon 2026-12-16, after
        // Settings' reset of the learned sizes: half_rate=1 stayed and learning mode would have learned half rate only)
        bool h = XrHalfRateFor(ini, g_headsetNow) && !g_safeMode;
        if (h != bool(g_halfRate)) {
            XrRequestHalfRate(h);
            Log("learning mode: %s for headset %ls before learning starts", h ? "half rate" : "full rate", g_headsetNow);
        }
    }
    g_nagFrom = 0;
    Log("learning mode: setup start over - headset %ls measured (%dx%d full size); no restart, learning mode starts in the game", g_headsetNow, fw, fh);
    return true;
}
void XrSetupNagTick()
{
    if (!g_setupStart || !g_nagFrom) return;
    static ULONGLONG last;
    ULONGLONG now = GetTickCount64();
    // (GrayHorizon 2026-12-16: no restart is needed now - the setup ends a moment into VR. The message only when it has not
    // ended 30 s in: the headset could not be measured, and a restart is the way on)
    if (now - g_nagFrom < 30000 || now - g_nagFrom > 90000 || now - last < 5000) return;
    last = now;
    XrToastFor(6000, "GrayHorizon is set up for this headset.\nRestart the game now:\nlearning mode starts then.");
}

// --- headset probe at launch ---------------------------------------------------------------------
// resolution=auto needs the headset before the game reads its settings, i.e. inside DllMain, where
// the OpenXR runtime cannot be started (loader lock). A helper process does it: rundll32 loads this
// DLL (no hooks there, see DllMain) and calls FhvrProbe, which asks the runtime for the recommended
// per-eye image size - no session needed for that - and leaves it in the ini as [probe] result.
// The field of view (the headset fingerprint) is only known in a session; the image SHAPE is enough
// to pick among the headsets seen before ([headsets] fingerprint=WxH, written in VR).
bool XrProbeHeadset(unsigned* w, unsigned* h)
{
    wchar_t ini[MAX_PATH], dll[MAX_PATH], sys[MAX_PATH], cmd[2 * MAX_PATH + 64], res[64];
    XrSettingsPath(ini);
    ApplyRuntimeOnce();   // the helper asks the same runtime as the game
    GetModuleFileNameW(g_self, dll, MAX_PATH);
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscat_s(sys, L"\\rundll32.exe");
    swprintf_s(cmd, L"rundll32.exe \"%ls\",FhvrProbe", dll);
    WritePrivateProfileStringW(L"probe", L"result", L"", ini);
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    ULONGLONG t0 = GetTickCount64();
    if (!CreateProcessW(sys, cmd, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        Log("config: headset probe - cannot start the helper (error %lu)", GetLastError());
        return false;
    }
    bool done = WaitForSingleObject(pi.hProcess, 6000) == WAIT_OBJECT_0;
    if (!done) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    GetPrivateProfileStringW(L"probe", L"result", L"", res, 64, ini);
    unsigned pw = 0, ph = 0;
    bool ok = done && swscanf_s(res, L"%ux%u", &pw, &ph) == 2 && pw >= 256 && ph >= 256;
    Log("config: headset probe: %ls (%llu ms)", ok ? res : !done ? L"no answer in 6 s" : res[0] ? res : L"no result",
        GetTickCount64() - t0);
    if (ok) *w = pw, *h = ph;
    return ok;
}

// the headset seen in VR before whose recommended image has this shape (within 2%)
bool XrHeadsetByShape(const wchar_t* ini, unsigned w, unsigned h, wchar_t* id, size_t idLen)
{
    wchar_t sec[4096];
    DWORD n = GetPrivateProfileSectionW(L"headsets", sec, 4096, ini);
    float want = float(w) / float(h), best = 0.02f;
    bool found = false;
    for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
        const wchar_t* eq = wcschr(p, L'=');
        unsigned a = 0, b = 0;
        if (!eq || *p == L';' || swscanf_s(eq + 1, L" %ux%u", &a, &b) != 2 || !b) continue;
        float d = fabsf(float(a) / float(b) / want - 1.f);
        if (d >= best) continue;
        best = d;
        size_t kl = size_t(eq - p) < idLen - 1 ? size_t(eq - p) : idLen - 1;
        wcsncpy_s(id, idLen, p, kl);
        while (kl && id[kl - 1] == L' ') id[--kl] = 0;
        found = true;
    }
    return found;
}

// the automatic size for a headset known by fingerprint and recommended height (as auto_detected)
bool XrAutoSizeFor(const wchar_t* ini, const wchar_t* id, unsigned recH, int* w, int* h)
{
    float a[4];
    if (swscanf_s(id, L"L%f_R%f_U%f_D%f", &a[0], &a[1], &a[2], &a[3]) != 4) return false;
    wchar_t buf[32];
    GetPrivateProfileStringW(L"settings", L"scale", L"1.0", buf, 32, ini);
    float scale = float(_wtof(buf));
    if (scale < 0.25f || scale > 3.f) scale = 1.f;
    const float r = 0.0174533f;
    float aspect = (tanf(a[0] * r) + tanf(a[1] * r)) / (tanf(a[2] * r) + tanf(a[3] * r));
    *h = int(float(recH) * scale + 0.5f) & ~1;
    *w = int(float(*h) * aspect + 0.5f) & ~1;
    return *w > 0 && *h > 0;
}

// --- a starting size for the graphics card ----------------------------------------------------
// The [resolutions] tables are sized on an RTX 5090. On the first start with another card every entry is scaled
// to that card's rough share of the 5090's speed (a share of the pixels: the sides by its square root). From
// there the performance summary's suggested size does the fine work. The figures are a rough guide to 4K
// rendering speed, nothing more; more specific names come first.
struct GpuIdx { const wchar_t* name; float f; };
const GpuIdx kGpuIdx[] = {
    {L"RTX 5090", 1.00f}, {L"RTX 5080", 0.62f}, {L"RTX 5070 TI", 0.52f}, {L"RTX 5070", 0.42f}, {L"RTX 5060 TI", 0.30f},
    {L"RTX 5060", 0.24f}, {L"RTX 4090", 0.75f}, {L"RTX 4080", 0.55f}, {L"RTX 4070 TI SUPER", 0.47f}, {L"RTX 4070 TI", 0.43f},
    {L"RTX 4070 SUPER", 0.38f}, {L"RTX 4070", 0.33f}, {L"RTX 4060 TI", 0.25f}, {L"RTX 4060", 0.20f}, {L"RTX 3090 TI", 0.47f},
    {L"RTX 3090", 0.42f}, {L"RTX 3080 TI", 0.41f}, {L"RTX 3080", 0.37f}, {L"RTX 3070 TI", 0.29f}, {L"RTX 3070", 0.27f},
    {L"RTX 3060 TI", 0.24f}, {L"RTX 3060", 0.18f}, {L"RTX 2080 TI", 0.28f}, {L"RTX 2080 SUPER", 0.23f}, {L"RTX 2080", 0.22f},
    {L"RTX 2070 SUPER", 0.20f}, {L"RTX 2070", 0.17f}, {L"RTX 2060 SUPER", 0.17f}, {L"RTX 2060", 0.15f}, {L"GTX 1080 TI", 0.20f},
    {L"RX 9070 XT", 0.55f}, {L"RX 9070", 0.48f}, {L"RX 9060 XT", 0.30f}, {L"RX 7900 XTX", 0.60f}, {L"RX 7900 XT", 0.50f},
    {L"RX 7900 GRE", 0.43f}, {L"RX 7800 XT", 0.38f}, {L"RX 7700 XT", 0.31f}, {L"RX 7600 XT", 0.20f}, {L"RX 7600", 0.18f},
    {L"RX 6950 XT", 0.42f}, {L"RX 6900 XT", 0.40f}, {L"RX 6800 XT", 0.37f}, {L"RX 6800", 0.31f}, {L"RX 6750 XT", 0.25f},
    {L"RX 6700 XT", 0.24f}, {L"RX 6600 XT", 0.17f}, {L"ARC B580", 0.22f}, {L"ARC A770", 0.20f}, {L"ARC A750", 0.18f},
    // older cards (2026-10-23, for a test PC with an RX 460: until then they were "not in the table" and started at the
    // full size, as an RTX 5090 would). A name that holds another's comes first: "RX 5700" before "RX 570", "RX 5600 XT"
    // before "RX 560", "RX 5500 XT" before "RX 550".
    {L"RTX 3050", 0.11f}, {L"GTX 1080", 0.15f}, {L"GTX 1070 TI", 0.14f}, {L"GTX 1070", 0.12f}, {L"GTX 1660 SUPER", 0.11f},
    {L"GTX 1660 TI", 0.11f}, {L"GTX 1660", 0.10f}, {L"GTX 1650 SUPER", 0.08f}, {L"GTX 1650", 0.06f}, {L"GTX 1060", 0.08f},
    {L"GTX 1050 TI", 0.05f}, {L"GTX 1050", 0.04f}, {L"RX 6650 XT", 0.18f}, {L"RX 6600", 0.15f}, {L"RX 6500 XT", 0.07f},
    {L"RX 6400", 0.05f}, {L"RX 5700 XT", 0.17f}, {L"RX 5700", 0.15f}, {L"RX 5600 XT", 0.13f}, {L"RX 5500 XT", 0.08f},
    {L"RX 590", 0.09f}, {L"RX 580", 0.08f}, {L"RX 570", 0.07f}, {L"RX 480", 0.08f}, {L"RX 470", 0.07f}, {L"RX 560", 0.04f},
    {L"RX 550", 0.02f}, {L"RX 460", 0.035f},
};

float GpuIndex(const wchar_t* card)   // 0 = not in the table
{
    wchar_t up[160];
    wcsncpy_s(up, card, _TRUNCATE);
    _wcsupr_s(up);
    for (auto& g : kGpuIdx)
        if (wcsstr(up, g.name)) return wcsstr(up, L"LAPTOP") || wcsstr(up, L"MAX-Q") ? g.f * 0.7f : g.f;   // notebook parts are slower
    return 0.f;
}

// the graphics card: the adapter with the most video memory of its own
bool GpuName(wchar_t* out, size_t cap)
{
    HMODULE m = LoadLibraryW(L"dxgi.dll");
    auto make = m ? reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(m, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory1* f = nullptr;
    out[0] = 0;
    HRESULT hr = make ? make(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f)) : E_NOINTERFACE;
    if (SUCCEEDED(hr) && f) {
        SIZE_T best = 0;
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d{};
            if (SUCCEEDED(a->GetDesc1(&d)) && !(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && d.DedicatedVideoMemory >= best) {
                best = d.DedicatedVideoMemory;
                wcsncpy_s(out, cap, d.Description, _TRUNCATE);
            }
            a->Release();
        }
        f->Release();
    }
    if (out[0]) return true;
    // the display adapters' own registry entries (works where DXGI cannot be asked yet)
    HKEY cls = nullptr;
    ULONGLONG bestMem = 0;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
                      0, KEY_READ, &cls) == ERROR_SUCCESS) {
        for (int i = 0; i < 16; i++) {
            wchar_t sub[8], desc[128] = L"";
            swprintf_s(sub, L"%04d", i);
            DWORD sz = sizeof(desc);
            if (RegGetValueW(cls, sub, L"DriverDesc", RRF_RT_REG_SZ, nullptr, desc, &sz) != ERROR_SUCCESS || !desc[0]) continue;
            ULONGLONG mem = 0;
            sz = sizeof(mem);
            if (RegGetValueW(cls, sub, L"HardwareInformation.qwMemorySize", RRF_RT_REG_QWORD | RRF_RT_REG_BINARY, nullptr, &mem,
                             &sz) != ERROR_SUCCESS) {
                DWORD m32 = 0;
                sz = sizeof(m32);
                RegGetValueW(cls, sub, L"HardwareInformation.MemorySize", RRF_RT_REG_DWORD | RRF_RT_REG_BINARY, nullptr, &m32, &sz);
                mem = m32;
            }
            if (mem > bestMem || !out[0]) {
                bestMem = mem;
                wcsncpy_s(out, cap, desc, _TRUNCATE);
            }
        }
        RegCloseKey(cls);
    }
    Log("config: graphics card name from the registry: '%ls' (DXGI gave none, 0x%08x)", out, (unsigned)hr);
    return out[0] != 0;
}

// at every start, before the resolution is chosen: a card other than last time's rescales the size tables
void XrGpuFirstRun(const wchar_t* ini)
{
    wchar_t card[128], was[128], fb[32];
    if (!GpuName(card, 128)) return;
    GetPrivateProfileStringW(L"settings", L"gpu_card", L"", was, 128, ini);
    if (!wcscmp(card, was)) return;
    GetPrivateProfileStringW(L"settings", L"gpu_factor", L"1", fb, 32, ini);
    float fo = float(_wtof(fb));
    if (fo < 0.02f || fo > 1.f) fo = 1.f;
    float fn = GpuIndex(card);
    bool known = fn > 0.f;
    if (!known) fn = fo;               // a card the table does not have: the sizes stay as they are
    float k = sqrtf(fn / fo);
    int n = 0;
    if (fabsf(k - 1.f) > 0.01f) {
        for (const wchar_t* name : {L"resolutions", L"resolutions_canted", L"resolutions_half", L"resolutions_canted_half"}) {
            static wchar_t sec[8192];
            DWORD len = GetPrivateProfileSectionW(name, sec, 8192, ini);
            std::vector<std::pair<std::wstring, std::wstring>> out;
            for (const wchar_t* p = sec; len && *p; p += wcslen(p) + 1) {
                const wchar_t* eq = wcschr(p, L'=');
                int w = 0, h = 0;
                if (!eq || *p == L';' || swscanf_s(eq + 1, L" %dx%d", &w, &h) != 2) continue;
                std::wstring key(p, size_t(eq - p));
                while (!key.empty() && key.back() == L' ') key.pop_back();
                wchar_t v[40];
                swprintf_s(v, L"%dx%d", (int(float(w) * k) + 4) & ~7, (int(float(h) * k) + 4) & ~7);
                out.push_back({key, v});
            }
            for (auto& kv : out) n += WritePrivateProfileStringW(name, kv.first.c_str(), kv.second.c_str(), ini) ? 1 : 0;
        }
    }
    swprintf_s(fb, L"%.2f", fn);
    WritePrivateProfileStringW(L"settings", L"gpu_card", card, ini);
    WritePrivateProfileStringW(L"settings", L"gpu_factor", fb, ini);
    if (!known) Log("config: graphics card '%ls' is not in the mod's table - sizes left as they are (the performance summary will suggest one)", card);
    else if (n) Log("config: graphics card '%ls' (was '%ls'): %d size(s) in the resolution tables scaled x%.2f per side (about %.0f%% of an RTX 5090)",
                    card, was[0] ? was : L"none", n, k, fn * 100.f);
    else Log("config: graphics card '%ls' (about %.0f%% of an RTX 5090) - resolution tables unchanged", card, fn * 100.f);
}

// the size worked out for a headset the tables do not know, brought to the card
// The card's share as a pixel budget (2026-11-13, GitHub issue #25): the table's shares were worked out for a big
// headset, but were taken of every headset's own full size, so a 2.6 MP WMR headset on an RTX 2080 SUPER was cut as hard
// as a 43 MP Crystal Super (600x608 rendered of 1608x1646). Now the share is of a reference full size (gh?vr.ini
// gpu_ref_mp, 16 MP per eye by default): a headset at or above it is sized as before, a smaller one keeps more of its
// own size, up to all of it. w x h: the full size the share is taken of (0 = the old share, no budget).
float XrGpuSide(const wchar_t* ini, int w, int h)
{
    wchar_t fb[32];
    GetPrivateProfileStringW(L"settings", L"gpu_factor", L"1", fb, 32, ini);
    float f = float(_wtof(fb));
    if (f < 0.02f || f >= 0.99f) return 1.f;
    if (w > 0 && h > 0) {
        GetPrivateProfileStringW(L"settings", L"gpu_ref_mp", L"16", fb, 32, ini);
        double ref = _wtof(fb);
        if (ref < 1.0 || ref > 200.0) ref = 16.0;
        double px = double(w) * double(h) / 1e6;
        if (px < ref) f = float((std::min)(1.0, double(f) * ref / px));   // the same pixels as the card's share of the reference
        if (f >= 0.99f) return 1.f;
    }
    // 15% per side over the card's share: the table's shares came out on the careful side (a 4080 Super at 74% ran with
    // the GPU at 30-40%), and Automatic now settles on the measured size after one drive anyway (2026-10-22)
    return (std::min)(1.f, sqrtf(f) * 1.15f);
}

void XrGpuScale(const wchar_t* ini, int* w, int* h)
{
    float k = XrGpuSide(ini, *w, *h);
    if (k >= 1.f) return;
    *w = (int(float(*w) * k) + 4) & ~7;
    *h = (int(float(*h) * k) + 4) & ~7;
}

void XrGetStatus(XrStatusInfo* o)
{
    *o = {};
    o->enabled = g_xrEnabled;
    o->running = g_running;
    o->failed = g_failed;
    strncpy_s(o->why, g_failWhy, _TRUNCATE);
    o->noHmd = g_lastNoHmd && !g_sess;
    o->haveViews = g_haveViews;
    strncpy_s(o->runtime, g_runtimeName, _TRUNCATE);
    o->pairs = g_totPairs;
    o->mono = g_totMono;
    o->w = g_w;
    o->h = g_h;
    o->panelMode = g_panelMode;
    o->seatFwd = g_seatFwd;
    o->seatUp = g_seatUp;
    wcscpy_s(o->car, g_car);
    o->carSeat = g_carSeat;
    if (g_haveViews) {
        AcquireSRWLockShared(&g_lock);
        const XrVector3f& a = g_latestViews[0].pose.position;
        const XrVector3f& b = g_latestViews[1].pose.position;
        o->ipdMm = 1000.f * sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
        for (int i = 0; i < 2; i++) {
            const XrFovf& f = g_latestViews[i].fov;
            o->fov[i][0] = -f.angleLeft * 57.2958f;
            o->fov[i][1] = f.angleRight * 57.2958f;
            o->fov[i][2] = f.angleUp * 57.2958f;
            o->fov[i][3] = -f.angleDown * 57.2958f;
        }
        ReleaseSRWLockShared(&g_lock);
    }
}

void XrSettingsPath(wchar_t* path)
{
    GH_DATA(g_self, L"gh6vr.ini", path);
}

// The shown layout = the default, with this car's own layout on top if it has one.
void ApplyCarHud()
{
    bool own = false;
    wchar_t path[MAX_PATH];
    CarHudFile(path);
    for (int i = 0; i < kPanels; i++) {
        PanelCfg c = g_panels[i];
        PanelPlaceCopy(c, g_panelDef[i]);
        if (CarHudKnown()) {
            wchar_t key[32], v[128];
            swprintf_s(key, L"%hs", c.name);
            GetPrivateProfileStringW(g_car, key, L"", v, 128, path);
            if (!v[0] && PanelOldName(c.name)) {
                swprintf_s(key, L"%hs", PanelOldName(c.name));
                GetPrivateProfileStringW(g_car, key, L"", v, 128, path);
            }
            int en;
            float px, py, pz, w, al, dm;
            if (swscanf_s(v, L"%d %f %f %f %f %f %f", &en, &px, &py, &pz, &w, &al, &dm) == 7) {
                c.enabled = en != 0;
                c.px = px, c.py = py, c.pz = pz, c.width = fmaxf(0.03f, w);
                c.alpha = fminf(1.f, fmaxf(0.1f, al)), c.dim = fminf(1.f, fmaxf(0.f, dm));
                own = true;
            }
        }
        g_panels[i] = c;
    }
    if (own != g_carHud || own) Log("xr: HUD layout: %s", own ? "this car's own" : "the default");
    g_carHud = own;
}

void WriteCarHud()
{
    wchar_t path[MAX_PATH];
    CarHudFile(path);
    for (const PanelCfg& c : g_panels) {
        wchar_t key[32], v[128];
        swprintf_s(key, L"%hs", c.name);
        swprintf_s(v, L"%d %.3f %.3f %.3f %.3f %.2f %.2f", c.enabled ? 1 : 0, c.px, c.py, c.pz, c.width, c.alpha, c.dim);
        WritePrivateProfileStringW(g_car, key, v, path);
    }
    g_carHud = true;
}

const char* XrHudSavedFor() { return g_hudSavedFor; }
const char* XrHudSavedForShown() { return g_hudSavedForTr[0] ? g_hudSavedForTr : GhTr(g_hudSavedFor); }

// hud_save_default hotkey: what is on screen now becomes the default layout. Cars with a layout of their own keep it.
void XrSaveHudDefault()
{
    if (!g_panelsInit) return;
    for (int i = 0; i < kPanels; i++) PanelPlaceCopy(g_panelDef[i], g_panels[i]);
    wchar_t path[MAX_PATH];
    PanelFile(path);
    {
        wchar_t bak[MAX_PATH];
        swprintf_s(bak, L"%s.bak", path);
        CopyFileW(path, bak, FALSE);
    }
    WritePanels(path);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) g_panelFileTime = fa.ftLastWriteTime;
    Log("xr: HUD layout on screen saved as the default (car %ls%s)", g_car[0] ? g_car : L"unknown", g_carHud ? ", which keeps its own too" : "");
    XrToast("HUD layout saved as the default");
}

// VR menu > System > Reset (2026-12-11, GrayHorizon): live resets, each confirmed by a second Enter in the menu.
// This car's own HUD layout goes: the default layout again. False: no named car (nothing kept per car).
bool XrResetCarHud()
{
    if (!g_panelsInit || !CarHudKnown()) return false;
    wchar_t path[MAX_PATH];
    CarHudFile(path);
    WritePrivateProfileStringW(g_car, nullptr, nullptr, path);   // its whole section
    ApplyCarHud();
    Log("xr: menu reset - car %ls's own HUD layout removed (the default now)", g_car);
    return true;
}

void XrCalibSelect(int i) { g_calibSel = i; }
// For the calibration display: an element's opacity and background, and whether those can be set for it.
bool XrPanelLook(int i, float* alpha, float* dim)
{
    if (i < 0 || i >= kPanels) return false;
    *alpha = g_panels[i].alpha, *dim = g_panels[i].dim;
    return PanelAlwaysOn(g_panels[i].name);
}

void XrPanelAlpha(int i, float d)
{
    if (i < 0 || i >= kPanels) return;
    PanelCfg c = g_panels[i];
    if (!PanelAlwaysOn(c.name)) {
        return;   // only the always-on elements have one (the menu row says "always solid" / "none")
    }
    float v = fminf(1.f, fmaxf(0.1f, c.alpha + d));
    c.alpha = floorf(v * 20.f + 0.5f) / 20.f;
    g_panels[i] = c;
}

// Calibration off. The capture areas are the same for every car: always to the panels file. The places, sizes,
// opacity and on / off: to this car's own layout once it differs from the default (or already has one) - the car
// then keeps ALL its elements; with no car known (no media name) to the default.
void XrSavePanels()
{
    bool differs = false;
    for (int i = 0; i < kPanels; i++) {
        PanelCfg d = g_panels[i];          // capture area, shape ...
        PanelPlaceCopy(d, g_panelDef[i]);  // ... with the default's place
        if (!PanelPlaceSame(g_panels[i], g_panelDef[i])) differs = true;
        g_panelDef[i] = d;
    }
    if (CarHudKnown() && (g_carHud || differs)) {
        WriteCarHud();
        sprintf_s(g_hudSavedFor, "for this car (%ls)", g_car);
        GhFmt(g_hudSavedForTr, "for this car (%ls)", g_car);
        Log("xr: HUD layout saved for car %ls", g_car);
    } else {
        for (int i = 0; i < kPanels; i++) PanelPlaceCopy(g_panelDef[i], g_panels[i]);
        strcpy_s(g_hudSavedFor, CarHudKnown() ? N_("(the default, unchanged)") : N_("as the default"));
        g_hudSavedForTr[0] = 0;
    }
    wchar_t path[MAX_PATH];
    PanelFile(path);
    {
        wchar_t bak[MAX_PATH];
        swprintf_s(bak, L"%s.bak", path);
        CopyFileW(path, bak, FALSE);
    }
    WritePanels(path);
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) g_panelFileTime = fa.ftLastWriteTime;
    Log("xr: panels saved (%ux%u)", g_w, g_h);
}

// Per-car entries in gh6vr.ini sections keyed "car_x_y_z" (cm), matched within 3 cm per axis.
// Returns the stored key (so updates reuse it) and value text.
bool FindCarEntry(const wchar_t* section, const wchar_t* car, wchar_t* keyOut, wchar_t* valOut)
{
    float a[3];
    if (!car[0] || swscanf_s(car, L"car_%f_%f_%f", &a[0], &a[1], &a[2]) != 3) return false;
    wchar_t ini[MAX_PATH];
    std::vector<wchar_t> secBuf(8192);   // (not on the stack: runs on the game's threads)
    const wchar_t* sec = secBuf.data();
    XrSettingsPath(ini);
    DWORD n = GetPrivateProfileSectionW(section, secBuf.data(), 8192, ini);
    for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
        float b[3];
        const wchar_t* eq = wcschr(p, L'=');
        if (!eq || swscanf_s(p, L"car_%f_%f_%f", &b[0], &b[1], &b[2]) != 3) continue;
        if (fabsf(a[0] - b[0]) <= 3 && fabsf(a[1] - b[1]) <= 3 && fabsf(a[2] - b[2]) <= 3) {
            size_t kl = size_t(eq - p);
            wcsncpy_s(keyOut, 48, p, kl < 47 ? kl : 47);
            wcsncpy_s(valOut, 32, eq + 1, _TRUNCATE);
            return true;
        }
    }
    return false;
}

// Alt+F20. Saved once for all cars as [settings] hud_panels: FH6's car id is the game's eye
// position in the car, which drifts with seat moves, so FH4's per-car [car_panels] rarely matched.
void XrSavePanelMode()
{
    wchar_t ini[MAX_PATH], v[8];
    XrSettingsPath(ini);
    swprintf_s(v, L"%d", int(g_panelMode));
    WritePrivateProfileStringW(L"settings", L"hud_panels", v, ini);
}
void XrSetScenePanelsOff(bool off) { g_scenePanelsOff = off; }
void XrSetSceneNoBacking(bool on)
{
    if (on != g_sceneNoBacking) {
        static int n;
        if (n++ < 100) Log("xr: HUD element backgrounds %s", on ? "off (cinematic view)" : "back on");
    }
    g_sceneNoBacking = on;
}
void XrPerfRestart(const char* why);   // below
void XrSetMenuQuad(bool on, float scale)
{
    if (on != g_hudQuadWant) Log("xr: 3D menu screen %s", on ? "on" : "off");
    g_hudQuadScale = scale;
    g_hudQuadWant = on;
}
// A 3D menu, drone or Forzavista - not driving (camhook, 2026-12-17): its frames are stereo pairs too, so no perf windows
// meanwhile (PerfNote), and the drive measures afresh after it. At full rate nothing else restarted it (half rate's switch
// to full rate in a menu did), and pause-menu time went into learning mode's drive.
volatile bool g_perfMenu;
void XrSetPerfMenu(bool on)
{
    if (on == g_perfMenu) return;
    g_perfMenu = on;
    if (!on) XrPerfRestart("back from a menu");
}
bool XrHudQuadOn() { return g_hudQuadWant; }
bool XrFrozenMenuNow() { return g_stereoSinceMono && CamFrozenMenu3D() == 1; }
void XrSetPanelMode(int m) { g_panelMode = (m & 3) == 3 ? 3 : 0; }   // (1 / 2 were map only / speedo only)
// panels hotkey: the speedometer element off / on, until the game is closed. Returns 1 while it is hidden.
bool XrHudHidden() { return g_hudHidden; }
void XrHudHideToggle()
{
    g_hudHidden = !g_hudHidden;
    Log("HUD %s (hide_hud)", g_hudHidden ? "HIDDEN" : "shown");
    // (no toast since 2026-11-16 - GrayHorizon: the change shows by itself)
}
// ---- for the menu (camhook's Hotkeys thread) ----
void XrPhotoOpen()   // the browser, the newest photo lit
{
    photo::g_failed = false;
    photo::g_haveAnchor = false;
    photo::g_mode = 0, photo::g_sel = 0, photo::g_top = 0;
    InterlockedExchange(&photo::g_reopen, 1);
    photo::g_active = true;
    Log("3D photos: opened");
    photo::Kick();
}
void XrPhotoClose()
{
    if (!photo::g_active) return;
    photo::g_active = false;
    photo::g_mode = 0;
    Log("3D photos: closed");
}
// The menu's controls while the viewer has them (counts of presses this pass). 0: nothing happened, 1: it moved / changed
// (a tick), 2: it closed (Back in the browser) - the menu is back.
int XrPhotoInput(LONG up, LONG down, LONG left, LONG right, LONG enter, LONG back)
{
    using namespace photo;
    if (!g_active) return 2;
    int n = int(g_count), sel = int(g_sel);
    auto show = [&](int s) {   // s lit, its row in view
        int row = s / ghpb::kCols, top = int(g_top);
        if (row < top) top = row;
        if (row > top + ghpb::kRows - 1) top = row - ghpb::kRows + 1;
        g_sel = s, g_top = top;
    };
    if (g_mode == 0) {   // the browser
        if (back) {
            XrPhotoClose();
            return 2;
        }
        if (n <= 0) return 0;
        if (enter) {
            g_mode = 1;   // (the worker loads it; until then the browser stays)
            Kick();
            return 1;
        }
        int d = int(right - left) + ghpb::kCols * int(down - up);
        int s = sel + d < 0 ? 0 : sel + d > n - 1 ? n - 1 : sel + d;
        if (!d || s == sel) return 0;
        show(s);
        InterlockedExchange(&g_dirty, 1);
        Kick();
        return 1;
    }
    // a photo. Enter twice within 4 s: deleted (GrayHorizon 2026-12-11; to the Recycle Bin); any other control forgets the first
    static ULONGLONG armAt;
    static int armSel = -1;
    if (enter) {
        ULONGLONG now = GetTickCount64();
        if (armSel == sel && now - armAt < 4000) {
            armSel = -1;
            InterlockedExchange(&g_delReq, sel);
            Kick();
            return 1;
        }
        armSel = sel, armAt = now;
        XrToastFor(4000, "Delete this 3D screenshot?\nEnter again to delete it (to the Recycle Bin)  -  anything else: keep it");
        return 1;
    }
    if (up || down || left || right || back) armSel = -1;
    if (back) {   // back to the browser, that photo lit
        g_mode = 0;
        InterlockedExchange(&g_dirty, 1);
        Kick();
        return 1;
    }
    int d = int(right - left);   // right: the next older photo
    if (!d || n <= 0) return 0;
    show(((sel + d) % n + n) % n);
    Kick();
    return 1;
}
bool XrPhotoBrowsing() { return photo::g_active && photo::g_mode == 0; }
bool XrPhotoActive() { return photo::g_active; }
bool XrSpeedoShown() { return PanelOn(1); }   // the speedometer element is on screen (the menu shows it)
bool XrPlainViews() { return g_plain; }

int XrCyclePanels()
{
    bool shown = PanelOn(1);   // flip what is on screen, whatever the layout says
    g_speedoOff = shown;
    g_speedoOn = !shown;
    if (CarIdExact(g_car)) {   // kept for this car (LoadCarSpeedo)
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        WritePrivateProfileStringW(L"car_speedo", g_car, shown ? L"0" : L"1", ini);
    }
    return shown ? 1 : 0;
}
// Speedometer per car (2026-12-13, GrayHorizon): switched on or off in a car (menu or hotkey), it comes back that way in that
// car - gh?vr.ini [car_speedo] <car id>=1 / 0. A car with nothing saved keeps whatever is on screen now. No toast.
void LoadCarSpeedo()
{
    if (!CarIdExact(g_car)) return;
    wchar_t ini[MAX_PATH], v[8];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"car_speedo", g_car, L"", v, 8, ini);
    if (v[0] == L'1') g_speedoOn = true, g_speedoOff = false;
    else if (v[0] == L'0') g_speedoOff = true, g_speedoOn = false;
    else return;
    Log("xr: car %ls - speedometer %s (saved for this car)", g_car, v[0] == L'1' ? "shown" : "hidden");
}
volatile bool g_autoXrDone;
// FH4 boots with a 1920x1080 swapchain and resizes it once to the settings resolution
// (5240x3456, format 28) before the title menus. XR swapchains are sized from the game's
// on init, so auto-start waits for that resize, then starts on the next Present.
volatile bool g_sawResize;
void XrOnResize() { g_sawResize = true; }
void XrSetAutoStart(bool on)
{
    if (!on) g_autoXrDone = true;   // never auto-starts; F8 still does
}
// start_early=1 (camhook): the frame hooks go in at launch, and XR starts on the first Present
// whose swapchain already has the configured size (FH6 creates it at the size we wrote into
// its config); a different size waits for the game's resize, as above.
bool g_startEarly;
UINT g_earlyW, g_earlyH;
void XrSetEarlyStart(unsigned w, unsigned h)
{
    g_startEarly = true;
    g_earlyW = w;
    g_earlyH = h;
}
// Per-eye frustum (F11): each AFR frame renders exactly its eye's asymmetric FOV (outer 67,
// inner 45 deg on the Crystal) instead of one symmetric frustum covering both eyes, so the
// image needs ~29% fewer pixels across (settings ~3722x3456 instead of 5240x3456).
volatile bool g_canted = false;   // gh6vr.ini canted: per-eye as a turned, symmetric frustum
volatile bool g_perEye = false;   // gh6vr.ini per_eye, F11 toggles. Default off since 2026-09-28: FH4's
                                  // grass/particle shaders flash with the right eye's skewed view
volatile float g_overscan = 0.0f;   // F11 cycles 0/5/10/15 %; 0 by default: the edge flicker was culling, and
                                    // overscan only cost sharpness + speed (tested 2026-09-23)

void XrSetModule(HMODULE self)
{
    g_self = self;
    wchar_t path[MAX_PATH];
    SeatFile(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"r") == 0 && f) {
        float fw = 0, up = 0;
        if (fscanf_s(f, "forward=%f up=%f", &fw, &up) == 2) {
            g_seatFwd = g_seatDefFwd = fw;
            g_seatUp = g_seatDefUp = up;
        }
        fclose(f);
    }
}

// gh6vr.ini [seats]: <car id>=forward up (metres); car_x_y_z keys matched within 3 cm per axis.
bool LookupCarSeat(const wchar_t* car, float* fw, float* up)
{
    if (CarIdExact(car)) {   // exact key
        wchar_t ini[MAX_PATH], v[64];
        XrSettingsPath(ini);
        GetPrivateProfileStringW(L"seats", car, L"", v, 64, ini);
        return swscanf_s(v, L"%f %f", fw, up) == 2;
    }
    float a[3];
    if (swscanf_s(car, L"car_%f_%f_%f", &a[0], &a[1], &a[2]) != 3) return false;
    wchar_t ini[MAX_PATH];
    std::vector<wchar_t> secBuf(8192);   // (not on the stack: runs on the game's camera thread)
    const wchar_t* sec = secBuf.data();
    XrSettingsPath(ini);
    DWORD n = GetPrivateProfileSectionW(L"seats", secBuf.data(), 8192, ini);
    for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
        float b[3], f2, u2;
        if (swscanf_s(p, L"car_%f_%f_%f = %f %f", &b[0], &b[1], &b[2], &f2, &u2) != 5) continue;
        if (fabsf(a[0] - b[0]) <= 3 && fabsf(a[1] - b[1]) <= 3 && fabsf(a[2] - b[2]) <= 3) {
            *fw = f2, *up = u2;
            return true;
        }
    }
    return false;
}

// Per-car exposure (VR menu > Car exposure, 2026-11-16): quarter stops on top of the mod's own exposure, + brighter,
// -12 .. +12 (3 stops). gh6vr.ini [car_exposure] <car id>=<stops>, saved when changed, the key removed at 0. Named cars only
// (a car_x_y_z seat id moves with seat changes); ghcarexpo.inc applies it (XrCarExpo).
volatile LONG g_carExpoQ;
bool XrCarExpoKnown() { return CarIdExact(g_car); }
bool XrCarName(char* out, size_t n)   // the car's name for the menu's chip ("aud_rs4_06"); false: not known
{
    wchar_t c[48];
    memcpy(c, g_car, sizeof(c));
    c[47] = 0;
    if (!CarIdExact(c) || !n) return false;
    return WideCharToMultiByte(CP_UTF8, 0, c, -1, out, int(n), nullptr, nullptr) > 0;
}
int XrCarExpo() { return int(g_carExpoQ); }
void LoadCarExpo()
{
    LONG q = 0;
    if (CarIdExact(g_car)) {
        wchar_t ini[MAX_PATH], v[32];
        XrSettingsPath(ini);
        GetPrivateProfileStringW(L"car_exposure", g_car, L"", v, 32, ini);
        if (v[0]) {
            float st = float(_wtof(v));
            q = LONG(floorf(st * 4.f + 0.5f));
            q = q < -12 ? -12 : q > 12 ? 12 : q;
        }
    }
    InterlockedExchange(&g_carExpoQ, q);
    if (q) Log("xr: car %ls - exposure %+.2f stops for this car", g_car, 0.25f * float(q));
}
// Exposure (global) (Video menu, 2026-12-04, a player's request): quarter stops for every car, under the per-car value
// (which now means "this car against the rest"). gh?vr.ini [settings] exposure_global=<stops>, removed at 0. Applies with no
// car known too (menus, before a car loads). The exposure pass gets global + car, within -3 .. +3 stops (XrExpoTotal).
volatile LONG g_globalExpoQ = -100;   // (-100: not read yet)
int XrGlobalExpo()
{
    if (g_globalExpoQ == -100) {
        wchar_t ini[MAX_PATH], v[32];
        XrSettingsPath(ini);
        GetPrivateProfileStringW(L"settings", L"exposure_global", L"", v, 32, ini);
        LONG q = v[0] ? LONG(floorf(float(_wtof(v)) * 4.f + 0.5f)) : 0;
        q = q < -12 ? -12 : q > 12 ? 12 : q;
        InterlockedExchange(&g_globalExpoQ, q);
        if (q) Log("xr: exposure (global) %+.2f stops", 0.25f * float(q));
    }
    return int(g_globalExpoQ);
}
void XrGlobalExpoStep(int dir)
{
    LONG q = XrGlobalExpo() + (dir > 0 ? 1 : -1);
    q = q < -12 ? -12 : q > 12 ? 12 : q;
    if (q == g_globalExpoQ) return;
    InterlockedExchange(&g_globalExpoQ, q);
    wchar_t ini[MAX_PATH], v[32];
    XrSettingsPath(ini);
    swprintf_s(v, L"%+.2f", 0.25f * float(q));
    WritePrivateProfileStringW(L"settings", L"exposure_global", q ? v : nullptr, ini);
    Log("xr: exposure (global) %+.2f stops (saved)", 0.25f * float(q));
}
int XrExpoTotal()
{
    int t = XrGlobalExpo() + int(g_carExpoQ);
    return t < -12 ? -12 : t > 12 ? 12 : t;
}
void XrCarExpoStep(int dir)
{
    if (!CarIdExact(g_car)) return;
    LONG q = g_carExpoQ + (dir > 0 ? 1 : -1);
    q = q < -12 ? -12 : q > 12 ? 12 : q;
    if (q == g_carExpoQ) return;
    InterlockedExchange(&g_carExpoQ, q);
    wchar_t ini[MAX_PATH], v[32];
    XrSettingsPath(ini);
    swprintf_s(v, L"%+.2f", 0.25f * float(q));
    WritePrivateProfileStringW(L"car_exposure", g_car, q ? v : nullptr, ini);
    Log("xr: car %ls - exposure %+.2f stops for this car (saved)", g_car, 0.25f * float(q));
}

// Exposure reset: the global value and this car's back to 0
void XrResetExposure()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    InterlockedExchange(&g_globalExpoQ, 0);
    WritePrivateProfileStringW(L"settings", L"exposure_global", nullptr, ini);
    if (CarIdExact(g_car)) {
        InterlockedExchange(&g_carExpoQ, 0);
        WritePrivateProfileStringW(L"car_exposure", g_car, nullptr, ini);
    }
    Log("xr: menu reset - exposure (global and this car's) back to 0");
}

void XrSetCar(const float* eye, const char* model)
{
    if (model && model[0]) {
        // the car's media name: one id per car model, unaffected by seat moves
        wchar_t id[48];
        swprintf_s(id, L"%hs", model);
        if (!wcscmp(id, g_car)) return;
        wcscpy_s(g_car, id);
    } else {
        // same car (within 3 cm)? nothing to do
        if (g_car[0] && !CarIdExact(g_car) && fabsf(eye[0] - g_carEye[0]) < 0.03f &&
            fabsf(eye[1] - g_carEye[1]) < 0.03f && fabsf(eye[2] - g_carEye[2]) < 0.03f)
            return;
        memcpy(g_carEye, eye, sizeof(g_carEye));
        swprintf_s(g_car, L"car_%d_%d_%d", int(floorf(eye[0] * 100.f + 0.5f)), int(floorf(eye[1] * 100.f + 0.5f)),
                   int(floorf(eye[2] * 100.f + 0.5f)));
    }
    if (g_panelsInit) ApplyCarHud();
    LoadCarExpo();
    LoadCarSpeedo();
    float fw, up;
    g_carSeat = LookupCarSeat(g_car, &fw, &up);
    if (!g_carSeat && CarIdExact(g_car)) {
        // a seat saved before this car had a name: its "car_x_y_z" entry (the next seat change saves it under the name)
        wchar_t eyeId[48];
        swprintf_s(eyeId, L"car_%d_%d_%d", int(floorf(eye[0] * 100.f + 0.5f)), int(floorf(eye[1] * 100.f + 0.5f)),
                   int(floorf(eye[2] * 100.f + 0.5f)));
        if ((g_carSeat = LookupCarSeat(eyeId, &fw, &up))) Log("xr: car %ls - seat from its entry %ls", g_car, eyeId);
    }
    g_seatFwd = g_carSeat ? fw : g_seatDefFwd;
    g_seatUp = g_carSeat ? up : g_seatDefUp;
    Log("xr: car %ls - seat %s (forward %+.3f, up %+.3f)", g_car, g_carSeat ? "for this car" : "default", g_seatFwd,
        g_seatUp);
}

void XrAdjustSeat(float dFwd, float dUp)
{
    g_seatFwd = g_seatFwd + dFwd;
    g_seatUp = g_seatUp + dUp;
    if (g_car[0]) {
        // in a known car: save for this car only; other cars keep the default
        wchar_t ini[MAX_PATH], v[48];
        XrSettingsPath(ini);
        wchar_t key[48];
        // reuse the stored key if this car already had one within tolerance
        wchar_t sec[8192];
        DWORD n = GetPrivateProfileSectionW(L"seats", sec, 8192, ini);
        wcscpy_s(key, g_car);
        float a[3];
        if (swscanf_s(g_car, L"car_%f_%f_%f", &a[0], &a[1], &a[2]) != 3) n = 0;   // a name: exact key
        for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
            float b[3];
            if (swscanf_s(p, L"car_%f_%f_%f", &b[0], &b[1], &b[2]) != 3) continue;
            if (fabsf(a[0] - b[0]) <= 3 && fabsf(a[1] - b[1]) <= 3 && fabsf(a[2] - b[2]) <= 3) {
                const wchar_t* eq = wcschr(p, L'=');
                size_t kl = eq ? size_t(eq - p) : wcslen(p);
                wcsncpy_s(key, p, kl < 47 ? kl : 47);
                break;
            }
        }
        swprintf_s(v, L"%.3f %.3f", g_seatFwd, g_seatUp);
        WritePrivateProfileStringW(L"seats", key, v, ini);
        g_carSeat = true;
        Log("xr: seat offset forward %+.3f m, up %+.3f m (saved for %ls)", g_seatFwd, g_seatUp, key);
        return;
    }
    g_seatDefFwd = g_seatFwd;
    g_seatDefUp = g_seatUp;
    wchar_t path[MAX_PATH];
    SeatFile(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"w") == 0 && f) {
        fprintf(f, "forward=%.3f up=%.3f\n", g_seatFwd, g_seatUp);
        fclose(f);
    }
    Log("xr: seat offset forward %+.3f m, up %+.3f m (saved)", g_seatFwd, g_seatUp);
}

// Seat reset: a car with its own seat loses it (the default seat again: 1); otherwise the default goes back to the
// built-in 13 cm forward, 0 up (2).
int XrResetSeat()
{
    if (g_carSeat && g_car[0]) {
        wchar_t ini[MAX_PATH], sec[8192];
        XrSettingsPath(ini);
        WritePrivateProfileStringW(L"seats", g_car, nullptr, ini);
        float a[3];
        if (swscanf_s(g_car, L"car_%f_%f_%f", &a[0], &a[1], &a[2]) == 3) {   // a car_x_y_z id: its key within 3 cm too
            DWORD n = GetPrivateProfileSectionW(L"seats", sec, 8192, ini);
            std::vector<std::wstring> gone;
            for (const wchar_t* p = sec; n && *p; p += wcslen(p) + 1) {
                float b[3];
                if (swscanf_s(p, L"car_%f_%f_%f", &b[0], &b[1], &b[2]) != 3) continue;
                if (fabsf(a[0] - b[0]) <= 3 && fabsf(a[1] - b[1]) <= 3 && fabsf(a[2] - b[2]) <= 3) {
                    const wchar_t* eq = wcschr(p, L'=');
                    gone.emplace_back(p, eq ? size_t(eq - p) : wcslen(p));
                }
            }
            for (const std::wstring& k : gone) WritePrivateProfileStringW(L"seats", k.c_str(), nullptr, ini);
        }
        g_seatFwd = g_seatDefFwd;
        g_seatUp = g_seatDefUp;
        g_carSeat = false;
        Log("xr: menu reset - car %ls's own seat removed (default: forward %+.3f, up %+.3f)", g_car, g_seatFwd, g_seatUp);
        return 1;
    }
    g_seatFwd = g_seatDefFwd = kSeatFwd;
    g_seatUp = g_seatDefUp = 0.f;
    wchar_t path[MAX_PATH];
    SeatFile(path);
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"w") == 0 && f) {
        fprintf(f, "forward=%.3f up=%.3f\n", g_seatFwd, g_seatUp);
        fclose(f);
    }
    Log("xr: menu reset - default seat back to forward %+.3f, up 0", g_seatFwd);
    return 2;
}

void XrRequestRecenter()
{
    g_recenterPending = true;
    Log("xr: recenter requested");
}

bool XrStereoReady() { return g_xrEnabled && g_running && g_haveViews; }

// Game thread, once per main-camera frame (SetViewTransform). Decides what this frame is
// for and queues it; Present pops the same entry when the frame is displayed.
static unsigned g_frameCounter;

void XrSetFrameRotation(const float* rot9, float nearZ)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        memcpy(g_pending.back().camRot, rot9, sizeof(float) * 9);
        g_pending.back().camNear = nearZ;
        g_pending.back().camValid |= 1;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrSetFramePosition(const double* pos3)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        memcpy(g_pending.back().camPos, pos3, sizeof(double) * 3);
        g_pending.back().camValid |= 2;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrSetFrameBase(const float* rot9, const double* pos3)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        memcpy(g_pending.back().baseRot, rot9, sizeof(float) * 9);
        memcpy(g_pending.back().basePos, pos3, sizeof(double) * 3);
        g_pending.back().camValid |= 8;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrSetFrameCar(const float* x16)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        EyeRender& e = g_pending.back();
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) e.carRot[r * 3 + c] = x16[r * 4 + c];
        for (int k = 0; k < 3; k++) e.carPos[k] = x16[12 + k];
        e.camValid |= 4;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrSetFrameTagCars(int n, const unsigned long long* id, const float (*posUp)[6])
{
    if (n > kTagCars) n = kTagCars;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        EyeRender& e = g_pending.back();
        for (int i = 0; i < n; i++) {
            e.tcId[i] = id[i];
            for (int k = 0; k < 3; k++) e.tcPos[i][k] = posUp[i][k], e.tcUp[i][k] = posUp[i][3 + k];
        }
        e.nTag = n;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrSetFrameCars(int n, const unsigned long long* id, const float (*x16)[16])
{
    if (n > kOtherCars) n = kOtherCars;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        EyeRender& e = g_pending.back();
        for (int i = 0; i < n; i++) {
            e.ocId[i] = id[i];
            for (int r = 0; r < 3; r++)
                for (int c = 0; c < 3; c++) e.ocRot[i][r * 3 + c] = x16[i][r * 4 + c];
            for (int k = 0; k < 3; k++) e.ocPos[i][k] = x16[i][12 + k];
        }
        e.nCars = n;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrSetFrameJitter(float jx, float jy)
{
    AcquireSRWLockExclusive(&g_lock);
    if (!g_pending.empty() && g_pending.back().eye >= 0) {
        g_pending.back().jitNdc[0] = jx;
        g_pending.back().jitNdc[1] = jy;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void XrRenderSize(unsigned* w, unsigned* h)
{
    *w = g_w;
    *h = g_h;
}

EyeRender XrBeginGameFrame(bool stereo)
{
    EyeRender e{};
    AcquireSRWLockExclusive(&g_lock);
    e.frameNo = ++g_frameCounter;
    if (stereo && g_haveViews) {
        e.eye = g_nextEye;
        g_nextEye ^= 1;
        const XrView& v = g_latestViews[e.eye];
        ApplyPendingRecenter();
        XrVector3f p = v.pose.position;
        e.rpx = v.pose.position.x;
        e.rpy = v.pose.position.y;
        e.rpz = v.pose.position.z;
        e.rqx = v.pose.orientation.x;
        e.rqy = v.pose.orientation.y;
        e.rqz = v.pose.orientation.z;
        e.rqw = v.pose.orientation.w;
        e.oqx = e.rqx, e.oqy = e.rqy, e.oqz = e.rqz, e.oqw = e.rqw;
        const XrQuaternionf& wq = g_latestViews[1 - e.eye].pose.orientation;
        e.wqx = wq.x, e.wqy = wq.y, e.wqz = wq.z, e.wqw = wq.w;
        e.rtL = tanf(-v.fov.angleLeft), e.rtR = tanf(v.fov.angleRight);
        e.rtU = tanf(v.fov.angleUp), e.rtD = tanf(-v.fov.angleDown);
        // camera pose relative to the neutral pose: rotate by -yaw about +y
        float cs = cosf(-g_refYaw), sn = sinf(-g_refYaw);
        float dx = p.x - g_refPos.x, dy = p.y - g_refPos.y, dz = p.z - g_refPos.z;
        e.px = dx * cs + dz * sn;
        e.py = dy + g_seatUp;
        e.pz = -dx * sn + dz * cs - g_seatFwd;     // OpenXR forward is -z
        float hy = sinf(-g_refYaw * 0.5f), hw = cosf(-g_refYaw * 0.5f);   // yaw quaternion (0, hy, 0, hw)
        const XrQuaternionf& q = v.pose.orientation;
        e.qx = hw * q.x + hy * q.z;
        e.qy = hw * q.y + hy * q.w;
        e.qz = hw * q.z - hy * q.x;
        e.qw = hw * q.w - hy * q.y;
        if (g_perEye) {
            e.tanL = tanf(-v.fov.angleLeft);
            e.tanR = tanf(v.fov.angleRight);
            e.tanU = tanf(v.fov.angleUp);
            e.tanD = tanf(-v.fov.angleDown);
        } else {
            e.tanL = tanf(-g_renderFov.angleLeft);
            e.tanR = tanf(g_renderFov.angleRight);
            e.tanU = tanf(g_renderFov.angleUp);
            e.tanD = tanf(-g_renderFov.angleDown);
        }
        // canted: the same field of view as a symmetric frustum about an axis turned outward by
        // half the left / right difference. A ray at angle phi has its vertical tangent scaled by
        // cos(phi) / cos(phi - axis) on the turned image plane, most at the inner edge - the
        // vertical extent grows by that much so the eye's whole view is still covered.
        float cantAxis = 0.f, cantTanH = 0.f;
        e.pcant = 0.f;
        if (g_perEye && g_canted) {
            float aL = -v.fov.angleLeft, aR = v.fov.angleRight;
            float half = 0.5f * (aL + aR);
            cantAxis = 0.5f * (aR - aL);   // + = to the right
            e.pcant = cantAxis;
            float k = fmaxf(cosf(aL), cosf(aR)) / cosf(half);
            cantTanH = tanf(half);
            e.tanL = e.tanR = cantTanH;
            e.tanU = tanf(v.fov.angleUp) * k;
            e.tanD = tanf(-v.fov.angleDown) * k;
            // the game camera and the pose given to the compositor both turn about the eye's own
            // up axis (a right turn is a negative angle about +y in OpenXR). With the turn in the
            // game camera every matrix the game keeps describes the real eye image (FH5: its
            // temporal shadow filter ghosted the other eye's shadows otherwise).
            float ry = sinf(-0.5f * cantAxis), rw = cosf(-0.5f * cantAxis);
            float cx = e.rqx * rw - e.rqz * ry, cy = e.rqw * ry + e.rqy * rw, cz = e.rqx * ry + e.rqz * rw, cw = e.rqw * rw - e.rqy * ry;
            e.rqx = cx, e.rqy = cy, e.rqz = cz, e.rqw = cw;
            cx = e.qx * rw - e.qz * ry, cy = e.qw * ry + e.qy * rw, cz = e.qx * ry + e.qz * rw, cw = e.qw * rw - e.qy * ry;
            e.qx = cx, e.qy = cy, e.qz = cz, e.qw = cw;
            static LONG said;
            if (InterlockedIncrement(&said) <= 2)
                Log("xr: canted eye %d: axis %.2f deg, half-angle %.2f deg, tanH %.4f, tanV %.4f / %.4f (x%.3f), image shape %.4f", e.eye,
                    cantAxis * 57.29578f, half * 57.29578f, cantTanH, e.tanU, e.tanD, k, 2.f * cantTanH / (e.tanU + e.tanD));
        }
        // trim_top / trim_bottom: that share of the picture's height is not drawn
        if (cantTanH > 0.f && (g_trimTop > 0.f || g_trimBot > 0.f)) {
            float span = e.tanU + e.tanD;
            e.tanU -= span * g_trimTop;
            e.tanD -= span * g_trimBot;
            static LONG saidTrim;
            if (InterlockedIncrement(&saidTrim) <= 2)
                Log("xr: trimmed eye %d: up %.1f deg, down %.1f deg at the picture's centre (untrimmed %.1f), image shape %.4f", e.eye,
                    atanf(e.tanU) * 57.29578f, atanf(e.tanD) * 57.29578f, atanf(0.5f * span) * 57.29578f, 2.f * cantTanH / (e.tanU + e.tanD));
        }
        // trim_inner / trim_outer: that share of the picture's width is not drawn at the nose side / the temple side.
        // The left eye's nose side is its right edge, the right eye's its left edge. From here on tanL != tanR: every
        // use below takes the two sides as they are (no longer cantTanH for both).
        if (cantTanH > 0.f && (g_trimIn > 0.f || g_trimOut > 0.f)) {
            float span = e.tanL + e.tanR;
            float& nose = e.eye == 0 ? e.tanR : e.tanL;
            float& temple = e.eye == 0 ? e.tanL : e.tanR;
            nose -= span * g_trimIn;
            temple -= span * g_trimOut;
            static LONG saidSide;
            if (InterlockedIncrement(&saidSide) <= 2)
                Log("xr: side-trimmed eye %d: left %.1f deg, right %.1f deg of the canted axis (untrimmed %.1f each), image shape %.4f",
                    e.eye, atanf(e.tanL) * 57.29578f, atanf(e.tanR) * 57.29578f, atanf(cantTanH) * 57.29578f,
                    (e.tanL + e.tanR) / (e.tanU + e.tanD));
            // Unequal side trims leave the frustum off-centre again - the skewed view canted mode exists to avoid
            // (GrayHorizon 2026-12-11: trim_inner 13 / trim_outer 11 gave FH4 white puffs, smoke-like, in the right eye only -
            // the right eye leaning to its temple side; 12 / 12 none). The axis turns once more to the middle of
            // what is left, and the frustum is symmetric about it, as canted mode does for the eye's own FOV.
            if (fabsf(e.tanL - e.tanR) > 1e-4f) {
                float aL = atanf(e.tanL), aR = atanf(e.tanR);
                float ext = 0.5f * (aR - aL), half = 0.5f * (aL + aR);   // ext: + = to the right
                float k2 = fmaxf(cosf(aL), cosf(aR)) / cosf(half);
                e.tanL = e.tanR = cantTanH = tanf(half);
                e.tanU *= k2;
                e.tanD *= k2;
                float ry = sinf(-0.5f * ext), rw = cosf(-0.5f * ext);
                float cx = e.rqx * rw - e.rqz * ry, cy = e.rqw * ry + e.rqy * rw, cz = e.rqx * ry + e.rqz * rw, cw = e.rqw * rw - e.rqy * ry;
                e.rqx = cx, e.rqy = cy, e.rqz = cz, e.rqw = cw;
                cx = e.qx * rw - e.qz * ry, cy = e.qw * ry + e.qy * rw, cz = e.qx * ry + e.qz * rw, cw = e.qw * rw - e.qy * ry;
                e.qx = cx, e.qy = cy, e.qz = cz, e.qw = cw;
                cantAxis += ext;
                e.pcant = cantAxis;
                static LONG saidRe;
                if (InterlockedIncrement(&saidRe) <= 2)
                    Log("xr: side trim re-centred, eye %d: axis turned %+.2f deg more (now %.2f), %.1f deg each side, vertical x%.4f",
                        e.eye, ext * 57.29578f, cantAxis * 57.29578f, half * 57.29578f, k2);
            }
        }
        // The cull camera is symmetric at the settings aspect (swapchain size): pick the
        // vertical half-FOV whose frustum still reaches every edge of both eyes.
        float asp = g_h ? float(g_w) / float(g_h) : 1.f;
        // The UI is laid out for the settings screen as if it were centred straight ahead.
        // In per-eye mode each eye's image is off-centre, so shift (and scale) the UI in NDC
        // so every element lands at the same angle in both eyes: a UI point at x maps to the
        // direction tan = x * aspect * tanV, and the eye's projection maps that to a*x + b.
        e.hudA = 1.f;
        e.hudB = 0.f;
        if (g_perEye && g_h) {
            float w = e.tanL + e.tanR, tv = 0.5f * (e.tanU + e.tanD);
            e.hudA = 2.f * tv * (float(g_w) / float(g_h)) / w;
            e.hudB = (e.tanL - e.tanR) / w;
            // canted: straight ahead of the head lies off the image centre by the axis angle
            // (side trim: the picture's centre is off the axis too, by (tanR - tanL) / 2)
            if (cantTanH > 0.f) e.hudB = (2.f * tanf(-cantAxis) - (e.tanR - e.tanL)) / w;
        }
        // HUD depth: the game draws its HUD at the same spot for both eyes, i.e. at infinity,
        // which fights with close cockpit parts (it covers the wheel in one eye only). Shift it
        // per eye so it converges at hud_depth metres: half the IPD at that distance, as NDC.
        e.hudDepthB = 0.f;
        if (g_hudDepth > 0.05f) {
            const XrVector3f& pa = g_latestViews[0].pose.position;
            const XrVector3f& pb = g_latestViews[1].pose.position;
            float ipd = sqrtf((pa.x - pb.x) * (pa.x - pb.x) + (pa.y - pb.y) * (pa.y - pb.y) + (pa.z - pb.z) * (pa.z - pb.z));
            if (ipd > 0.04f && ipd < 0.09f)
                e.hudDepthB = (e.eye == 0 ? 1.f : -1.f) * (2.f / (e.tanL + e.tanR)) * (0.5f * ipd) / g_hudDepth;
        }
        e.cullTan = 0.f;
        e.cullAspect = 0.f;
        for (const XrView& w : g_latestViews) {
            float h = fmaxf(tanf(-w.fov.angleLeft), tanf(w.fov.angleRight)) / asp;
            float u = fmaxf(tanf(w.fov.angleUp), tanf(-w.fov.angleDown));
            e.cullTan = fmaxf(e.cullTan, fmaxf(h, u));
        }
        // canted: the cull camera looks along the turned axis; cover the turned image with a margin
        // (FH5: the exact frustum cut the car body off at the sides)
        // 2026-10-07: FH6 picks detail levels by this FOV too. As tall as the eye really sees, and wide
        // enough through the camera's ASPECT instead (was 146 deg: cars dithered / dark far too early).
        if (cantTanH > 0.f) {
            e.cullTan = fmaxf(tanf(v.fov.angleUp), tanf(-v.fov.angleDown));
            if (g_fullH) e.cullTan = fminf(e.cullTan, fmaxf(e.tanU, e.tanD));   // trimmed: no taller than the picture
            // (side trim: the cull camera stays symmetric about the axis - as wide as the wider side that is left)
            e.cullAspect = 1.06f * (g_fullW ? fmaxf(e.tanL, e.tanR) : cantTanH) / e.cullTan;
        }
    } else {
        e.eye = -1;
    }
    g_pending.push_back(e);
    while (g_pending.size() > 6) g_pending.pop_front();   // Present not keeping up: resync
    ReleaseSRWLockExclusive(&g_lock);
    return e;
}

bool XrPeekRenderFrame(EyeRender* out)
{
    AcquireSRWLockShared(&g_lock);
    bool ok = !g_pending.empty();
    if (ok) *out = g_pending.front();
    ReleaseSRWLockShared(&g_lock);
    return ok;
}

// VR off ends the OpenXR session (2026-12-05, vr_off_ends_session=1): every swapchain, both spaces and the session go,
// and VR on makes a new one (Init again; the instance, device and command lists stay). Besides a clean stop, a new
// session resets what API layers keep per session: OpenXR Toolkit takes GPU timer slots for every swapchain image and
// never gives them back - its 512 ran out after ~20 swapchains in a session and every xrEndFrame failed (FH6 with live
// headset size changes, 2026-12-05). Between frames, on the Present thread.
void RelD3D(IUnknown*& u) { if (u) u->Release(), u = nullptr; }
template <class T> void Rel(T*& t) { IUnknown* u = t; RelD3D(u); t = nullptr; }
void XrSessionTeardown(const char* why = "VR off")
{
    if (!g_sess) return;
    ULONGLONG t0 = GetTickCount64();
    WarpRelease();
    if (g_frameBegun) EndXrFrame(nullptr);   // (a half pair: ended empty)
    if (g_endPending && g_endDone) WaitForSingleObject(g_endDone, 1000);
    UINT64 last = g_fenceNext - 1;
    if (g_fence && last && g_fence->GetCompletedValue() < last) {
        g_fence->SetEventOnCompletion(last, g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 2000);
    }
    bool wasRunning = g_running;
    g_running = false;   // the wait thread holds off (WaitThreadMain: until a session runs again)
    bool wtHeld = g_waitThread > 0 && g_wtReady && WaitForSingleObject(g_wtReady, 1000) == WAIT_OBJECT_0;   // its frame state taken
    int polls = 0;
    if (wasRunning) {
        p_xrRequestExitSession(g_sess);
        while (polls++ < 200 && g_state != XR_SESSION_STATE_STOPPING && g_state != XR_SESSION_STATE_IDLE &&
               g_state != XR_SESSION_STATE_EXITING && g_state != XR_SESSION_STATE_LOSS_PENDING) {
            PollEvents();   // (STOPPING there ends the session: xrEndSession)
            if (g_state != XR_SESSION_STATE_STOPPING) Sleep(10);
        }
    }
    auto kill = [](Swap& sw) {
        if (sw.h) p_xrDestroySwapchain(sw.h);
        sw = Swap();
    };
    for (auto& sw : g_swap) kill(sw);
    for (auto& sw : g_panelSwap) kill(sw);
    for (auto& sw : g_plainSwap) kill(sw);
    kill(g_trimSwap);
    kill(g_toastSwap);
    kill(g_keepSwap);
    g_keepReady = false;
    kill(g_menuSwap);
    photo::Teardown();
    for (auto& g : g_swapGrave)
        if (g.h) p_xrDestroySwapchain(g.h), g.h = XR_NULL_HANDLE;
    // what was made over their images (Init makes it again)
    Rel(g_plainRtvHeap), Rel(g_plainSrvHeap), Rel(g_plainPso);
    g_plainHave[0] = g_plainHave[1] = false, g_plainFailed = false;
    Rel(g_fx.rs), Rel(g_fx.pso), Rel(g_fx.srvHeap), Rel(g_fx.rtvHeap), Rel(g_fx.psoHud), Rel(g_fx.eyeRtvHeap), Rel(g_fx.rsEye), Rel(g_fx.psoEye);
    for (auto& st : g_fx.staging) Rel(st);
    g_fx = PanelFx{};
    for (auto& u : g_toastUp) Rel(u);
    for (auto& u : g_menuUp) Rel(u);
#ifdef GH_RESHADE_XR
    for (auto& t : g_rsTrack) t = RsTrack{};
    g_rsCleanHave[0] = g_rsCleanHave[1] = false;
#endif
    if (g_viewSpace) p_xrDestroySpace(g_viewSpace), g_viewSpace = XR_NULL_HANDLE;
    if (g_space) p_xrDestroySpace(g_space), g_space = XR_NULL_HANDLE;
    XrResult r = p_xrDestroySession(g_sess);
    g_sess = XR_NULL_HANDLE;
    g_state = XR_SESSION_STATE_UNKNOWN;
    g_haveViews = false, g_haveEye[0] = g_haveEye[1] = false, g_nothingNamed = false;
    g_recenterPending = true;   // (a new LOCAL space)
    if (wtHeld) SetEvent(g_wtConsumed);   // the wait thread waits for the new session to run
    g_swapImagesMade = 0;
    g_restartFromW = g_ow, g_restartFromH = g_oh;
    g_eyeKept[0] = g_eyeKept[1] = false;
    g_stereoSinceMono = false;   // (the new swapchains hold no 3D picture yet)
    g_keep[0].no = g_keep[1].no = -1000;
    Log("xr: %s - the OpenXR session ended (%s%s, %llu ms); VR on makes a new one", why, r == XR_SUCCESS ? "destroyed" : "destroy failed",
        wasRunning ? (polls < 200 ? ", stopped first" : ", did not stop in 2 s") : "", GetTickCount64() - t0);
}

// Called from the Present hook, before the real Present.
void XrOnPresent(IDXGISwapChain* sc0, ID3D12CommandQueue* gameQueue)
{
    if (!g_autoXrDone && g_startEarly && !g_sawResize && gameQueue) {
        DXGI_SWAP_CHAIN_DESC d{};
        if (SUCCEEDED(sc0->GetDesc(&d))) {
            static UINT loggedW, loggedH;
            if (!g_earlyW || (d.BufferDesc.Width == g_earlyW && d.BufferDesc.Height == g_earlyH)) {
                g_sawResize = true;
                Log("auto-start: game swapchain %ux%u at boot - starting early", d.BufferDesc.Width, d.BufferDesc.Height);
            } else if (d.BufferDesc.Width != loggedW || d.BufferDesc.Height != loggedH) {
                loggedW = d.BufferDesc.Width;
                loggedH = d.BufferDesc.Height;
                Log("auto-start: game swapchain %ux%u, waiting for %ux%u", loggedW, loggedH, g_earlyW, g_earlyH);
            }
        }
    }
    if (!g_autoXrDone && g_sawResize && !g_failed && gameQueue) {
        g_autoXrDone = true;
        g_xrEnabled = true;
        Log("auto-start: OpenXR output ON (after the game's boot resize)");
    }
    {   // VR off: the session ends (XrSessionTeardown; vr_off_ends_session=0 keeps it, as before 2026-12-05)
        static int endsSession = -1;
        if (endsSession < 0) {
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            endsSession = GetPrivateProfileIntW(L"settings", L"vr_off_ends_session", 1, ini) != 0;
        }
        if (!g_xrEnabled && g_sess && endsSession) XrSessionTeardown();
        // the restart waits until the game has made no new views for 1 s (it does after a resize; one made while the
        // Toolkit hooks the new session throws in it - FH5 2026-12-16), 10 s at most
        // "quiet": a whole second with no more views per frame than the game's quietest second of the 30 before, 2 a
        // frame more at most. Per frame, not per second: FH5 makes ~16 views every frame, and while the restart waits
        // (nothing to the headset) it runs at twice the rate - per second it never looked quiet (2026-12-16: 10 s blank)
        if (g_endFailRun >= 45 && g_sess && g_xrEnabled && !g_xrRestartWanted) {
            Log("xr: xrEndFrame failed %ld times in a row (XR_ERROR_RUNTIME_FAILURE)%s - VR restarts with a new session",
                (LONG)g_endFailRun, ToolkitActive() ? " - OpenXR Toolkit's timer slots, most likely" : "");
            g_xrRestartWanted = true;
        }
        static ULONGLONG restartFrom, secAt;
        static LONG secCount, secFrames;
        static float perFrame[30], lastPf = -1.f;
        static int secN;
        {
            ULONGLONG now = GetTickCount64();
            secFrames++;
            if (!secAt) secAt = now, secCount = DxViewCount(), secFrames = 0;
            else if (now - secAt >= 1000 && secFrames > 0) {
                LONG c = DxViewCount();
                lastPf = float(c - secCount) / float(secFrames);
                secCount = c, secAt = now, secFrames = 0;
                if (!g_xrRestartWanted) perFrame[secN++ % 30] = lastPf;   // the baseline: not the burst being waited out
            }
        }
        bool restartNow = true;
        if (g_xrRestartWanted && g_sess && g_xrEnabled) {
            ULONGLONG now = GetTickCount64();
            if (!restartFrom) restartFrom = now, lastPf = -1.f;   // a whole second from now on
            float floor = 0.f;
            for (int i = 0; i < (secN < 30 ? secN : 30); i++) floor = i == 0 || perFrame[i] < floor ? perFrame[i] : floor;
            bool quiet = lastPf >= 0.f && lastPf <= floor * 1.25f + 2.f;
            if (!quiet && now - restartFrom < 10000) restartNow = false;
            else Log("xr: VR restart for OpenXR Toolkit after %llu ms (the game's views %s: %.1f per frame in the last second, %.1f usual)",
                     now - restartFrom, quiet ? "quiet" : "still being made - waited 10 s", lastPf, floor);
        }
        if (restartNow) {
            if (g_xrRestartWanted && g_sess && g_xrEnabled) g_restartToolkit = ToolkitActive(), InterlockedExchange(&g_endFailRun, 0);   // (the notice says why)
            if (g_xrRestartWanted && g_sess && g_xrEnabled) XrSessionTeardown("a live headset size change (OpenXR Toolkit's timer slots)");
            g_xrRestartWanted = false;   // (the new session below is made at the new size)
            restartFrom = 0;
        }
    }
    if (!g_xrEnabled || g_failed || !gameQueue) return;
    IDXGISwapChain3* sc = nullptr;
    if (FAILED(sc0->QueryInterface(IID_PPV_ARGS(&sc)))) return;
    if (!g_sess) {
        g_queue = gameQueue;
        g_noHmd = false;
        if (!Init(sc)) {
            g_lastNoHmd = g_noHmd;
            if (g_noHmd) {
                g_xrEnabled = false;
                Log("xr: no headset available - staying on the monitor (F8 to retry)");
                sc->Release();
                return;
            }
            g_failed = true;
            Log("xr: init failed - XR disabled for this run");
            sc->Release();
            return;
        }
    }
    PollEvents();
    {
        static ULONGLONG lastCheck;
        ULONGLONG now = GetTickCount64();
        if (now - lastCheck > 1000) {
            lastCheck = now;
            LoadPanels(false);
        }
    }
    {
        // the game's picture no longer the size / format the headset images were made for (it resized while VR ran):
        // copying it into them is undefined in D3D12 - made again where possible, else nothing is shown (FH4 port)
        if (DxUpscalerPending()) {   // live upscaler / DLSS preset (menu): once every list sent so far has finished
            UINT64 lastF = g_fenceNext - 1;
            if (lastF && g_fence->GetCompletedValue() < lastF) {
                g_fence->SetEventOnCompletion(lastF, g_fenceEvt);
                WaitForSingleObject(g_fenceEvt, 2000);
            }
            DxApplyUpscaler(g_ow, g_oh);
        }
        if (g_halfReq >= 0 && !g_frameBegun) {   // half rate on / off (menu), between headset frames
            LONG want = InterlockedExchange(&g_halfReq, -1);
            UINT64 lastF = g_fenceNext - 1;
            if (lastF && g_fence->GetCompletedValue() < lastF) {
                g_fence->SetEventOnCompletion(lastF, g_fenceEvt);
                WaitForSingleObject(g_fenceEvt, 2000);
            }
            XrApplyHalfRate(want == 1);
        }
        if (g_paceReq >= 0 && !g_frameBegun) {   // full rate for drone / 3D menus (XrRequestFullPace), between headset frames
            LONG want = InterlockedExchange(&g_paceReq, -1);
            g_paceFull = want == 1;
            if (g_halfRate && g_halfPace == g_paceFull) {
                UINT64 lastF = g_fenceNext - 1;
                if (lastF && g_fence->GetCompletedValue() < lastF) {
                    g_fence->SetEventOnCompletion(lastF, g_fenceEvt);
                    WaitForSingleObject(g_fenceEvt, 2000);
                }
                ApplyPace(!g_paceFull, true);
            }
        }
        DXGI_SWAP_CHAIN_DESC d{};
        bool got = SUCCEEDED(sc->GetDesc(&d));
        bool same = got && d.BufferDesc.Width == g_w && d.BufferDesc.Height == g_h && d.BufferDesc.Format == g_fmt;
        {   // (live headset image size: the upscaler's output asked to change with the render size the same)
            unsigned uow = 0, uoh = 0;
            if (same && DxUpscaleOutput(&uow, &uoh) && (uow != g_ow || uoh != g_oh)) same = false;
        }
        XrSwapGraveTick();
        // full rate: a pair is begun at the left eye and ended at the right one - a size change in between would wait for a
        // frame that never ends (no picture goes on while the sizes differ: froze, 12-04). The half pair ends empty first.
        if (!same && got && d.BufferDesc.Format == g_fmt && g_frameBegun) {
            WarpRelease();
            EndXrFrame(nullptr);
            Log("xr: a stereo pair left half done by the size change - ended empty");
        }
        if (!same && got && d.BufferDesc.Format == g_fmt && !g_frameBegun && XrGameResized(d.BufferDesc.Width, d.BufferDesc.Height))
            same = true;
        static bool wasSame = true;
        if (same != wasSame) {
            wasSame = same;
            if (!same)
                Log("xr: the game's picture is now %ux%u format %d, the headset images were made for %ux%u format %d - "
                    "nothing goes to the headset until they match again",
                    d.BufferDesc.Width, d.BufferDesc.Height, (int)d.BufferDesc.Format, g_w, g_h, (int)g_fmt);
            else
                Log("xr: the game's picture matches the headset images again");
        }
        if (!same && g_running) {
            AcquireSRWLockExclusive(&g_lock);   // this frame's entry goes too, or the queue would grow by one each frame
            if (!g_pending.empty()) g_pending.pop_front();
            ReleaseSRWLockExclusive(&g_lock);
            sc->Release();
            return;
        }
    }
    if (g_running) {
        EyeRender e{};
        e.eye = -1;
        AcquireSRWLockExclusive(&g_lock);
        g_qDepthSum += g_pending.size();
        g_qDepthN++;
        if (g_pending.size() < g_qDepthMin) g_qDepthMin = UINT(g_pending.size());
        if (g_pending.size() > g_qDepthMax) g_qDepthMax = UINT(g_pending.size());
        bool hold = false;   // skip this image without taking a label (queue one short)
        {
            // Queue slip guard. Every image must carry the label of the camera update it was
            // rendered from; the queue at Present then holds exactly g_queueTarget entries (2 in
            // every healthy FH6 log, in 3D and in flat frames alike). Around menus FH6 can update
            // without presenting (one too many: every image gets an older frame's label) or the
            // other way round (one too few, 2026-10-02 14:51: every image gets the NEXT frame's
            // label = the other eye). Either way the eyes look too far apart / swapped. Checked
            // continuously: when the average length over a quarter second of 3D, rounded, is off
            // target two windows running, it is corrected - stale entries dropped, or images held back.
            // The windows are timed, not counted: 144 images were 3 s at 90 fps and 6-7 s when the
            // game fell to 45 fps, and those rate changes are what slip it while driving (issue #6,
            // 2026-10-24: Pimax Dream Air + wheel, swapped eyes for seconds at a time, ~18 slips in 4 min).
            // (The first guard learned its target and once learned the wrong one.)
            static double winSum;
            static int winN, offWins, lastOff;
            static ULONGLONG winStart;
            double depth = double(g_pending.size());
            bool stereoFront = !g_pending.empty() && g_pending.front().eye >= 0;
            const bool stereoRaw = stereoFront;   // before the rewind pause below
            // rewind runs one frame shorter by itself (queue 1 with the right labels, 15:01
            // 2026-10-02: "correcting" it every 3 s flashed doubled eyes) and goes back to 2
            // when it ends: no checks during it or for a second after
            bool rewinding = GetTickCount64() - g_rewindMs < 400;
            static bool wasStereoRaw;
            static ULONGLONG backAt;   // when 3D last came back from flat frames
            if (stereoRaw && !wasStereoRaw) backAt = GetTickCount64();
            wasStereoRaw = stereoRaw;
            // the rewind pause is for rewinds played back in 3D; one that ran behind a flat menu (MulliganMenu) is over
            // when 3D comes back - FH6 then slips every time, and the pause only kept the eyes swapped longer
            if (rewinding && GetTickCount64() - backAt > 2000) stereoFront = false;
            // just back in 3D (after a menu, a cutscene or a rewind): the queue slips here if anywhere, so for 2 s the
            // guard looks at 12-frame windows instead of a quarter second - a slip is put right after ~1/3 s or less
            // (2026-10-18: eyes swapped for about a second after a rewind, until the game itself went back to 2)
            static bool wasStereoFront;
            static ULONGLONG fastUntil;
            ULONGLONG nowMs = GetTickCount64();
            if (stereoFront && !wasStereoFront) {
                fastUntil = nowMs + 2000;
                winSum = 0, winN = 0, offWins = 0, lastOff = 0;
            }
            wasStereoFront = stereoFront;
            const bool fast = nowMs < fastUntil;
            // rewind playback presents each camera frame twice (~72 updates/s against 144
            // presents): every other image finds the queue empty. Sent as a flat frame it
            // abandoned the half-done pair (GrayHorizon: rewind went flat, then crossed eyes); it is
            // the previous image again, so it is simply skipped and the pair carries on. Only
            // one in a row: a camera that really stopped still goes flat.
            static int emptyRun;
            if (rewinding && g_pending.empty() && g_lastWasStereo && emptyRun == 0) {
                emptyRun++;
                g_rewindSkips++;
                hold = true;
            } else {
                emptyRun = 0;
            }
            static LONG64 guardTag = -1;
            static int guardOff, guardRun, guardLive;
            if (g_eyeTagGuard && stereoFront) {
                LONG64 tag = g_rtTag;
                if (tag >= 0 && tag != guardTag) {
                    guardTag = tag;
                    guardLive = 16;   // (a run of presents without a new tag hands over to the queue guard)
                    int off = int(unsigned(tag >> 1) - g_pending.front().frameNo);
                    guardRun = off && off == guardOff ? guardRun + 1 : 0;
                    guardOff = off;
                } else if (guardLive > 0) {
                    guardLive--;
                }
            }
            if (g_holdPresents > 0) {
                g_holdPresents--;
                hold = true;
            } else if (g_eyeTagGuard && stereoFront && guardLive > 0) {
                winSum = 0, winN = 0, offWins = 0, lastOff = 0;
                // (also while rewinding, GrayHorizon 2026-12-10: a rewind played in 3D - MulliganMenu, menu_view - kept the eyes swapped
                // the whole time; the tags are exact, only the queue-length guard below misreads a rewind)
                if (guardRun >= (rewinding ? 4 : 3) && guardOff >= -2 && guardOff <= 2) {
                    static LONG saidGuard;
                    bool say = InterlockedIncrement(&saidGuard) <= 60;
                    if (guardOff > 0) {
                        size_t before = g_pending.size();
                        for (int i = 0; i < guardOff && g_pending.size() > 1; i++) g_pending.pop_front();
                        if (say) Log("eye tag guard: labels %d frame(s) old - dropped, queue %zu -> %zu", guardOff, before, g_pending.size());
                    } else {
                        g_holdPresents = -guardOff - 1;
                        hold = true;
                        if (say) Log("eye tag guard: labels %d frame(s) ahead - holding back", -guardOff);
                    }
                    guardRun = 0;
                }
            } else if (stereoFront) {
                if (!winN) winStart = nowMs;
                winSum += depth;
                if (fast ? ++winN >= 12 : ++winN >= 8 && nowMs - winStart >= 250) {
                    double avg = winSum / winN;
                    int off = int(floor(avg + 0.5)) - g_queueTarget;
                    offWins = off && off == lastOff ? offWins + 1 : (off ? 1 : 0);
                    lastOff = off;
                    if (offWins >= 2) {
                        if (off > 0) {
                            size_t before = g_pending.size();
                            for (int i = 0; i < off && g_pending.size() > 1; i++) g_pending.pop_front();
                            Log("xr: frame queue %.2f, should be %d - dropped %d stale frame(s), queue %zu -> %zu%s", avg,
                                g_queueTarget, off, before, g_pending.size(), fast ? " (just back in 3D)" : "");
                        } else {
                            g_holdPresents = -off - 1;
                            hold = true;
                            Log("xr: frame queue %.2f, should be %d - holding back %d image(s)%s", avg, g_queueTarget, -off,
                                fast ? " (just back in 3D)" : "");
                        }
                        offWins = 0;
                        lastOff = 0;
                    }
                    winSum = 0;
                    winN = 0;
                }
            } else {
                winSum = 0;
                winN = 0;
                offWins = 0;
            }
        }
        if (hold && g_pending.empty()) {   // rewind double: keep the half pair, submit nothing
            ReleaseSRWLockExclusive(&g_lock);
            sc->Release();
            return;
        }
        if (hold) {
            ReleaseSRWLockExclusive(&g_lock);
            if (g_frameBegun) EndXrFrame(nullptr);   // abandon the half pair it belonged to
            g_desync++;
            sc->Release();
            return;
        }
        if (!g_pending.empty()) {
            e = g_pending.front();
            g_pending.pop_front();
        }
        {   // eye tag: the render thread's frame against the label this image gets
            static LONG64 lastTag = -1;
            static int tagLastOff = 99;
            static bool tidSaid;
            static LONG said;
            LONG64 tag = g_rtTag;
            if (e.eye >= 0) {
                if (tag < 0 || tag == lastTag) {
                    g_tagNone++;
                } else {
                    int off = int(unsigned(tag >> 1) - e.frameNo);
                    if (off >= -2 && off <= 2) g_tagOff[off + 2]++;
                    else g_tagFar++;
                    if (int(tag & 1) != e.eye) g_tagEyeDiff++;
                    if (off != tagLastOff) {
                        if (tagLastOff != 99) {
                            g_tagChanges++;
                            if (InterlockedIncrement(&said) <= 60)
                                Log("eye tag: offset %+d -> %+d (render thread on frame %u, %s eye; label frame %u, %s eye; queue %zu left)",
                                    tagLastOff, off, unsigned(tag >> 1), tag & 1 ? "right" : "left", e.frameNo,
                                    e.eye ? "right" : "left", g_pending.size());
                        }
                        tagLastOff = off;
                    }
                }
                if (!tidSaid && tag >= 0) {
                    tidSaid = true;
                    Log("eye tag: command on thread %lu, Present on thread %lu", g_rtTid, GetCurrentThreadId());
                }
            }
            lastTag = tag;
        }
        ReleaseSRWLockExclusive(&g_lock);
        g_lastWasStereo = e.eye >= 0;
        if (e.eye < 0) {
            if (g_frameBegun) EndXrFrame(nullptr);   // abandon a half pair
            SubmitMono(sc);
        } else {
            SubmitStereoEye(sc, e);
        }
    }
    sc->Release();
}

// --- performance summary ----------------------------------------------------------------------
// What the 5 s report lines hold, boiled down for someone who does not read logs: how close the
// game runs to the headset's rate and whether the GPU is what holds it back. A "window" is one
// report interval spent in VR driving (stereo frames, hardly any flat ones).
struct PerfWin {
    float pairs;        // stereo pairs per second
    float gpu;          // GPU load, average over the window (-1 = no reading)
    unsigned gpuMax;
    unsigned tod;       // local time of day, seconds
    float up;           // the upscale stage's GPU ms per eye picture (-1 = none: no upscaler, or no reading)
    float cpu;          // the Present thread's CPU ms per game frame (g_ftCpuMs; -1 = not measured)
    float temp, tempMax;   // GPU temperature, C: average and highest in the window (0 = no reading)
};
std::vector<PerfWin> g_perf;
SRWLOCK g_perfLock = SRWLOCK_INIT;
ULONGLONG g_perfLastMs;
// (live changes, FH4 port 2026-12-04) the size / rate changed while VR runs: the measurements start over, 20 s on
size_t g_perfFrom;
void XrPerfRestart(const char* why)
{
    AcquireSRWLockExclusive(&g_perfLock);
    g_perfFrom = g_perf.size() + 4;
    ReleaseSRWLockExclusive(&g_perfLock);
    Log("perf: measuring afresh (%s) - from 20 s on", why);
}

float PerfTarget()   // stereo pairs per second the headset asks for (0 = not known yet)
{
    // the headset's own refresh: the shortest period of the session, not the current one - SteamVR stretches that to
    // 1/2 - 1/5 of the refresh when the game falls behind, and the stats then read "98% at full rate, GPU has room" for a
    // PC making 30 of 72 pairs/s (issue #15, 2026-11-07)
    XrDuration p = g_periodRef ? g_periodRef : g_fs.predictedDisplayPeriod;
    if (p <= 0) return 0.f;
    float hz = 1e9f / float(p);
    return g_halfPace ? hz * 0.5f : hz;
}

// GPU load (%): kGpuLimit, from which the GPU counts as what limits (the typical load in the windows below full rate);
// kGpuAim, what sizes are aimed at - for the busiest tenth of the drive's 5 s windows, so a demanding stretch (a town,
// rain) counts and a quiet drive does not give a size that drops frames in town. The two eyes are alternating frames, so
// frames drop a little before the load reads 100%; how far before differs per game (it was 80% / 78% of the typical
// load for all three until 2026-10-23, 20 points short of where FH4 dropped frames):
//   FH4 (RTX 5090, DLAA, 2026-10-23): full rate held at 96-97%, frames dropped from 95%.
//   FH5 (2026-10-23): full rate held at 86-89%, never pushed further.
//   FH6 (2026-10-07): 63 of 72 pairs/s at 86%; 25% fewer pixels gave 71 of 72 at 87% - on much older code.
//   FH6 (RTX 5090, TAA at the full size, 2026-10-23): full rate held at 90% (53 of 60 windows), frames dropped from
//   93-96% - as FH4. At 85 / 84 learning mode shrank the picture twice for nothing.
// kGpuAim 92 for FH4/5/6, 88 for FH3 (GrayHorizon 2026-12-16: FH4 dropped from 95%, FH6 from 93-96%)
const float kGpuLimit = 90.f, kGpuAim = 92.f, kGpuRoom = kGpuLimit - 10.f, kGpuFull = kGpuLimit;

struct PerfSum {
    size_t n;
    float target, aim, median, low, fullPct; // target: pairs/s the headset asks for; aim (what the counter should hit),
                                             // median, lowest window: submits/s (PairsShown for the readouts); % at full rate
    bool gpu;
    float gpuMed, gpuSlow;                   // typical load; typical load in the windows below full rate
    float upMed;                             // typical upscale stage GPU ms per eye picture (0 = not measured)
    float busyMed;                           // typical GPU ms per eye picture: each window's load at its own rate (0 = none)
    float busyP90, gpuP90;                   // the same and the load, for the busiest tenth of the windows
    float cpuMed, cpuP90;                    // the Present thread's CPU ms per game frame: typical, busiest tenth (0 = none)
    unsigned gpuPeak, lowTod;
    float tempAvg, tempMax;                  // GPU temperature, C (0 = no reading)
    const char* verdict;
};

float PerfMedian(std::vector<float>& v)
{
    if (v.empty()) return 0.f;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// what all but the busiest (1 - q) of the windows stay at or under (q = 0.9: the busiest tenth left out)
float PerfPct(std::vector<float> v, float q)
{
    if (v.empty()) return 0.f;
    std::sort(v.begin(), v.end());
    size_t i = size_t(q * float(v.size()));
    return v[i < v.size() ? i : v.size() - 1];
}

// the last `last` windows (0 = the whole session); caller holds g_perfLock
PerfSum PerfSummarise(size_t last)
{
    PerfSum s{};
    size_t from = last && g_perf.size() > last ? g_perf.size() - last : 0;
    if (last && from < g_perfFrom) from = (std::min)(g_perfFrom, g_perf.size());   // (only since the last live change)
    s.n = g_perf.size() - from;
    s.verdict = "no VR driving measured yet";
    if (!s.n) return s;
    std::vector<float> pairs, gpu, gpuSlow, ups, busy, cpu;
    float best = 0.f;
    for (size_t i = from; i < g_perf.size(); i++) best = (std::max)(best, g_perf[i].pairs);
    s.target = PerfTarget();
    if (s.target <= 0.f) s.target = best * EyesPerFrame() * 0.5f;   // headset rate unknown: the best window stands in (in pairs, as PerfTarget)
    s.aim = SubmitAim(s.target);             // half rate: one submit per refresh, twice PerfTarget
    s.low = 1e9f;
    size_t full = 0, temps = 0;
    double tempSum = 0;
    for (size_t i = from; i < g_perf.size(); i++) {
        const PerfWin& w = g_perf[i];
        pairs.push_back(w.pairs);
        if (w.up > 0.f) ups.push_back(w.up);
        if (w.cpu > 0.f) cpu.push_back(w.cpu);
        if (w.temp > 0.f) tempSum += w.temp, temps++, s.tempMax = (std::max)(s.tempMax, w.tempMax);
        if (w.gpu >= 0.f && w.pairs > 0.f) busy.push_back(w.gpu / 100.f * 1000.f / (EyesPerFrame() * w.pairs));
        bool ok = s.aim > 0.f && w.pairs >= 0.97f * s.aim;
        if (ok) full++;
        if (w.pairs < s.low) s.low = w.pairs, s.lowTod = w.tod;
        if (w.gpu >= 0.f) {
            gpu.push_back(w.gpu);
            if (!ok) gpuSlow.push_back(w.gpu);
            s.gpuPeak = (std::max)(s.gpuPeak, w.gpuMax);
        }
    }
    s.median = PerfMedian(pairs);
    s.fullPct = 100.f * float(full) / float(s.n);
    s.gpu = !gpu.empty();
    s.gpuMed = PerfMedian(gpu);
    s.tempAvg = temps ? float(tempSum / double(temps)) : 0.f;
    s.gpuSlow = PerfMedian(gpuSlow);
    s.upMed = PerfMedian(ups);
    s.busyMed = PerfMedian(busy);
    s.busyP90 = PerfPct(busy, 0.9f);
    s.gpuP90 = PerfPct(gpu, 0.9f);
    s.cpuMed = PerfMedian(cpu);
    s.cpuP90 = PerfPct(cpu, 0.9f);
    if (s.fullPct >= 90.f) {
        s.verdict = !s.gpu ? (g_halfRate ? (g_afrWarp ? "Full rate with frame generation" : "Full rate at half rate") : "Full rate")
                    : s.gpuMed < kGpuRoom ? "GPU has room: resolution or settings can go up"
                    : s.gpuMed < kGpuFull ? (g_halfRate ? (g_afrWarp ? "Frame generation with a little GPU to spare" : "Half rate with a little GPU to spare") : "Full rate with a little GPU to spare")
                    : (g_halfRate ? (g_afrWarp ? "Frame generation, GPU at its limit" : "Half rate, GPU at its limit") : "Full rate, GPU at its limit");
    } else if (!s.gpu) {
        s.verdict = "Below full rate (no GPU reading on this card)";
    } else if (!gpuSlow.empty() && s.gpuSlow >= kGpuLimit) {
        s.verdict = "GPU-limited: lower the resolution or a graphics setting";
    } else {
        s.verdict = "Limited by the CPU: reduce graphics quality settings";
    }
    return s;
}


// Rate check (FH6 2026-11-30; all four 2026-12-16): would full rate fit this PC. In these mods each game frame renders one
// eye at both rates, so a game frame costs the same; only the time it gets differs (full rate: half the refresh period).
// CPU: the Present thread's own work per frame (s.cpuMed / cpuP90, FH6's frame timing) against that half period - a
// floor, so "out of reach" is certain and "fits" still wants a full-rate drive to confirm. Without a reading (all four time it since 12-17; was FH3 / FH4
// / FH5), a drive at full rate tells it: the headset's rate missed while the GPU was below its limit is the CPU (or the
// game) - at a drive at half rate there is nothing to tell. GPU: this drive's GPU ms per eye picture against what full
// rate allows at kGpuAim; past it, full rate needs a smaller picture or render scale (learning mode at full rate finds
// that size). kind: 0 not measured, 1 CPU out of reach, 2 CPU borderline, 3 fits, 4 fits the CPU but not this picture
// on the GPU.
int g_rateKind;
char g_rateText[200];
// The performance summary in the menu's language, with an English copy beside it for support (2026-12-17, GrayHorizon):
// <mod>_stats.txt and <mod>_stats_en.txt. While the translated one is written, PerfTr gives a string of it in that
// language, PerfF writes a line with a translated format (a translation may number its arguments) and PerfS formats into
// a buffer. The log, and the other thread's uses, stay English (thread-local).
thread_local bool g_perfTr;
const char* PerfTr(const char* en) { return g_perfTr ? GhTr(en) : en; }
void PerfF(FILE* f, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    const char* t = g_perfTr ? GhTr(fmt) : fmt;
    if (t != fmt) _vfprintf_p(f, t, ap);
    else vfprintf(f, fmt, ap);
    va_end(ap);
}
void PerfS(char* buf, size_t n, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (g_perfTr) GhVFmt(buf, n, fmt, ap);
    else vsnprintf(buf, n, fmt, ap);
    if (n) buf[n - 1] = 0;
    va_end(ap);
}
int RateCheck(const PerfSum& s, char* out, size_t cap)
{
    XrDuration p = g_periodRef ? g_periodRef : g_fs.predictedDisplayPeriod;
    if (p <= 0 || (s.cpuMed <= 0.f && (g_halfRate || s.target <= 0.f || !s.gpu))) {
        PerfS(out, cap, "%s", PerfTr(g_halfRate && p > 0 ? "not measured at half rate (no CPU reading yet)" : "not measured yet"));
        return 0;
    }
    double hz = 1e9 / double(p), full = 500.0 / hz;   // ms per game frame at full rate
    double gpuAllow = full * kGpuAim / 100.0, gpuNeed = s.busyP90 > 0.f ? double(s.busyP90) : double(s.busyMed);
    int kind;
    char cpu[240], gpu[160] = "";
    bool heldBack = false;   // the CPU time says it fits, but this full-rate drive missed the rate with the GPU not at its limit
    if (s.cpuMed > 0.f) {
        if (s.cpuMed > full * 0.97) kind = 1;
        else if (s.cpuP90 > full * 0.85) kind = 2;
        else if (gpuNeed > 0.0 && gpuNeed > gpuAllow) kind = 4;
        else kind = 3;
        // (2026-12-17, CPU timing in all four: the Present thread's time is a floor - another game thread can hold the frame
        // back - so a "fits" is checked against the drive itself when it ran at full rate)
        if (kind >= 3 && !g_halfRate && s.target > 0.f && s.gpu && s.gpuSlow < kGpuLimit && s.fullPct < 95.f)
            kind = s.fullPct < 90.f ? 1 : 2, heldBack = true;
        if (heldBack)
            PerfS(cpu, sizeof cpu, "CPU %.2f ms per game frame, full rate allows %.2f at %.0f Hz, but at full rate only %.0f%% of the time",
                  s.cpuMed, full, hz, s.fullPct);
        else
            PerfS(cpu, sizeof cpu, "CPU %.2f ms per game frame (busiest tenth %.2f), full rate allows %.2f at %.0f Hz", s.cpuMed,
                  s.cpuP90, full, hz);
    } else {   // (measured at full rate, above)
        bool room = s.gpuSlow < kGpuLimit;
        if (s.fullPct < 90.f && room) kind = 1;
        else if (s.fullPct < 95.f && room) kind = 2;
        else if (gpuNeed > 0.0 && gpuNeed > gpuAllow) kind = 4;
        else kind = 3;
        PerfS(cpu, sizeof cpu, "at full rate %.0f%% of the time, GPU %.0f%% while below it, at %.0f Hz", s.fullPct, s.gpuSlow, hz);
    }
    if (gpuNeed > 0.0) PerfS(gpu, sizeof gpu, "; GPU %.2f ms per eye picture, full rate allows %.2f", gpuNeed, gpuAllow);
    // (measured from a full-rate drive, not the CPU's own timing: only this drive's size is known not to hold the rate -
    // GrayHorizon's FH4 run 2026-12-16: "out of reach at any resolution" at 100%, while 67% held 72 Hz)
    bool here = s.cpuMed <= 0.f || heldBack;
    const char* what = kind == 1   ? (here ? PerfTr("full rate not held at this size - the CPU (or the game) holds it back")
                                           : PerfTr("full rate is out of reach for the CPU at any resolution - half rate with frame generation"))
                       : kind == 2 ? (here ? PerfTr("full rate borderline at this size - the CPU (or the game) holds it back")
                                           : PerfTr("full rate is borderline for the CPU - half rate is the safe choice"))
                       : kind == 4 ? PerfTr("full rate fits the CPU but needs a smaller picture or render scale - a choice: full rate or sharper half rate")
                                   : PerfTr("full rate fits this PC");
    PerfS(out, cap, "%s (%s%s)", what, cpu, gpu);
    return kind;
}

void PerfFile(wchar_t* path)
{
    GH_DATA(g_self, L"gh6vr_stats.txt", path);
}

// A size per eye to try, from the last six minutes of driving (5 s windows of VR driving only). Nothing before five
// minutes of it, the one rule for players to know: a short run says too little, and GrayHorizon Settings' Automatic acts
// on this at the next start (GrayHorizon, 2026-10-22; it was three minutes, and one was enough, then two). The work per frame goes with the pixel count,
// so the size is scaled to the pixels this machine holds at the headset's rate with the busiest tenth near kGpuAim.
// false = nothing to suggest: too little measured, the size is about right, or the GPU is not what limits.
// ---- what the GPU time follows, learned per headset and per-eye mode ----
// Each eye picture's GPU time = A x rendered pixels + B x output pixels (as drawn, after the trim). B holds DLSS, the warp,
// the HUD, the headset runtime's compositor and the fixed work. One drive cannot tell A from B; the fit takes this drive
// and the two before it ([suggest] point=, prev=, prev2=: each drive of 5 minutes or more) by least squares, once their
// mixes of rendered and output pixels differ by more than 10%. Until then the upscale stage's measured time is taken as
// the output part and the rest as the rendered part, and one step changes the render scale by 10 points at most: that
// step is the experiment the next drive learns from. (GrayHorizon's Pimax, 2026-10-22: two drives at a time were too jumpy -
// 7% and 24% for the rendered part from two pairs - so three now, and the time per window as below.)
struct FitPt { double r, o, ms; bool ok; std::wstring txt; };
FitPt g_fitNow;                     // this drive (once 5 minutes are measured)
std::vector<FitPt> g_fitHist;       // the drives before it, newest first: up to two, same headset and mode
std::wstring g_fitOld[3];           // [suggest] point= / prev= / prev2= as this session found them: kept while nothing new is measured
double g_fitA, g_fitB;              // ms per rendered / output pixel, as used last
bool g_fitLearned;
int g_fitDrives;                    // the drives it was learned from
FitPt FitParse(const wchar_t* v)
{
    FitPt p{};
    int rw = 0, rh = 0, ow = 0, oh = 0;
    float ms = 0.f;
    if (swscanf_s(v, L"%dx%d %dx%d %f", &rw, &rh, &ow, &oh, &ms) == 5 && rw > 0 && rh > 0 && ow > 0 && oh > 0 && ms > 0.f)
        p = {double(rw) * double(rh), double(ow) * double(oh), double(ms), true, v};
    return p;
}

// Half rate builds on full rate: an eye picture takes the same GPU time, there is only twice the time for it. Its first
// drive starts at the full-rate size and render scale (safe: half the work per refresh), and the full-rate drives join the
// fit (f1.. in [tune]), so the render-scale experiment is not needed and two drives can do. The drives a full-rate run
// learned from are kept in [headset_<id>] full_drives_<mode> (TuneTick); a run finished before that has them only in [tune].
std::wstring TuneFullDrives(const wchar_t* ini, const wchar_t* id, int mode)
{
    wchar_t sec[96], key[24], v[512] = L"", hs[64], md[8];
    swprintf_s(sec, L"headset_%ls", id);
    swprintf_s(key, L"full_drives_%d", mode);
    GetPrivateProfileStringW(sec, key, L"", v, 512, ini);
    if (v[0]) return v;
    GetPrivateProfileStringW(L"tune", L"headset", L"", hs, 64, ini);
    GetPrivateProfileStringW(L"tune", L"mode", L"", md, 8, ini);
    if (_wcsicmp(hs, id) || !md[0] || _wtoi(md) != mode || GetPrivateProfileIntW(L"tune", L"half", 0, ini) ||
        !GetPrivateProfileIntW(L"tune", L"done", 0, ini)) return L"";
    std::wstring out;
    for (int i = 1; i <= 5; i++) {
        swprintf_s(key, L"d%d", i);
        GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
        if (FitParse(v).ok) out += (out.empty() ? L"" : L";") + std::wstring(v);
    }
    return out;
}
// once per half-rate run, before its first drive ([tune] seeded=1); drives: TuneFullDrives
void TuneSeedHalf(const wchar_t* ini, const wchar_t* id, int mode, const std::wstring& drives)
{
    WritePrivateProfileStringW(L"tune", L"seeded", L"1", ini);
    wchar_t v[64] = L"", sec[96], sc[16] = L"";
    int w = 0, h = 0;
    GetPrivateProfileStringW(mode == 0 ? L"resolutions_canted" : L"resolutions", id, L"", v, 64, ini);
    if (swscanf_s(v, L"%dx%d", &w, &h) == 2 && w >= 320 && h >= 320) {
        swprintf_s(v, L"%dx%d", w, h);
        WritePrivateProfileStringW(L"tune", L"size", v, ini);
        swprintf_s(sec, L"headset_%ls", id);
        GetPrivateProfileStringW(sec, L"upscale_scale", L"", sc, 16, ini);
        if (!sc[0]) GetPrivateProfileStringW(L"settings", L"upscale_scale", L"", sc, 16, ini);
        float f = float(_wtof(sc));
        if (f >= 0.33f && f <= 1.f) WritePrivateProfileStringW(L"tune", L"scale", sc, ini);
        else sc[0] = 0;
        Log("learning mode: half rate's first drive at the full-rate size %ls%s%ls", v, sc[0] ? ", render scale " : "", sc);
    }
    // the full-rate drives, once their mixes of rendered and output pixels differ enough to tell the two apart (FitSplit)
    // Only drives at today's headset-image shape (2026-12-04: a run from an older trim, 3984x2336 images against 3704x3408
    // now, made the fit say the render scale hardly mattered - drive 2 jumped from 50% to 98% and the GPU fell to 59 fps)
    std::vector<std::wstring> pts;
    double lo = 1e30, hi = 0.0;
    int stale = 0;
    double curAsp = g_ow && g_oh ? double(g_ow) / double(g_oh) : 0.0;
    for (size_t a = 0; a < drives.size() && pts.size() < 5;) {
        size_t b = drives.find(L';', a);
        if (b == std::wstring::npos) b = drives.size();
        std::wstring one = drives.substr(a, b - a);
        FitPt p = FitParse(one.c_str());
        int rw = 0, rh = 0, ow = 0, oh = 0;
        float ms = 0.f;
        if (p.ok && (curAsp <= 0.0 || swscanf_s(one.c_str(), L"%dx%d %dx%d %f", &rw, &rh, &ow, &oh, &ms) != 5 ||
                     fabs(double(ow) / double(oh) / curAsp - 1.0) > 0.03))
            p.ok = false, stale++;
        if (p.ok) {
            pts.push_back(one);
            lo = (std::min)(lo, p.r / p.o), hi = (std::max)(hi, p.r / p.o);
        }
        a = b + 1;
    }
    if (stale) Log("learning mode: %d full-rate drive(s) left out - another headset-image shape (trim) than now (%ux%u)", stale, g_ow, g_oh);
    if (pts.size() < 2 || hi <= lo * 1.10) return;
    wchar_t key[8];
    for (size_t i = 0; i < pts.size(); i++) {
        swprintf_s(key, L"f%zu", i + 1);
        WritePrivateProfileStringW(L"tune", key, pts[i].c_str(), ini);
    }
    swprintf_s(key, L"%zu", pts.size());
    WritePrivateProfileStringW(L"tune", L"seeds", key, ini);
    WritePrivateProfileStringW(L"tune", L"max", L"2", ini);
    Log("learning mode: half rate learns from %zu full-rate drives too - two drives can do", pts.size());
}
// once per session, before [suggest] is first rewritten: the last drives it remembers for this headset and mode
void FitLoad()
{
    static bool done;
    if (done || !g_ow || !g_oh || !g_w || !g_h || !g_headsetNow[0]) return;
    done = true;
    wchar_t ini[MAX_PATH], hs[64], md[8], v[3][96];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(SuggestSec(), L"headset", L"", hs, 64, ini);
    GetPrivateProfileStringW(SuggestSec(), L"mode", L"", md, 8, ini);
    if (_wcsicmp(hs, g_headsetNow) || !md[0] || _wtoi(md) != (!g_perEye ? 2 : g_canted ? 0 : 1)) return;
    static const wchar_t* keys[3] = {L"point", L"prev", L"prev2"};
    for (int i = 0; i < 3; i++) {
        GetPrivateProfileStringW(SuggestSec(), keys[i], L"", v[i], 96, ini);
        g_fitOld[i] = v[i];
    }
    for (int i = 0; i < 2; i++) {   // the two latest drives; with this one, three for the fit
        FitPt p = FitParse(v[i]);
        if (p.ok) g_fitHist.push_back(p);
    }
}

// least squares over drives (time = A x rendered + B x output pixels), once their mixes of rendered and output pixels
// differ by more than 10% (else they cannot tell A from B): the split from the drives, the level from the one now (busy ms
// at r0 rendered, o0 output pixels). up: the upscale stage's own time, output work at least. false = not learned.
bool FitSplit(const std::vector<const FitPt*>& pts, double r0, double o0, double busy, double up, double* A, double* B)
{
    double lo = 1e30, hi = 0.0, srr = 0.0, sro = 0.0, soo = 0.0, srb = 0.0, sob = 0.0;
    for (const FitPt* p : pts) {
        double m = p->r / p->o;
        lo = (std::min)(lo, m), hi = (std::max)(hi, m);
        srr += p->r * p->r, sro += p->r * p->o, soo += p->o * p->o, srb += p->r * p->ms, sob += p->o * p->ms;
    }
    double det = srr * soo - sro * sro;
    if (pts.size() < 2 || hi <= lo * 1.10 || det <= 1e-9 * srr * soo) return false;
    double a = (srb * soo - sob * sro) / det, b = (srr * sob - sro * srb) / det;
    if (b * o0 < up) b = up / o0;                    // the upscale stage alone goes with the output
    if (a * r0 < 0.05 * busy) a = 0.05 * busy / r0;   // the render scale always counts for a little
    double f = busy / (a * r0 + b * o0);
    *A = a * f, *B = b * f;
    return true;
}

// The size (untrimmed, as the ini has it) and render scale for a split, aimed at want ms per eye picture: the full size
// (fw x fh), the render scale first where 67% -> 50% at a given size saves 10% of the time or more, else 67% and the size
// comes down. When the full size at 67% leaves room, the render scale goes on up (100% at the most). s0 / step: the scale
// now and the most one step may move it (0 = any). pred: the time it should take. lo: the lowest render scale it may pick.
void SizeChoose(double A, double B, int fw, int fh, double want, double s0, double step, double* sc, unsigned* w, unsigned* h,
                double* pred, double lo = kScaleMin)
{
    double trim = TrimShare();
    double of = double(fw) * double(fh) * trim;                // the full size, as drawn
    const double mn = double(kScaleMin) * kScaleMin, mx = double(kScaleMax) * kScaleMax;
    double s = kScaleMax;
    if (A * (mx - mn) / (A * mx + B) >= 0.10) {
        double s2 = (want / of - B) / A;
        if (s2 < mx) s = sqrt((std::max)(s2, 0.0));
    }
    double s3 = (want / of - B) / A;   // the scale the full size could take
    if (s3 > mx) s = sqrt((std::min)(s3, double(kScaleTop) * kScaleTop));
    if (step > 0.0) s = (std::min)((std::max)(s, s0 - step), s0 + step);
    s = (std::min)((std::max)(s, (std::max)(lo, double(kScaleMin))), double(kScaleTop));
    double o = want / (A * s * s + B);                          // the output that fits at that scale
    double side = sqrt((std::max)((std::min)(o / of, 1.0), 0.35 * 0.35));
    s = floor(s * 100.0 + 0.5) / 100.0;
    *w = (unsigned(double(fw) * side) + 4) & ~7u;
    *h = (unsigned(double(fh) * side) + 4) & ~7u;
    *sc = s;
    if (pred) *pred = (A * s * s + B) * double(*w) * double(*h) * trim;
}

// With DLSS or FSR (scale: the render scale to go with the size; 0 = none): the headset's full size first, and the render
// scale down to 50% before the size comes down where the render scale is worth it. What each eye picture's GPU time follows
// (rendered or output pixels) is learned from the drives (above); the size and scale are brought to kGpuAim at the
// headset's rate. A small change is not worth a restart: within 3 points of scale and 5% of pixels, none.
bool PerfSuggest(unsigned* w, unsigned* h, float* scale)
{
    *scale = 0.f;
    if (!g_ow || !g_oh) return false;
    AcquireSRWLockShared(&g_perfLock);
    PerfSum s = PerfSummarise(72);
    ReleaseSRWLockShared(&g_perfLock);
    if (s.n < 60 || s.target <= 0.f || s.median <= 0.f) return false;   // 5 minutes of 5 s windows
    {
        bool limited = s.fullPct < 90.f;
        int fw = 0, fh = 0;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        FitLoad();
        if (DlssActive() && g_ow >= g_w && s.gpu && XrFullSize(ini, g_headsetNow, !g_perEye ? 2 : g_canted ? 0 : 1, &fw, &fh)) {
            if (s.busyMed <= 0.f) return false;
            double busy = s.busyMed;   // GPU ms per eye picture now: each window's load with its own rate, the median
            double r0 = double(g_w) * double(g_h), o0 = double(g_ow) * double(g_oh);   // rendered / output pixels, as drawn
            g_fitNow = {r0, o0, busy, true, L""};
            // something other than the GPU limits (the point still counts): a smaller picture would gain nothing, but at the
            // full size spare GPU time can still go into the render scale
            bool notGpu = limited && s.gpuSlow < kGpuLimit;
            double up = (std::min)(double(s.upMed), busy * 0.9);
            double A = (busy - up) / r0, B = up / o0;   // until two drives tell them apart
            std::vector<const FitPt*> pts{&g_fitNow};
            for (const FitPt& p : g_fitHist) pts.push_back(&p);
            g_fitLearned = FitSplit(pts, r0, o0, busy, up, &A, &B);
            g_fitDrives = g_fitLearned ? int(pts.size()) : 0;
            g_fitA = A, g_fitB = B;
            double s0 = double(g_w) / double(g_ow), sc = kScaleMax;
            // at the headset's rate with the busiest tenth of the windows at kGpuAim (the model is of the typical window)
            double want = kGpuAim / 100.0 * 1000.0 / (2.0 * s.target) * (s.busyP90 > 0.f ? double(s.busyMed) / double(s.busyP90) : 1.0);
            SizeChoose(A, B, fw, fh, want, s0, g_fitLearned ? 0.0 : 0.10, &sc, w, h, nullptr);   // one drive: 10 points a step at most
            double ou = double(FullW()) * double(FullH());
            if (notGpu && !(sc > s0 && double(*w) * double(*h) >= ou * 0.999)) return false;
            if (fabs(sc - s0) < 0.03 && fabs(double(*w) * double(*h) / ou - 1.0) < 0.05) return false;   // about right
            *scale = float(sc);
            return true;
        }
    }
    // without an upscaler (or the full size not known): the size alone
    float f = 1.f;
    if (s.fullPct >= 90.f) {
        if (!s.gpu || s.gpuP90 <= 0.f) return false;
        f = kGpuAim / s.gpuP90;                        // the busiest tenth to kGpuAim: room to go up, or down for headroom
    } else {
        if (s.gpu && s.gpuSlow < kGpuLimit) return false;   // something other than the GPU limits
        f = s.median / s.aim * (s.gpu ? (std::min)(1.f, kGpuAim / s.gpuSlow) : 0.9f);
    }
    if (f < 0.4f) f = 0.4f;
    if (f > 1.2f) f = 1.2f;
    if (fabsf(f - 1.f) < 0.05f) return false;
    float k = sqrtf(f);
    *w = (unsigned(float(FullW()) * k) + 4) & ~7u;
    *h = (unsigned(float(FullH()) * k) + 4) & ~7u;   // untrimmed, as in the ini
    return true;
}

// kept in the ini for the settings program ("from" = the size it was measured at)
void PerfSuggestSave(bool have, unsigned w, unsigned h, float scale)
{
    static unsigned lw = ~0u, lh = ~0u;
    static float ls = -1.f;
    static double lms = -1.0;
    if (!have) w = h = 0, scale = 0.f;
    double ms = g_fitNow.ok ? floor(g_fitNow.ms * 1000.0 + 0.5) : 0.0;
    if (w == lw && h == lh && scale == ls && ms == lms) return;
    lw = w, lh = h, ls = scale, lms = ms;
    wchar_t ini[MAX_PATH], a[40] = L"", b[40], c[16] = L"", e[16] = L"";
    XrSettingsPath(ini);
    if (have) swprintf_s(a, L"%ux%u", w, h);
    swprintf_s(b, L"%ux%u", FullW(), FullH());
    if (have && scale > 0.f) swprintf_s(c, L"%.2f", scale);
    if (DlssActive() && g_ow >= g_w) swprintf_s(e, L"%.2f", float(g_w) / float(g_ow));   // the render scale it was measured at
    WritePrivateProfileStringW(SuggestSec(), L"size", a, ini);
    WritePrivateProfileStringW(SuggestSec(), L"from", b, ini);
    WritePrivateProfileStringW(SuggestSec(), L"scale", c, ini);
    WritePrivateProfileStringW(SuggestSec(), L"from_scale", e, ini);
    // the drives for learning what the GPU time follows: this one once measured, then the two before it; until then, as
    // this session found them (FitLoad)
    FitLoad();
    wchar_t pt[96] = L"", pv[96] = L"", p2[96] = L"";
    if (g_fitNow.ok) {
        swprintf_s(pt, L"%ux%u %ux%u %.3f", g_w, g_h, g_ow, g_oh, g_fitNow.ms);
        if (g_fitHist.size() > 0) wcsncpy_s(pv, g_fitHist[0].txt.c_str(), _TRUNCATE);
        if (g_fitHist.size() > 1) wcsncpy_s(p2, g_fitHist[1].txt.c_str(), _TRUNCATE);
    } else {
        wcsncpy_s(pt, g_fitOld[0].c_str(), _TRUNCATE);
        wcsncpy_s(pv, g_fitOld[1].c_str(), _TRUNCATE);
        wcsncpy_s(p2, g_fitOld[2].c_str(), _TRUNCATE);
    }
    WritePrivateProfileStringW(SuggestSec(), L"point", pt, ini);
    WritePrivateProfileStringW(SuggestSec(), L"prev", pv, ini);
    WritePrivateProfileStringW(SuggestSec(), L"prev2", p2, ini);
    // where it was measured: Automatic uses it only for the same headset in the same per-eye mode (XrAutoFull)
    wchar_t m[4];
    swprintf_s(m, L"%d", !g_perEye ? 2 : g_canted ? 0 : 1);
    WritePrivateProfileStringW(SuggestSec(), L"headset", g_headsetNow, ini);
    WritePrivateProfileStringW(SuggestSec(), L"mode", m, ini);
}

void PerfBlock(FILE* f, const char* title, const PerfSum& s)
{
    fprintf(f, "%s\n", PerfTr(title));
    if (!s.n) {
        fprintf(f, "  %s\n\n", PerfTr(s.verdict));
        return;
    }
    PerfF(f, "  Time measured:     %u min %02u s of VR driving\n", unsigned(s.n * 5 / 60), unsigned(s.n * 5 % 60));
    PerfF(f, "  Frame rate:        %.1f stereo pairs/s typical, headset wants %.1f (= %.0f fps in the game)\n", PairsShown(s.median),
          TargetShown(s.target), (g_halfRate ? 1.f : 2.f) * PairsShown(s.median));
    PerfF(f, "  At full rate:      %.0f%% of the time%s\n", s.fullPct,
          g_halfRate ? (g_afrWarp ? PerfTr(" (frame generation)") : PerfTr(" (half rate)")) : "");
    PerfF(f, "  Slowest 5 seconds: %.1f pairs/s at %02u:%02u:%02u\n", PairsShown(s.low), s.lowTod / 3600, s.lowTod / 60 % 60, s.lowTod % 60);
    if (s.gpu) {
        PerfF(f, "  GPU load:          %.0f%% typical, %u%% peak", s.gpuMed, s.gpuPeak);
        if (s.fullPct < 90.f) PerfF(f, ", %.0f%% while below full rate", s.gpuSlow);
        fprintf(f, "\n");
    } else {
        fprintf(f, "%s", PerfTr("  GPU load:          no reading (gpu_monitor=0, or Windows gives none for this card)\n"));
    }
    if (s.tempAvg > 0.f) PerfF(f, "  GPU temperature:   %.0f C average, %.0f C max\n", s.tempAvg, s.tempMax);
    PerfF(f, "  Verdict:           %s\n\n", PerfTr(s.verdict));
}

// Learning mode without an upscaler (GTX and AMD cards in FH5 and FH6, or upscale=off): no render scale to learn, only
// the size. Each drive sizes the next from its busiest tenth (as PerfSuggest does without one); done when a drive lands
// within 5% of that, after the last planned drive, or at once when something other than the GPU holds the frame rate back
// (then the biggest drive that ran within 5% of the fastest).
// ---- learning mode in the game (FH4 port, 2026-12-04): started and stopped from the menu, no restarts ----
// Each drive's size and render scale apply at once (camhook LiveTarget reads XrTuneDrive, LiveScaleTick applies with the
// toast "Learning mode adjusting..." - GrayHorizon: the change hitches for a moment, the player should know it was us); the
// measurements start over at every live change (XrPerfRestart), so a drive counts its own time only. The rate: FH6's
// own rate check after drive 1 (half_rate=auto) - switched live now instead of at the next start.
bool XrRateResult(bool half, int* w, int* h, float* scale)
{
    if (!g_headsetNow[0]) return false;
    wchar_t ini[MAX_PATH], v[64], sec[96];
    XrSettingsPath(ini);
    int mode = !g_perEye ? 2 : g_canted ? 0 : 1;
    const wchar_t* slot = half ? (mode == 0 ? L"resolutions_canted_half" : L"resolutions_half") : (mode == 0 ? L"resolutions_canted" : L"resolutions");
    GetPrivateProfileStringW(slot, g_headsetNow, L"", v, 64, ini);
    if (swscanf_s(v, L"%dx%d", w, h) != 2 || *w < 320 || *h < 320) return false;
    swprintf_s(sec, L"headset_%ls", g_headsetNow);
    GetPrivateProfileStringW(sec, half ? L"upscale_scale_half" : L"upscale_scale", L"", v, 64, ini);
    if (!v[0] && !half) GetPrivateProfileStringW(L"settings", L"upscale_scale", L"", v, 64, ini);
    float f = float(_wtof(v));
    *scale = DlssActive() && f >= 0.33f && f <= 1.f ? f : 0.f;
    return true;
}
// The summary page (2026-12-06, from FH4 - GrayHorizon: "a summary screen at the end ... so a 12 year old can use it"):
// learning mode's end raises this; the menu opens its "Learning mode is done" page at the player's next pause.
volatile LONG g_learnDoneWant;    // 1: show the summary at the next pause
volatile LONG g_learnRec;         // the rate recommended there: 0 full rate, 1 half rate + frame generation
bool XrLearnDonePending()
{
    static bool checked;
    if (!checked) {   // [settings] learn_summary_test=1: the page at the first pause, without a learning drive (testing)
        checked = true;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        if (GetPrivateProfileIntW(L"settings", L"learn_summary_test", 0, ini)) {
            InterlockedExchange(&g_learnRec, g_halfRate ? 1 : 0);
            InterlockedExchange(&g_learnDoneWant, 1);
            Log("tune: summary page test (learn_summary_test=1) - at the first pause");
        }
    }
    return g_learnDoneWant != 0;
}
void XrLearnDoneClear() { InterlockedExchange(&g_learnDoneWant, 0); }
bool XrLearnRecHalf() { return g_learnRec != 0; }
// The last learning's rate check for this headset found full rate out of reach (CPU-bound, or borderline): the summary
// offers no full-rate choice then (ghmenu.inc MenuLearnBoth)
bool XrFullRateOutOfReach()
{
    if (!g_headsetNow[0]) return false;
    wchar_t ini[MAX_PATH], hs[96], hint[16];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"tune", L"headset", L"", hs, 96, ini);
    GetPrivateProfileStringW(L"tune", L"rate_hint", L"", hint, 16, ini);
    // (2026-12-16, GrayHorizon's FH4 run at 72 Hz: drive 4 at 100% missed the rate, so the hint said half - but drive 3 at 67%
    // held it and was learned as full rate's result. A full-rate result that held the rate is a real choice: both shown.)
    if (!_wcsicmp(hs, g_headsetNow) && GetPrivateProfileIntW(L"tune", L"both", 0, ini) && GetPrivateProfileIntW(L"tune", L"full_ok", 0, ini))
        return false;
    // (2026-12-17, GrayHorizon's FH3 run: both learned and full rate held the rate (need=0) - learning switched to full rate and
    // recommended it - but a "borderline" check on the last drive had left rate_hint=half, and the summary showed no
    // choice. The rate learning itself chose is always offered.)
    if (!_wcsicmp(hs, g_headsetNow) && GetPrivateProfileIntW(L"tune", L"both", 0, ini) && !GetPrivateProfileIntW(L"tune", L"need", 1, ini))
        return false;
    return !_wcsicmp(hs, g_headsetNow) && !_wcsicmp(hint, L"half");
}
void XrLearnDoneRaise(bool recHalf)
{
    InterlockedExchange(&g_learnRec, recHalf ? 1 : 0);
    InterlockedExchange(&g_learnDoneWant, 1);
    Log("tune: summary page at the next pause (recommends %s)", recHalf ? "half rate + frame generation" : "full rate");
}
// A result's sharpness for the summary: its picture height as a share of the headset's full size for this mode, times the
// render scale (an upscaler's) - 100% = the headset's full detail. -1: no result.
int XrRateSharp(bool half)
{
    int w = 0, h = 0, fw = 0, fh = 0;
    float sc = 0.f;
    if (!XrRateResult(half, &w, &h, &sc)) return -1;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int mode = !g_perEye ? 2 : g_canted ? 0 : 1;
    if (!XrFullSize(ini, g_headsetNow, mode, &fw, &fh) || fh < 320) return -1;
    double p = 100.0 * double(h) / double(fh) * (sc > 0.f ? sc : 1.0);
    return p > 100.0 ? 100 : int(p + 0.5);
}
// half_rate=auto: the rate chosen, kept as this headset's own ([headset_<id>] rate); a half_rate the player set: that line
void XrRateKeep(const wchar_t* ini, bool half)
{
    if (!g_halfRateAuto) {
        WritePrivateProfileStringW(L"settings", L"half_rate", half ? L"1" : L"0", ini);
        return;
    }
    if (g_headsetNow[0]) {
        wchar_t sec[96];
        swprintf_s(sec, L"headset_%ls", g_headsetNow);
        WritePrivateProfileStringW(sec, L"rate", half ? L"half" : L"full", ini);
    }
    WritePrivateProfileStringW(L"settings", L"half_rate_auto", half ? L"1" : L"0", ini);
}
// Both rates (FH3 / FH4 2026-12-04, GrayHorizon: "idiot proof"; all four 2026-12-16): a full-rate result is followed by half rate
// with frame generation, its size learned there (from the full-rate drives too: two drives can do), unless full rate
// already runs the headset's full size at a render scale of 100% (nothing left to gain). Half rate is the one kept when
// full rate needed it: the headset's rate not reached (too slow, or the CPU held it back) or a picture under 60% of the
// headset's full size. Both results stay: the summary offers both, the Half rate row switches between them. Only with
// half_rate=auto (a rate the player set stays as it is); hidden opt-out: auto_half=0.
bool CamLiveChangeWaits();   // camhook: the next pause (or live change) would change the size / render scale / trim
bool TuneTryHalf(const wchar_t* ini, int mode, unsigned w, unsigned h, int fw, int fh, bool tooSlow, double sc = 1.0)
{
    if (g_halfRate || !g_halfRateAuto || GetPrivateProfileIntW(L"settings", L"auto_half", 1, ini) == 0) return false;
    bool tooSmall = double(w) * double(h) < 0.6 * double(fw) * double(fh), need = tooSlow || tooSmall;
    bool maxed = int(w) >= fw - 8 && int(h) >= fh - 8 && sc >= 0.995;
    if (!need && maxed) {
        Log("tune: full rate runs the full size at 100%% - half rate not needed");
        XrRateKeep(ini, false);
        return false;
    }
    const wchar_t* id = g_headsetNow;
    std::wstring full = TuneFullDrives(ini, id, mode);
    // full rate's result held the headset's rate (a drive at that setting, at the rate): the summary offers it beside half
    // rate (XrFullRateOutOfReach) - read before [tune] is cleared below
    bool fullOk = false;
    {
        XrDuration per = g_periodRef ? g_periodRef : g_fs.predictedDisplayPeriod;
        double hz = per > 0 ? 1e9 / double(per) : 0.0;
        wchar_t k[8], v[128];
        for (int i = 1; i <= 5 && !fullOk && hz > 0.0; i++) {
            unsigned dw = 0, dh = 0;
            double dsc = 0.0, dfps = 0.0;
            swprintf_s(k, L"s%d", i);
            GetPrivateProfileStringW(L"tune", k, L"", v, 128, ini);
            if (swscanf_s(v, L"%ux%u %lf %lf", &dw, &dh, &dsc, &dfps) != 4) continue;
            swprintf_s(k, L"a%d", i);
            if (GetPrivateProfileIntW(L"tune", k, 100, ini) < 100) continue;
            if (abs(int(dw) - int(w)) <= 24 && abs(int(dh) - int(h)) <= 24 && fabs(dsc - sc) <= 0.02 && dfps >= hz * 0.97) fullOk = true;
        }
    }
    // (2026-12-17, GrayHorizon's FH5: full rate learned 3840x5112 at 67% - small, so half rate was needed and recommended, but
    // full rate held the headset's rate at it; with no drive at exactly that setting, and a last "borderline" CPU check,
    // the summary offered no full rate. A full-rate result learned at the rate is a choice: offered beside half rate.)
    if (!tooSlow) fullOk = true;
    wchar_t m[8], hint[16];
    swprintf_s(m, L"%d", mode);
    GetPrivateProfileStringW(L"tune", L"rate_hint", L"", hint, 16, ini);
    WritePrivateProfileStringW(L"tune", nullptr, nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"step", L"1", ini);
    WritePrivateProfileStringW(L"tune", L"max", L"3", ini);
    WritePrivateProfileStringW(L"tune", L"headset", id, ini);
    WritePrivateProfileStringW(L"tune", L"mode", m, ini);
    WritePrivateProfileStringW(L"tune", L"half", L"1", ini);
    WritePrivateProfileStringW(L"tune", L"both", L"1", ini);
    WritePrivateProfileStringW(L"tune", L"need", need ? L"1" : L"0", ini);
    WritePrivateProfileStringW(L"tune", L"rate_switched", L"1", ini);   // (no second rate check: this run is the half-rate one)
    if (hint[0]) WritePrivateProfileStringW(L"tune", L"rate_hint", hint, ini);
    if (fullOk) WritePrivateProfileStringW(L"tune", L"full_ok", L"1", ini);
    TuneSeedHalf(ini, id, mode, full);
    XrRateKeep(ini, true);
    XrRequestHalfRate(true);
    Log("tune: full rate learned %ux%u (%s) - on to half rate with frame generation", w, h,
        tooSlow ? "the headset's rate not reached" : tooSmall ? "under 60% of the full size" : "learn both");
    // No rate talk mid-learning (GrayHorizon 2026-12-16): the summary page explains it when learning is done. Live drives go on by
    // themselves; at-a-pause drives (FH3 / FH4) only need the usual next-step prompt.
    if (!kLiveDrives) {
        // (GrayHorizon 2026-12-17, FH4: half rate's first drive was the size already running, so the pause had nothing to do and
        // nothing said to unpause.) A pause only when the drive's size or render scale differs from the running one.
        wchar_t v[64];
        int pw = 0, ph = 0;
        GetPrivateProfileStringW(L"tune", L"size", L"", v, 64, ini);
        bool same = swscanf_s(v, L"%dx%d", &pw, &ph) == 2 && abs(pw - int(FullW())) <= 16 && abs(ph - int(FullH())) <= 16;
        GetPrivateProfileStringW(L"tune", L"scale", L"", v, 64, ini);
        float psc = float(_wtof(v));
        if (same && DlssActive() && g_ow >= g_w && psc >= 0.33f && fabsf(psc - float(g_w) / float(g_ow)) > 0.02f) same = false;
        if (!same && !CamLiveChangeWaits()) same = true;   // (2026-12-17: as the applier sees it - nothing a pause would change)
        if (same) XrToastFor(8000, "Learning mode active.\nJust drive - pause when it asks.");
        else XrToastFor(12000, "Learning mode: next step.\nPause the game to continue.");
    }
    return true;
}
// The half-rate run after a full-rate one is done: both results in one message. Full rate goes back on when it did not
// need half rate (the Half rate row, or the summary, switches).
bool TuneBothDone(const wchar_t* ini)
{
    if (!g_halfRate || !GetPrivateProfileIntW(L"tune", L"both", 0, ini)) return false;
    bool need = GetPrivateProfileIntW(L"tune", L"need", 0, ini) != 0;
    int fw = 0, fh = 0, hw = 0, hh = 0;
    float fs = 0.f, hs = 0.f;
    if (!XrRateResult(false, &fw, &fh, &fs) || !XrRateResult(true, &hw, &hh, &hs)) return false;
    char a[48], b[48];
    if (fs > 0.f) snprintf(a, sizeof a, "%dx%d at %.0f%%", fw, fh, fs * 100.f); else snprintf(a, sizeof a, "%dx%d", fw, fh);
    if (hs > 0.f) snprintf(b, sizeof b, "%dx%d at %.0f%%", hw, hh, hs * 100.f); else snprintf(b, sizeof b, "%dx%d", hw, hh);
    XrRateKeep(ini, need);
    if (!need) XrRequestHalfRate(false);
    Log("tune: both learned - full rate %s, half rate with frame generation %s; now %s", a, b, need ? "half rate" : "full rate");
    XrToastFor(12000, "Learning mode is done!\nPause the game to see the results.");
    XrLearnDoneRaise(need);
    return true;
}
bool XrTuneDrive(const wchar_t* ini, int* w, int* h, float* scale)
{
    if (!g_headsetNow[0]) return false;
    int mode = !g_perEye ? 2 : g_canted ? 0 : 1;
    wchar_t th[64], tm[8], ts[40], tc[16];
    int step = int(GetPrivateProfileIntW(L"tune", L"step", 0, ini)), tw = 0, tt = 0, fw = 0, fh = 0;
    GetPrivateProfileStringW(L"tune", L"headset", L"", th, 64, ini);
    GetPrivateProfileStringW(L"tune", L"mode", L"", tm, 8, ini);
    GetPrivateProfileStringW(L"tune", L"size", L"", ts, 40, ini);
    GetPrivateProfileStringW(L"tune", L"scale", L"", tc, 16, ini);
    LONG req = g_halfReq;   // (a rate switch asked for counts as made: TuneTryHalf asks for half rate, then checks the pause)
    bool rateOk = (GetPrivateProfileIntW(L"tune", L"half", 0, ini) != 0) == (req >= 0 ? req != 0 : bool(g_halfRate));
    if (step < 1 || g_setupStart || !rateOk || _wcsicmp(th, g_headsetNow) || !tm[0] || _wtoi(tm) != mode ||
        swscanf_s(ts, L"%dx%d", &tw, &tt) != 2 || tw < 320 || tt < 320)
        return false;
    if (XrFullSize(ini, g_headsetNow, mode, &fw, &fh) && (tw > fw || tt > fh)) tw = fw, tt = fh;
    *w = tw, *h = tt;
    float f = float(_wtof(tc));
    *scale = f >= 0.33f && f <= 1.f ? f : 0.f;
    return true;
}
bool XrTuneStatus(int* step, int* maxd, bool* half)
{
    wchar_t ini[MAX_PATH], th[64];
    XrSettingsPath(ini);
    *step = int(GetPrivateProfileIntW(L"tune", L"step", 0, ini));
    *maxd = int(GetPrivateProfileIntW(L"tune", L"max", 3, ini));
    *half = GetPrivateProfileIntW(L"tune", L"half", 0, ini) != 0;
    GetPrivateProfileStringW(L"tune", L"headset", L"", th, 64, ini);
    return *step >= 1 && g_headsetNow[0] && !_wcsicmp(th, g_headsetNow);
}
bool XrTuneStartLive()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int mode = !g_perEye ? 2 : g_canted ? 0 : 1, fw = 0, fh = 0;
    if (!g_headsetNow[0] || !g_ow || !g_w || g_setupStart || !XrFullSize(ini, g_headsetNow, mode, &fw, &fh)) {
        XrToast("Learning mode: drive in VR first\n(the headset is not measured yet)");
        return false;
    }
    if (GetPrivateProfileIntW(L"settings", L"gpu_monitor", 1, ini) == 0) {
        XrToast("Learning mode needs the GPU load\n(gpu_monitor is off)");
        return false;
    }
    const wchar_t* id = g_headsetNow;
    // A new learning run with the rate automatic starts at full rate again (GrayHorizon 2026-12-16, FH4: an earlier run had chosen
    // half rate - its full-rate check was spoilt by ReShade's reload loop - and every later run stayed at half, so full rate
    // never got another try). Drive 1 at full rate goes on from about half the pixels; TuneTryHalf moves on to half rate
    // again when full rate can't hold, and the summary then offers both.
    if (!g_halfRateAuto) {   // learning mode always chooses the rate (GrayHorizon 2026-12-16): a half_rate set by hand (Settings, or
        // the ini) becomes this headset's own rate and the rate automatic, so the run can try both
        wchar_t sec[96];
        swprintf_s(sec, L"headset_%ls", id);
        WritePrivateProfileStringW(sec, L"rate", g_halfRate ? L"half" : L"full", ini);
        WritePrivateProfileStringW(L"settings", L"half_rate", nullptr, ini);
        WritePrivateProfileStringW(L"settings", L"half_rate_auto", g_halfRate ? L"1" : L"0", ini);
        g_halfRateAuto = true;
        Log("learning mode: half_rate=%d set by hand -> automatic (learning mode chooses the rate), kept as headset %ls's own for now",
            g_halfRate ? 1 : 0, id);
    }
    bool retry = g_halfRate && g_halfRateAuto && GetPrivateProfileIntW(L"settings", L"auto_half", 1, ini) != 0;
    bool half = g_halfRate && !retry;
    std::wstring full = half ? TuneFullDrives(ini, id, mode) : std::wstring();
    wchar_t m[8], v[40];
    swprintf_s(m, L"%d", mode);
    WritePrivateProfileStringW(L"tune", nullptr, nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"step", L"1", ini);
    WritePrivateProfileStringW(L"tune", L"max", L"3", ini);
    WritePrivateProfileStringW(L"tune", L"headset", id, ini);
    WritePrivateProfileStringW(L"tune", L"mode", m, ini);
    WritePrivateProfileStringW(L"tune", L"half", half ? L"1" : L"0", ini);
    if (half) TuneSeedHalf(ini, id, mode, full);
    if (retry) {
        XrRequestHalfRate(false);
        int rw = 0, rh = 0;
        float rs = 0.f;
        if (XrRateResult(false, &rw, &rh, &rs)) {   // full rate learned before: its size
            swprintf_s(v, L"%dx%d", rw, rh);
            WritePrivateProfileStringW(L"tune", L"size", v, ini);
            if (rs > 0.f) {
                swprintf_s(v, L"%.2f", rs);
                WritePrivateProfileStringW(L"tune", L"scale", v, ini);
            }
        } else if (fw > 0 && fh > 0) {   // none yet: the running half-rate size at ~half the pixels, in the full size's shape
            double s = 0.71 * sqrt(double(FullW()) * FullH() / (double(fw) * fh));
            if (s > 1.0) s = 1.0;
            UINT nw = UINT(fw * s / 8.0 + 0.5) * 8, nh = UINT(fh * s / 8.0 + 0.5) * 8;
            if (nw < 320 || nh < 320) nw = nh = 0;
            if (nw) {
                swprintf_s(v, L"%ux%u", nw, nh);
                WritePrivateProfileStringW(L"tune", L"size", v, ini);
                if (DlssActive() && g_ow >= g_w) {
                    swprintf_s(v, L"%.2f", double(g_w) / double(g_ow));
                    WritePrivateProfileStringW(L"tune", L"scale", v, ini);
                }
            }
        }
        Log("learning mode: the rate is automatic - full rate tried again first (half rate before)");
    }
    GetPrivateProfileStringW(L"tune", L"size", L"", v, 40, ini);
    if (!v[0]) {   // drive 1: what runs now - in the full size's shape (12-04: a setup start runs a first guess from the
        // probe's recommended size, the off-center shape; in canted mode that went past the full width, so the drive ran at
        // 100% while [tune] said the guess - the same pixel count in the right shape, never past the full size)
        UINT dw = FullW(), dh = FullH();
        double a = double(dw) / dh, fa = double(fw) / fh;
        // (2026-12-17, GrayHorizon's FH3 run: the game started at the last result's small render size, 1992x1864 - drive 1 ran
        // at 9% of the full size's pixels, render 1176x1024, and drive 2 at 728x640. Drive 1 is half the full size's width
        // and height at least: learning moves from there.)
        double s0 = sqrt(double(dw) * dh / (double(fw) * fh));
        if (fabs(a / fa - 1.0) > 0.03 || int(dw) > fw || int(dh) > fh || s0 < 0.5) {
            double s = s0 < 0.5 ? 0.5 : s0;
            if (s > 1.0) s = 1.0;
            UINT nw = UINT(fw * s / 8.0 + 0.5) * 8, nh = UINT(fh * s / 8.0 + 0.5) * 8;
            if (int(nw) > fw) nw = UINT(fw) & ~7u;
            if (int(nh) > fh) nh = UINT(fh) & ~7u;
            Log("learning mode: drive 1 at %ux%u - the running %ux%u in this headset's shape (full size %dx%d)", nw, nh, dw, dh, fw, fh);
            dw = nw, dh = nh;
        }
        swprintf_s(v, L"%ux%u", dw, dh);
        WritePrivateProfileStringW(L"tune", L"size", v, ini);
        if (DlssActive() && g_ow >= g_w) {
            swprintf_s(v, L"%.2f", double(g_w) / double(g_ow));
            WritePrivateProfileStringW(L"tune", L"scale", v, ini);
        }
    }
    XrPerfRestart("learning mode started");
    GetPrivateProfileStringW(L"tune", L"size", L"", v, 40, ini);
    Log("learning mode: started in the game - drive 1 at %ls%s", v, half ? " (half rate)" : "");
    return true;
}
void XrTuneStop()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    WritePrivateProfileStringW(L"tune", L"step", L"0", ini);
    WritePrivateProfileStringW(L"tune", L"size", nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"scale", nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"pred", nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"verdict", L"stopped", ini);
    Log("learning mode: stopped from the menu");
    if (g_halfRateAuto && g_headsetNow[0]) {   // a run that tried full rate again: back to the rate this headset had
        bool h = XrHalfRateFor(ini, g_headsetNow) && !g_safeMode;
        if (h != g_halfRate) {
            XrRequestHalfRate(h);
            Log("learning mode: back to %s (this headset's rate)", h ? "half rate" : "full rate");
        }
    }
}

void TuneSizeOnly(const wchar_t* ini, const PerfSum& s, int step, int mode, int fw, int fh)
{
    int maxd = int(GetPrivateProfileIntW(L"tune", L"max", 3, ini));
    bool cpu = s.fullPct < 90.f && s.gpu && s.gpuSlow < kGpuLimit;
    float f = 1.f;
    if (s.fullPct >= 90.f) f = s.gpu && s.gpuP90 > 0.f ? kGpuAim / s.gpuP90 : 1.f;
    else if (!cpu) f = s.median / s.aim * (s.gpu && s.gpuSlow > 0.f ? (std::min)(1.f, kGpuAim / s.gpuSlow) : 0.9f);
    f = (std::min)((std::max)(f, 0.4f), 1.2f);
    float k = sqrtf(f);
    unsigned w = (unsigned(float(FullW()) * k) + 4) & ~7u, h = (unsigned(float(FullH()) * k) + 4) & ~7u;
    if (int(w) > fw || int(h) > fh) w = unsigned(fw), h = unsigned(fh);   // never past the full size
    bool finish = cpu || step >= maxd || fabsf(f - 1.f) < 0.05f;
    if (cpu) {
        double fast = 0.0, best = 0.0;
        struct Dr { unsigned w, h; double sc, fps; bool ok; } dr[6] = {};
        for (int i = 1; i <= step && i <= 5; i++) {
            wchar_t k2[8], v2[128];
            swprintf_s(k2, L"s%d", i);
            GetPrivateProfileStringW(L"tune", k2, L"", v2, 128, ini);
            Dr& x = dr[i];
            x.ok = swscanf_s(v2, L"%ux%u %lf %lf", &x.w, &x.h, &x.sc, &x.fps) == 4 && x.w >= 320 && x.h >= 320;
            if (x.ok) fast = (std::max)(fast, x.fps);
        }
        for (int i = 1; i <= step && i <= 5; i++)
            if (dr[i].ok && dr[i].fps >= fast * 0.95 && double(dr[i].w) * dr[i].h > best) best = double(dr[i].w) * dr[i].h, w = dr[i].w, h = dr[i].h;
    }
    wchar_t v[64];
    if (!finish) {
        swprintf_s(v, L"%d", step + 1);
        WritePrivateProfileStringW(L"tune", L"step", v, ini);
        swprintf_s(v, L"%ux%u", w, h);
        WritePrivateProfileStringW(L"tune", L"size", v, ini);
        WritePrivateProfileStringW(L"tune", L"scale", nullptr, ini);
        WritePrivateProfileStringW(L"tune", L"pred", nullptr, ini);
        (void)maxd;   // (the next size applies at once: camhook's "Learning mode adjusting...")
        Log("tune: drive %d of %d (the size alone, no upscaler): busiest tenth at %.0f%% of the aim - next %ux%u", step, maxd,
            100.f / f, w, h);
        return;
    }
    swprintf_s(v, L"%ux%u", w, h);
    WritePrivateProfileStringW(ResSlot(mode), g_headsetNow, v, ini);
    WritePrivateProfileStringW(L"tune", L"result", v, ini);
    WritePrivateProfileStringW(L"tune", L"render", nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"output", nullptr, ini);
    swprintf_s(v, L"%d", step);
    WritePrivateProfileStringW(L"tune", L"drives", v, ini);
    const wchar_t* verdict = cpu ? L"cpu" : f < 0.95f ? L"gpu" : L"ok";
    WritePrivateProfileStringW(L"tune", L"verdict", verdict, ini);
    WritePrivateProfileStringW(L"tune", L"done", L"1", ini);
    WritePrivateProfileStringW(L"tune", L"step", L"0", ini);
    WritePrivateProfileStringW(L"tune", L"size", nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"scale", nullptr, ini);
    WritePrivateProfileStringW(L"tune", L"pred", nullptr, ini);
    Log("tune: done after %d drives (the size alone) - %ux%u is the headset's own setting now (%ls)", step, w, h, verdict);
    if (TuneTryHalf(ini, mode, w, h, fw, fh, f < 0.95f || cpu) || TuneBothDone(ini)) return;
    XrToastFor(12000, "Learning mode is done!\nPause the game to see the results.");
    XrLearnDoneRaise(g_halfRate);
}

// ---- learning mode's drives ("Tune for my PC" until 2026-10-23; [tune] in the ini; XrStartPlan or Settings starts it) ----
// A few planned drives of 3 minutes each, the game restarted in between; the headset says when each one is done.
//   drive 1  whatever Automatic starts with
//   drive 2  the same size at a clearly different render scale (67% <-> 50%): the experiment that tells the work that
//            follows the rendered pixels from the work that follows the output size
//   drive 3  the best size and scale from those two, as a check: more than 7% off the time the fit said, and one more
//            drive at the refitted best (5 drives at most)
// A drive 1 below the headset's rate with the GPU not busy (under kGpuLimit in its slow windows) first gets a smaller
// size at the same render scale, and the experiment comes after: there the GPU idles and clocks down, so its times are no
// measure. Below the rate with the GPU at its limit the times are good (GrayHorizon's 5090, 2026-10-29: 64% at the rate, 97% load) (a 4080 SUPER on Virtual Desktop,
// 2026-10-29: 57% and 67% took the same time, and the fit said the render scale hardly mattered). Such drives are left out
// of the fit once two drives ran at the rate. It never finishes on a render scale below the lowest one driven: that one
// is driven first (the same player: done at 50%, never driven, the lowest drive 57%).
// Then the best from all of them becomes the headset's own Manual size and render scale ([resolutions(_canted)] and its
// upscale_scale), with what mattered and advice in [tune] for GrayHorizon Settings. The render scale is the upscaler's, so
// it needs DLSS or FSR. (GrayHorizon, 2026-10-22: Automatic changing on its own was too much to explain; this is done on purpose,
// and the result is the player's to fine-tune.)
void TuneTick()
{
    static bool counted;   // one drive per game start
    if (counted || !g_ow || !g_oh || !g_w || !g_h || !g_headsetNow[0]) return;
    wchar_t ini[MAX_PATH], hs[64], md[8], v[128];
    XrSettingsPath(ini);
    int step = int(GetPrivateProfileIntW(L"tune", L"step", 0, ini));
    if (step < 1 || g_setupStart) return;   // (a setup start is never a learning drive: its size was a first guess)
    int mode = !g_perEye ? 2 : g_canted ? 0 : 1;
    GetPrivateProfileStringW(L"tune", L"headset", L"", hs, 64, ini);
    GetPrivateProfileStringW(L"tune", L"mode", L"", md, 8, ini);
    if (_wcsicmp(hs, g_headsetNow) || !md[0] || _wtoi(md) != mode || !TuneHalfOk(ini)) return;   // another headset, per-eye mode, or frame rate
    bool upOn = DlssActive() && g_ow >= g_w;   // without an upscaler: the size alone (TuneSizeOnly)
    {   // the drive has to be the planned one: the planned size (and render scale). Since 2026-12-04 the game is not
        // restarted for it: camhook applies the size at once (LiveTarget), and the drive counts from then on.
        int pw = 0, ph = 0;
        GetPrivateProfileStringW(L"tune", L"size", L"", v, 128, ini);
        bool off = swscanf_s(v, L"%dx%d", &pw, &ph) == 2 && (abs(pw - int(FullW())) > 16 || abs(ph - int(FullH())) > 16);
        GetPrivateProfileStringW(L"tune", L"scale", L"", v, 128, ini);
        float psc = float(_wtof(v));
        if (upOn && psc >= 0.33f && fabsf(psc - float(g_w) / float(g_ow)) > 0.02f) off = true;
        if (off && !CamLiveChangeWaits()) off = false;   // (2026-12-17: nothing a change would bring closer - the drive counts as it runs)
        if (off) return;   // (not there yet: camhook is applying it)
    }
    AcquireSRWLockShared(&g_perfLock);
    PerfSum s = PerfSummarise(72);
    // Adaptive length (2026-12-04, GrayHorizon: shorter drives now that there is no restart): at least 90 s, then done as soon
    // as the last minute agrees with the part of the drive before it (GPU ms per eye picture, medians within 2%, and both
    // at the headset's rate or both not); 3 minutes at the most, as before. Looked at every 30 s (PerfWrite).
    float early = 0.f, late = 0.f;
    if (s.n >= 18 && s.n < 36) {
        size_t end = g_perf.size(), mid = end - 12, from = end - s.n;
        auto med = [&](size_t a, size_t b, float* full) {
            std::vector<float> v;
            size_t ok = 0;
            for (size_t i = a; i < b; i++) {
                const PerfWin& w = g_perf[i];
                if (w.gpu >= 0.f && w.pairs > 0.f) v.push_back(w.gpu / 100.f * 1000.f / (EyesPerFrame() * w.pairs));
                if (s.aim > 0.f && w.pairs >= 0.97f * s.aim) ok++;
            }
            *full = b > a ? float(ok) / float(b - a) : 0.f;
            return PerfMedian(v);
        };
        float fe = 0.f, fl = 0.f;
        early = med(from, mid, &fe), late = med(mid, end, &fl);
        if (!(early > 0.f && late > 0.f && fabsf(late - early) <= 0.02f * early && (fe >= 0.75f) == (fl >= 0.75f))) early = -1.f;
    }
    ReleaseSRWLockShared(&g_perfLock);
    if (s.n < 18 || s.target <= 0.f || (s.n < 36 && early <= 0.f)) return;   // (since the last live change)
    if (s.n < 36)
        Log("tune: drive %d settled after %zu s (%.3f ms per eye picture, the last minute %.3f) - counted", step, s.n * 5, early, late);
    if (s.busyMed <= 0.f) {   // every window had no GPU sample: nothing to learn, and this drive is not repeated next launch
        counted = true;
        WritePrivateProfileStringW(L"tune", L"step", L"0", ini);
        WritePrivateProfileStringW(L"tune", L"verdict", L"nogpu", ini);
        WritePrivateProfileStringW(L"tune", L"done", nullptr, ini);
        XrToastFor(15000, "Learning mode stopped.\nNo GPU load is reported,\nso there is nothing to learn from.");
        Log("tune: stopped after 3 minutes - no GPU reading, so no size was learned");
        return;
    }
    {   // rate check: logged and kept per drive. half_rate=auto: drive 1 decides the rate (XrHalfRateFor) - the plan starts
        // again at the rate that fits, at this drive's size (half rate: half the work per refresh; full rate: only chosen
        // when this picture's GPU time fits it too). A half_rate the player set is left alone (log + rate_hint only).
        char rt[200];
        int rk = RateCheck(s, rt, sizeof rt);
        Log("tune: rate check after drive %d (%s): %s", step, g_halfRate ? "half rate" : "full rate", rt);
        static const wchar_t* const kHint[] = {L"", L"half", L"half", L"full", L"either"};
        // (a full-rate drive called borderline that held the rate anyway: "either" - full rate stays a choice on the summary)
        bool heldAnyway = rk == 2 && !g_halfRate && s.target > 0.f && s.fullPct >= 95.f;
        if (rk) WritePrivateProfileStringW(L"tune", L"rate_hint", heldAnyway ? L"either" : kHint[rk], ini);   // (not measured: the last verdict stays)
        wchar_t hsec[96];
        swprintf_s(hsec, L"headset_%ls", g_headsetNow);
        if (g_halfRateAuto && step == 1 && rk && !GetPrivateProfileIntW(L"tune", L"rate_switched", 0, ini)) {
            bool toHalf = !g_halfRate && (rk == 1 || rk == 2), toFull = g_halfRate && rk == 3;
            // (2026-12-17, GrayHorizon's FH5: drive 1 at full rate held 72 Hz all the time, but its CPU's busiest tenth was past 85%
            // of the frame - "borderline" - so learning went on at half rate only and the summary offered no full rate. A
            // borderline full-rate drive that held the rate learns full rate first, then half rate: both are offered.)
            if (toHalf && heldAnyway) {
                toHalf = false;
                Log("tune: rate - full rate borderline but held (%.0f%% of the time): full rate learned first, then half rate", s.fullPct);
            }
            if (toHalf || toFull) {
                bool half = toHalf;
                WritePrivateProfileStringW(hsec, L"rate", half ? L"half" : L"full", ini);
                WritePrivateProfileStringW(L"settings", L"half_rate_auto", half ? L"1" : L"0", ini);
                const wchar_t* slot = mode == 0 ? (half ? L"resolutions_canted_half" : L"resolutions_canted")
                                                : (half ? L"resolutions_half" : L"resolutions");
                wchar_t own[40] = L"";
                GetPrivateProfileStringW(slot, g_headsetNow, L"", own, 40, ini);
                // (2026-12-18, GrayHorizon: learning mode always learns again - an older size at that rate (from before an
                // update or a trim change) is not taken as the answer; it stays saved until this run's result replaces it)
                if (own[0]) Log("tune: rate - %s chosen; its earlier size there (%ls) is learned again", half ? "half rate" : "full rate", own);
                wchar_t m[8], sz[40], sc[16];
                swprintf_s(m, L"%d", mode);
                swprintf_s(sz, L"%ux%u", FullW(), FullH());
                swprintf_s(sc, L"%.2f", g_ow ? double(g_w) / double(g_ow) : 1.0);
                WritePrivateProfileStringW(L"tune", nullptr, nullptr, ini);
                WritePrivateProfileStringW(L"tune", L"step", L"1", ini);
                WritePrivateProfileStringW(L"tune", L"max", L"3", ini);
                WritePrivateProfileStringW(L"tune", L"headset", g_headsetNow, ini);
                WritePrivateProfileStringW(L"tune", L"mode", m, ini);
                WritePrivateProfileStringW(L"tune", L"half", half ? L"1" : L"0", ini);
                WritePrivateProfileStringW(L"tune", L"seeded", L"1", ini);   // (TuneSeedHalf not wanted: this size is the start)
                WritePrivateProfileStringW(L"tune", L"rate_switched", L"1", ini);
                WritePrivateProfileStringW(L"tune", L"rate_hint", kHint[rk], ini);
                WritePrivateProfileStringW(L"tune", L"size", sz, ini);
                if (DlssActive() && g_ow >= g_w) WritePrivateProfileStringW(L"tune", L"scale", sc, ini);
                XrRequestHalfRate(half);   // (live, 2026-12-04: no restart - the drives go on at that rate)
                // (no toast: GrayHorizon 2026-12-16 - the rate is explained on the summary page when learning is done, not mid-drive)
                Log("tune: rate - learning goes on at %s from drive 1 at %ls (render scale %ls)", half ? "half rate" : "full rate", sz, sc);
                return;
            }
            WritePrivateProfileStringW(hsec, L"rate", g_halfRate ? L"half" : L"full", ini);   // the rate it learns at is the right one
        }
    }
    int fw = 0, fh = 0;
    if (!XrFullSize(ini, g_headsetNow, mode, &fw, &fh)) {
        counted = true;
        return;
    }
    XrPerfRestart("learning mode: drive counted");   // (the next drive measures afresh, also at the same size)
    wchar_t key[8];
    swprintf_s(key, L"d%d", step);
    swprintf_s(v, L"%ux%u %ux%u %.3f", g_w, g_h, g_ow, g_oh, s.busyMed);
    WritePrivateProfileStringW(L"tune", key, v, ini);
    swprintf_s(key, L"s%d", step);   // its setting (untrimmed size, render scale) and frame rate
    swprintf_s(v, L"%ux%u %.2f %.1f", FullW(), FullH(), double(g_w) / double(g_ow), double(s.median));
    WritePrivateProfileStringW(L"tune", key, v, ini);
    // a<N>: 100 when its GPU times are good (at the headset's rate, or below it with the GPU at its limit), else the %
    // of its windows at the rate
    bool atRate = s.fullPct >= 75.f || !s.gpu || s.gpuSlow >= kGpuLimit;
    swprintf_s(key, L"a%d", step);
    swprintf_s(v, L"%.0f", atRate ? 100.0 : double(s.fullPct));
    WritePrivateProfileStringW(L"tune", key, v, ini);
    swprintf_s(key, L"g%d", step);   // g<N>: its typical GPU load (the CPU-limited grow drive below)
    swprintf_s(v, L"%.0f", s.gpu ? double(s.gpuMed) : -1.0);
    WritePrivateProfileStringW(L"tune", key, v, ini);
    if (!upOn) {
        TuneSizeOnly(ini, s, step, mode, fw, fh);
        return;
    }
    // what the tuning drives so far say
    std::vector<FitPt> d;
    std::vector<bool> slow;   // its GPU times no measure (a<N> under 75; an older run without it: good)
    int fast = 0;
    for (int i = 1; i <= step; i++) {
        swprintf_s(key, L"d%d", i);
        GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
        FitPt p = FitParse(v);
        if (!p.ok) continue;
        swprintf_s(key, L"a%d", i);
        bool sl = GetPrivateProfileIntW(L"tune", key, 100, ini) < 75;
        d.push_back(p), slow.push_back(sl), fast += !sl;
    }
    int seeds = int(GetPrivateProfileIntW(L"tune", L"seeds", 0, ini));   // half rate: the full-rate drives (TuneSeedHalf)
    for (int i = 1; i <= seeds && i <= 5; i++) {
        swprintf_s(key, L"f%d", i);
        GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
        FitPt p = FitParse(v);
        if (p.ok) d.push_back(p), slow.push_back(false), fast++;
    }
    int firstFit = seeds ? 2 : 3;   // the first drive at a fitted size: after the render-scale experiment, or at once
    std::vector<const FitPt*> pts;   // the drives below the rate only while fewer than two ran at it
    for (size_t i = 0; i < d.size(); i++)
        if (!slow[i] || fast < 2) pts.push_back(&d[i]);
    double lowSc = 1.0;               // the lowest render scale driven
    for (const FitPt* p : pts) lowSc = (std::min)(lowSc, sqrt(p->r / p->o));
    double busy = s.busyMed, r0 = double(g_w) * double(g_h), o0 = double(g_ow) * double(g_oh);
    double up = (std::min)(double(s.upMed), busy * 0.9);
    double A = (busy - up) / r0, B = up / o0;
    bool learned = FitSplit(pts, r0, o0, busy, up, &A, &B);
    double want = kGpuAim / 100.0 * 1000.0 / (2.0 * s.target) * (s.busyP90 > 0.f ? double(s.busyMed) / double(s.busyP90) : 1.0);
    double s0 = double(g_w) / double(g_ow), sc = kScaleMax, pred = 0.0;
    unsigned w = 0, h = 0;
    SizeChoose(A, B, fw, fh, want, s0, 0.0, &sc, &w, &h, &pred);
    int maxd = int(GetPrivateProfileIntW(L"tune", L"max", 3, ini));
    GetPrivateProfileStringW(L"tune", L"pred", L"", v, 128, ini);
    double was = _wtof(v);   // what the fit said this drive would take
    double off = was > 0.0 ? fabs(busy - was) / was : 0.0;
    Log("tune: drive %d of %d: %.3f ms per eye picture at %ux%u, %.0f%%%s; fit %s: rendered %.0f%% / output %.0f%%; best %ux%u at %.0f%%",
        step, maxd, busy, FullW(), FullH(), s0 * 100.0, was > 0.0 ? "" : "",
        learned ? (seeds ? "learned (with the full-rate drives)" : "learned") : "assumed",
        100.0 * A * r0 / busy, 100.0 * B * o0 / busy, w, h, sc * 100.0);
    if (was > 0.0) Log("tune: the fit said %.3f ms for this drive - %.1f%% off", was, off * 100.0);
    if (pts.size() < d.size())
        Log("tune: %zu drive(s) below the headset's rate left out of the fit (the GPU idles there, so their times are no measure)",
            d.size() - pts.size());
    wchar_t ns[40] = L"", nc[16] = L"", np[24] = L"";
    // (was: a drive at a fitted size, so one that checked the fit - not the experiment)
    // (GrayHorizon 2026-12-17: half rate after a full-rate pass - it learns from those drives too - stops at 3 drives, not 5: an
    // FH5 run took 10 drives, 34 minutes, the fit's misses in busy areas each asking for one more)
    int capd = g_halfRate && GetPrivateProfileIntW(L"tune", L"both", 0, ini) ? 3 : 5;
    bool finish = step >= capd || (step >= firstFit && learned && was > 0.0 && off <= 0.07);
    // Early finish (2026-12-04): the best the fit picks is a setting already driven - at the headset's rate, within the
    // time aimed at - so that drive is its measurement and no confirming drive is needed (GrayHorizon's 5090: the best was drive 1).
    if (!finish && learned && step >= 2) {
        for (int i = 1; i <= step && i <= 5 && !finish; i++) {
            unsigned dw = 0, dh = 0, r1 = 0, r2 = 0, o1 = 0, o2 = 0;
            double dsc = 0.0, dfps = 0.0, db = 0.0;
            swprintf_s(key, L"s%d", i);
            GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
            if (swscanf_s(v, L"%ux%u %lf %lf", &dw, &dh, &dsc, &dfps) != 4) continue;
            swprintf_s(key, L"a%d", i);
            if (GetPrivateProfileIntW(L"tune", key, 100, ini) < 100) continue;
            swprintf_s(key, L"d%d", i);
            GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
            if (swscanf_s(v, L"%ux%u %ux%u %lf", &r1, &r2, &o1, &o2, &db) != 5) continue;
            if (abs(int(dw) - int(w)) <= 24 && abs(int(dh) - int(h)) <= 24 && fabs(dsc - sc) <= 0.02 && db <= want * 1.02) {
                finish = true;
                Log("tune: the best, %ux%u at %.0f%%, is drive %d's setting (%.3f ms, aim %.3f) - done without a confirming drive", w, h,
                    sc * 100.0, i, db, want);
            }
        }
    }
    bool cpu = s.fullPct < 90.f && s.gpu && s.gpuSlow < kGpuLimit;
    // A next drive that would repeat a setting already driven below the headset's rate tells nothing new: that drive is
    // left out of the fit, so the fit can pick its setting again (GrayHorizon's FH4 run at 72 Hz, 2026-12-16: drive 4 at 100%
    // ran 62 fps with the GPU at 72%, and drive 5 was planned at 100% again). The CPU (or the game) holds that setting
    // back, so finish now with the CPU-limited pick among the drives (and half rate after it, TuneTryHalf).
    if (!finish && learned && step >= firstFit) {
        for (int i = 1; i <= step && i <= 5 && !finish; i++) {
            unsigned dw = 0, dh = 0;
            double dsc = 0.0, dfps = 0.0;
            swprintf_s(key, L"s%d", i);
            GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
            if (swscanf_s(v, L"%ux%u %lf %lf", &dw, &dh, &dsc, &dfps) != 4) continue;
            swprintf_s(key, L"a%d", i);
            if (GetPrivateProfileIntW(L"tune", key, 100, ini) >= 75) continue;
            if (abs(int(dw) - int(w)) <= 24 && abs(int(dh) - int(h)) <= 24 && fabs(dsc - sc) <= 0.02) {
                finish = true, cpu = true;
                Log("tune: the best, %ux%u at %.0f%%, is drive %d's setting, which ran below the headset's rate (%.1f fps) - no repeat, done with the CPU-limited pick",
                    w, h, sc * 100.0, i, dfps);
            }
        }
    }
    if (finish && !cpu && learned && sc < lowSc - 0.015) {   // a render scale no drive measured
        if (step < capd) {
            finish = false;
            Log("tune: the best, %ux%u at %.0f%%, is below the lowest render scale driven (%.0f%%) - one more drive to measure it",
                w, h, sc * 100.0, lowSc * 100.0);
        } else {
            SizeChoose(A, B, fw, fh, want, s0, 0.0, &sc, &w, &h, &pred, lowSc - 0.005);
            Log("tune: the render scale kept at the lowest driven: %ux%u at %.0f%%", w, h, sc * 100.0);
        }
    }
    // (GrayHorizon's FH6 run, 2026-12-16: the fit, scaled to drive 5 that ran 12% under it, put 100% at 9.5 ms - drive 4 had
    // measured that very setting at 11.0 ms, over the aim, with frames dropped. The last drive then finished on it.)
    // A setting a drive measured over the aim is not the result: the driven setting with the most pixels under it is.
    if (finish && !cpu) {
        struct Dv { unsigned w, h; double sc, ms, r, o; bool ok; } dv[6] = {};
        int over = 0;
        for (int i = 1; i <= step && i <= 5; i++) {
            wchar_t k2[8], v2[128];
            swprintf_s(k2, L"s%d", i);
            GetPrivateProfileStringW(L"tune", k2, L"", v2, 128, ini);
            Dv& x = dv[i];
            double fps = 0.0;
            if (swscanf_s(v2, L"%ux%u %lf %lf", &x.w, &x.h, &x.sc, &fps) != 4 || x.w < 320 || x.h < 320) continue;
            swprintf_s(k2, L"d%d", i);
            GetPrivateProfileStringW(L"tune", k2, L"", v2, 128, ini);
            FitPt pt = FitParse(v2);
            if (!pt.ok) continue;
            x.ms = pt.ms, x.r = pt.r, x.o = pt.o, x.ok = true;
            if (abs(int(x.w) - int(w)) <= 24 && abs(int(x.h) - int(h)) <= 24 && fabs(x.sc - sc) <= 0.02 && x.ms > want * 1.02)
                over = i;
        }
        if (over) {
            int pick = 0;
            for (int i = 1; i <= step && i <= 5; i++)
                if (dv[i].ok && dv[i].ms <= want * 1.02 &&
                    (!pick || dv[i].r > dv[pick].r * 1.001 || (dv[i].r >= dv[pick].r * 0.999 && dv[i].o > dv[pick].o)))
                    pick = i;
            if (!pick)   // none under the aim: the fastest drive
                for (int i = 1; i <= step && i <= 5; i++)
                    if (dv[i].ok && (!pick || dv[i].ms < dv[pick].ms)) pick = i;
            if (pick && pick != over) {
                Log("tune: the fit's best, %ux%u at %.0f%%, measured %.3f ms in drive %d (aim %.3f) - drive %d's %ux%u at %.0f%% instead (%.3f ms)",
                    w, h, sc * 100.0, dv[over].ms, over, want, pick, dv[pick].w, dv[pick].h, dv[pick].sc * 100.0, dv[pick].ms);
                w = dv[pick].w, h = dv[pick].h, sc = dv[pick].sc, pred = dv[pick].ms;
            }
        }
    }
    // CPU-limited with the GPU well under its limit (GitHub tester, RTX 5080, 2026-12-22: all 4 drives at 88 pairs/s with
    // the GPU at ~55%, none bigger than drive 1's 65% of the full size - the pick below only chooses among drives, so it
    // settled on a soft picture with half the GPU idle): one more drive, once, at a bigger size the GPU load says fits.
    // The pick then takes it if it kept the frame rate (within 5%), else the drive before.
    if (finish && cpu && step < 5 && !GetPrivateProfileIntW(L"tune", L"grow", 0, ini)) {
        unsigned bw = 0, bh = 0;
        double bsc = 0.0, bg = -1.0;
        for (int i = 1; i <= step; i++) {   // the biggest picture driven, and its GPU load
            unsigned dw = 0, dh = 0;
            double dsc = 0.0, dfps = 0.0;
            swprintf_s(key, L"s%d", i);
            GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
            if (swscanf_s(v, L"%ux%u %lf %lf", &dw, &dh, &dsc, &dfps) != 4 || dw < 320 || dh < 320) continue;
            swprintf_s(key, L"g%d", i);
            GetPrivateProfileStringW(L"tune", key, L"", v, 128, ini);
            double g = v[0] ? _wtof(v) : -1.0;
            if (g <= 0.0) continue;
            if (double(dw) * dh > double(bw) * bh) bw = dw, bh = dh, bsc = dsc, bg = g;
        }
        if (bw && bg > 0.0 && bg < kGpuRoom - 5.0) {
            double k = sqrt((kGpuRoom - 5.0) / bg);   // GPU load about in step with the pixels: aim 75%
            unsigned nw = UINT(double(bw) * k / 8.0 + 0.5) * 8, nh = UINT(double(bh) * k / 8.0 + 0.5) * 8;
            if (int(nw) > fw || int(nh) > fh) {   // never past the full size, in its shape
                double c = (std::min)(double(fw) / nw, double(fh) / nh);
                nw = UINT(double(nw) * c) & ~7u, nh = UINT(double(nh) * c) & ~7u;
            }
            if (double(nw) * nh >= double(bw) * bh * 1.15) {   // worth a drive: 15% more pixels or more
                WritePrivateProfileStringW(L"tune", L"grow", L"1", ini);
                swprintf_s(ns, L"%ux%u", nw, nh);
                swprintf_s(nc, L"%.2f", bsc);
                np[0] = 0;
                maxd = step + 1;
                Log("tune: CPU-limited with the GPU at %.0f%% at %ux%u - one more drive at a bigger size, %ux%u at %.0f%% (kept if the frame rate holds)",
                    bg, bw, bh, nw, nh, bsc * 100.0);
                goto planned;
            }
        }
    }
    if (finish) {
        if (cpu) {
            // The CPU (or the game) holds the frame rate back: a smaller picture saved GPU time but gained no frames
            // (GrayHorizon's 4 drives, 2026-10-23: the biggest ran fastest). So not a fitted size nobody drove, but the
            // best-looking drive - most pixels rendered, then the larger picture - within 5% of the fastest (1 pair/s until 2026-10-30: a player's lighter drive alone beat that).
            struct Dr { unsigned w, h; double sc, fps, r, o; bool ok; } dr[6] = {};
            double fast = 0.0;
            for (int i = 1; i <= step && i <= 5; i++) {
                wchar_t k2[8], v2[128];
                swprintf_s(k2, L"s%d", i);
                GetPrivateProfileStringW(L"tune", k2, L"", v2, 128, ini);
                Dr& x = dr[i];
                if (swscanf_s(v2, L"%ux%u %lf %lf", &x.w, &x.h, &x.sc, &x.fps) != 4 || x.w < 320 || x.h < 320) continue;
                swprintf_s(k2, L"d%d", i);
                GetPrivateProfileStringW(L"tune", k2, L"", v2, 128, ini);
                FitPt pt = FitParse(v2);
                if (!pt.ok) continue;
                x.r = pt.r, x.o = pt.o, x.ok = true;
                fast = (std::max)(fast, x.fps);
            }
            int pick = 0;
            for (int i = 1; i <= step && i <= 5; i++)
                if (dr[i].ok && dr[i].fps >= fast * 0.95 &&
                    (!pick || dr[i].r > dr[pick].r * 1.001 || (dr[i].r >= dr[pick].r * 0.999 && dr[i].o > dr[pick].o)))
                    pick = i;
            if (pick) {
                Log("tune: CPU-limited - drive %d (%ux%u at %.0f%%, %.1f pairs/s; the fastest %.1f) instead of the fitted %ux%u at %.0f%%",
                    pick, dr[pick].w, dr[pick].h, dr[pick].sc * 100.0, PairsShown(float(dr[pick].fps)), PairsShown(float(fast)), w, h, sc * 100.0);
                w = dr[pick].w, h = dr[pick].h, sc = dr[pick].sc;
            }
        }
        // the headset's own size and render scale: Manual from now on, the player's to fine-tune
        swprintf_s(ns, L"%ux%u", w, h);
        WritePrivateProfileStringW(ResSlot(mode), g_headsetNow, ns, ini);
        wchar_t hsec[96];
        swprintf_s(hsec, L"headset_%ls", g_headsetNow);
        swprintf_s(nc, L"%.2f", sc);
        WritePrivateProfileStringW(hsec, g_halfRate ? L"upscale_scale_half" : L"upscale_scale", nc, ini);
        if (!g_halfRate) {   // the drives it learned from, for a half-rate run later (TuneSeedHalf); [tune] may be cleared by then
            std::wstring all;
            for (const FitPt* p : pts) all += (all.empty() ? L"" : L";") + p->txt;
            wchar_t fk[24];
            swprintf_s(fk, L"full_drives_%d", mode);
            WritePrivateProfileStringW(hsec, fk, all.c_str(), ini);
        }
        double trim = TrimShare(), of = double(w) * double(h) * trim;
        double rr = A * of * sc * sc, oo = B * of;
        int rp = int(100.0 * rr / (rr + oo) + 0.5);
        bool tooSlow = pred > want * 1.05;   // even the smallest it may go does not reach the headset's rate
        const wchar_t* verdict = cpu ? L"cpu" : tooSlow ? L"gpu" : L"ok";
        swprintf_s(v, L"%ux%u %.2f", w, h, sc);
        WritePrivateProfileStringW(L"tune", L"result", v, ini);
        swprintf_s(v, L"%d", rp);
        WritePrivateProfileStringW(L"tune", L"render", v, ini);
        swprintf_s(v, L"%d", 100 - rp);
        WritePrivateProfileStringW(L"tune", L"output", v, ini);
        swprintf_s(v, L"%d", step);
        WritePrivateProfileStringW(L"tune", L"drives", v, ini);
        WritePrivateProfileStringW(L"tune", L"verdict", verdict, ini);
        WritePrivateProfileStringW(L"tune", L"done", L"1", ini);
        WritePrivateProfileStringW(L"tune", L"step", L"0", ini);
        WritePrivateProfileStringW(L"tune", L"size", nullptr, ini);
        WritePrivateProfileStringW(L"tune", L"scale", nullptr, ini);
        WritePrivateProfileStringW(L"tune", L"pred", nullptr, ini);
        Log("tune: done after %d drives - %ux%u at %.2f is the headset's own setting now (%ls)", step, w, h, sc, verdict);
        if (TuneTryHalf(ini, mode, w, h, fw, fh, tooSlow || cpu, sc) || TuneBothDone(ini)) return;
        XrToastFor(12000, "Learning mode is done!\nPause the game to see the results.");
        XrLearnDoneRaise(g_halfRate);
        return;
    }
    if (step == 1 && !learned && !atRate) {   // below the headset's rate: first a size that reaches it, the same render scale
        SizeChoose(A, B, fw, fh, want, s0, 0.005, &sc, &w, &h, &pred);
        // (that size can be this drive's own - the fit's guess says it already fits, e.g. CPU-limited on SteamVR 2026-12-04:
        // drive 2 was drive 1 again, 2 minutes for nothing) - then straight to the render-scale test
        if (abs(int(w) - int(FullW())) <= 24 && abs(int(h) - int(FullH())) <= 24 && fabs(sc - s0) <= 0.02) {
            swprintf_s(ns, L"%ux%u", FullW(), FullH());
            swprintf_s(nc, L"%.2f", s0 >= 0.6 ? double(kScaleMin) : double(kScaleMax));
            Log("tune: drive 1 ran below the headset's rate (%.0f%% of the time at it, GPU %.0f%%), and the smaller size would be this one - the render-scale test next",
                double(s.fullPct), double(s.gpuSlow));
            goto planned;
        }
        maxd = (std::max)(maxd, step + 3);
        swprintf_s(ns, L"%ux%u", w, h);
        swprintf_s(nc, L"%.2f", sc);
        swprintf_s(np, L"%.3f", pred);
        Log("tune: drive 1 ran at the headset's rate %.0f%% of the time with the GPU at %.0f%% - first a smaller size, then the render-scale test",
            double(s.fullPct), double(s.gpuSlow));
    } else if (step <= 2 && !learned) {   // the experiment: the same size, the render scale far from now
        swprintf_s(ns, L"%ux%u", FullW(), FullH());
        swprintf_s(nc, L"%.2f", s0 >= 0.6 ? double(kScaleMin) : double(kScaleMax));
    } else {           // the best so far; a drive that came out off the fit gets one more
        if (step >= firstFit) maxd = (std::max)(maxd, step + 1);
        if (seeds && step < 3 && fabs(sc - s0) > 0.15) {   // a fit mostly from the full-rate drives: 15 points a drive at most
            double fsc = sc;
            SizeChoose(A, B, fw, fh, want, s0, 0.15, &sc, &w, &h, &pred);
            maxd = (std::max)(maxd, step + 2);
            Log("tune: the fit's %.0f%% is far from this drive's %.0f%% - %.0f%% next (15 points a drive while the fit leans on the full-rate drives)",
                fsc * 100.0, s0 * 100.0, sc * 100.0);
        }
        swprintf_s(ns, L"%ux%u", w, h);
        swprintf_s(nc, L"%.2f", sc);
        swprintf_s(np, L"%.3f", pred);
    }
planned:
    swprintf_s(v, L"%d", step + 1);
    WritePrivateProfileStringW(L"tune", L"step", v, ini);
    swprintf_s(v, L"%d", maxd);
    WritePrivateProfileStringW(L"tune", L"max", v, ini);
    WritePrivateProfileStringW(L"tune", L"size", ns, ini);
    WritePrivateProfileStringW(L"tune", L"scale", nc, ini);
    WritePrivateProfileStringW(L"tune", L"pred", np[0] ? np : nullptr, ini);
    if (step >= firstFit)
        Log("tune: one more drive to confirm");
    // (the next size applies at once: camhook's "Learning mode adjusting...")
    Log("tune: next, drive %d of %d at %ls, render scale %ls", step + 1, maxd, ns, nc);
}

// one file of the summary (PerfWrite): the menu's language when g_perfTr, else English
void PerfWriteFile(const wchar_t* path, const PerfSum& all, const PerfSum& minute, bool have, unsigned sw, unsigned sh, float ssc)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"w") != 0 || !f) return;
    if (g_perfTr) fputs("\xEF\xBB\xBF", f);   // (UTF-8: Notepad reads it as such)
    SYSTEMTIME t;
    GetLocalTime(&t);
    PerfF(f, "%s VR mod %s - performance summary, written %04u-%02u-%02u %02u:%02u:%02u\n", "FH6", FH4VR_VERSION, t.wYear, t.wMonth, t.wDay,
          t.wHour, t.wMinute, t.wSecond);
    fprintf(f, "%s", PerfTr("(rewritten every 30 s of VR driving; the performance hotkey turns a live display of the last 30 s on / off in the headset)\n\n"));
    fprintf(f, "%s", PerfTr("Setup\n"));
    PerfF(f, "  Headset image:     %ux%u per eye, headset %ls\n", g_ow, g_oh, g_headsetNow[0] ? g_headsetNow : L"?");
    if (g_fullH || g_fullW)
        PerfF(f, "  Trim:              top %.1f%%, bottom %.1f%%, inner (nose side) %.1f%%, outer %.1f%% of a %ux%u picture not drawn\n",
              g_trimTop * 100.f, g_trimBot * 100.f, g_trimIn * 100.f, g_trimOut * 100.f, FullW(), FullH());
    if (g_ow != g_w || g_oh != g_h)
        PerfF(f, "  Game renders:      %ux%u (upscaled to the headset image)\n", g_w, g_h);
    else
        fprintf(f, "%s", DlssActive() ? PerfTr("  Game renders:      the same size (the upscaler as anti-aliasing only: DLAA)\n")
                                      : PerfTr("  Game renders:      the same size (no upscaling)\n"));
    {
        wchar_t ini[MAX_PATH], card[128];
        XrSettingsPath(ini);
        GetPrivateProfileStringW(L"settings", L"gpu_card", L"?", card, 128, ini);
        PerfF(f, "  Graphics card:     %ls\n", card);
    }
    PerfF(f, "  Per-eye rendering: %s%s\n", !g_perEye ? PerfTr("off (one wide view for both eyes)") : g_canted ? PerfTr("on, canted") : PerfTr("on, off-centre"),
          g_halfRate ? (g_afrWarp ? PerfTr("; frame generation") : PerfTr("; half rate")) : "");
    fprintf(f, "\n");
    PerfBlock(f, N_("Whole session"), all);
    PerfBlock(f, N_("Last minute"), minute);
    char rate[sizeof g_rateText * 2];
    if (g_perfTr) RateCheck(all, rate, sizeof rate);
    else strcpy_s(rate, g_rateText);
    PerfF(f, "Full rate check (%s now)\n  %s.\n\n", g_halfRate ? PerfTr("half rate") : PerfTr("full rate"), rate);
    if (have && ssc > 0.f)
        PerfF(f, "Suggested size\n  %ux%u per eye at a render scale of %.0f%%, instead of %ux%u at %.0f%%, from the medians of the last 6\n"
                 "  minutes of driving (the full size first, the render scale down to 50%% before the size comes down).\n"
                 "  GrayHorizon Settings: start learning mode to have it set for you, or set it with the size slider.\n\n",
              sw, sh, ssc * 100.f, FullW(), FullH(), 100.f * float(g_w) / float(g_ow));
    else if (have)
        PerfF(f, "Suggested size\n  %ux%u per eye instead of %ux%u (%s), from the medians of the last 6 minutes of driving.\n"
                 "  GrayHorizon Settings: start learning mode to have it set for you, or set it with the size slider.\n\n",
              sw, sh, FullW(), FullH(),
              sw * sh < FullW() * FullH() ? (g_halfRate ? PerfTr("smaller: to reach full rate with frame generation and a little GPU in hand")
                                                        : PerfTr("smaller: to reach full rate with a little GPU in hand"))
                                          : PerfTr("larger: the GPU has room"));
    else
        fprintf(f, "%s", PerfTr("Suggested size\n  none: the size is about right for this machine, the GPU is not what limits, or there are not yet 5 minutes of driving to go on.\n\n"));
    if (g_fitNow.ok && g_fitA > 0.0) {
        double r = g_fitA * g_fitNow.r, o = g_fitB * g_fitNow.o, tt = r + o;
        char how[200];
        if (g_fitLearned) PerfS(how, sizeof how, "learned from the last %d drives", g_fitDrives);
        else PerfS(how, sizeof how, "%s", PerfTr("assumed until a drive at other settings: the upscaler's own time is the output part"));
        PerfF(f, "What the GPU time follows\n  %.2f ms per eye picture: rendered pixels %.0f%%, output size %.0f%% (%s).\n\n", g_fitNow.ms,
              100.0 * r / tt, 100.0 * o / tt, how);
    }
    PerfF(f, "How to read it\n"
             "  Smooth VR needs the pairs/s figure at the headset's rate. If it is below that and the GPU load is %.0f%% or\n"
             "  more, the GPU is the limit: lower the resolution in GrayHorizon Settings or a graphics setting in the game.\n"
             "  (The two eyes are drawn as alternating frames, so frames start to drop a little before it reads 100%%.) If\n"
             "  it is below that with the GPU under %.0f%%, it is mostly something else (CPU, the game itself, a\n"
             "  headset smoothing mode): a lower resolution will help little.\n", kGpuLimit, kGpuLimit);
    fclose(f);
}
void PerfWrite()
{
    AcquireSRWLockShared(&g_perfLock);
    PerfSum all = PerfSummarise(0), minute = PerfSummarise(12);
    ReleaseSRWLockShared(&g_perfLock);
    g_rateKind = RateCheck(all, g_rateText, sizeof g_rateText);   // (English: the log and the headset's readouts)
    unsigned sw = 0, sh = 0;
    float ssc = 0.f;
    bool have = PerfSuggest(&sw, &sh, &ssc);
    PerfSuggestSave(have, sw, sh, ssc);
    TuneTick();
    wchar_t path[MAX_PATH], en[MAX_PATH];
    PerfFile(path);
    wcscpy_s(en, path);
    if (wchar_t* dot = wcsrchr(en, L'.')) wcscpy_s(dot, MAX_PATH - size_t(dot - en), L"_en.txt");
    bool lang = strcmp(GhLangCode(), "en") != 0;
    g_perfTr = lang;
    PerfWriteFile(path, all, minute, have, sw, sh, ssc);
    g_perfTr = false;
    if (lang) PerfWriteFile(en, all, minute, have, sw, sh, ssc);   // the English copy, for support
    else DeleteFileW(en);                                          // (English already: no second file)
}

// every report (5 s), before its counters are cleared
void PerfNote(UINT64 pairs, UINT64 mono)
{
    ULONGLONG now = GetTickCount64();
    float secs = g_perfLastMs ? float(now - g_perfLastMs) / 1000.f : 0.f;
    g_perfLastMs = now;
    float avg = -1.f;
    unsigned mx = 0;
    if (!DxPerfGpuTake(&avg, &mx)) avg = -1.f;
    float temp = 0.f, tempMax = 0.f;
    DxPerfTempTake(&temp, &tempMax);
    float up = -1.f;
    if (!DxPerfUpscaleTake(&up)) up = -1.f;
    // VR driving only: a normal interval, stereo throughout (menus and the headset off the head are flat frames)
    if (secs < 3.f || secs > 8.f || pairs < 50 || mono * 8 > pairs * (g_halfPace ? 1 : 2)) return;
    if (g_perfMenu) return;   // (a 3D menu, not driving - XrSetPerfMenu)
    SYSTEMTIME t;
    GetLocalTime(&t);
    AcquireSRWLockExclusive(&g_perfLock);
    if (g_perf.size() < 100000) g_perf.push_back({float(pairs) / secs, avg, mx, unsigned(t.wHour * 3600 + t.wMinute * 60 + t.wSecond), up, g_ftCpuMs, temp, tempMax});
    size_t n = g_perf.size();
    ReleaseSRWLockExclusive(&g_perfLock);
    if (n % 6 == 0) PerfWrite();
}

void PerfText(const PerfSum& s, char* l1, size_t c1, char* l2, size_t c2)
{
    if (!s.n) {
        snprintf(l1, c1, "Performance: nothing measured yet");
        snprintf(l2, c2, "it appears once you drive in VR");
        return;
    }
    if (s.gpu)
        snprintf(l1, c1, "%.1f of %.1f pairs/s, %s rate %.0f%%  |  GPU %.0f%%, peak %u%%", PairsShown(s.median), TargetShown(s.target), g_halfRate ? (g_afrWarp ? "frame gen, full" : "half rate, full") : "full", s.fullPct, s.gpuMed, s.gpuPeak);
    else
        snprintf(l1, c1, "%.1f of %.1f pairs/s, %s rate %.0f%% of the time", PairsShown(s.median), TargetShown(s.target), g_halfRate ? (g_afrWarp ? "frame gen, full" : "half rate, full") : "full", s.fullPct);
    snprintf(l2, c2, "%s", s.verdict);
}

// the headset's copy, translated (ghlang.h); the log and the status window keep the English
void PerfTextShown(const PerfSum& s, char* l1, size_t c1, char* l2, size_t c2)
{
    if (!s.n) {
        GhFmt(l1, c1, "Performance: nothing measured yet");
        GhFmt(l2, c2, "it appears once you drive in VR");
        return;
    }
    if (s.gpu)
        GhFmt(l1, c1, "%.1f of %.1f pairs/s, %s rate %.0f%%  |  GPU %.0f%%, peak %u%%", PairsShown(s.median), TargetShown(s.target), g_halfRate ? (g_afrWarp ? GhTr("frame gen, full") : GhTr("half rate, full")) : GhTr("full"), s.fullPct, s.gpuMed, s.gpuPeak);
    else
        GhFmt(l1, c1, "%.1f of %.1f pairs/s, %s rate %.0f%% of the time", PairsShown(s.median), TargetShown(s.target), g_halfRate ? (g_afrWarp ? GhTr("frame gen, full") : GhTr("half rate, full")) : GhTr("full"), s.fullPct);
    GhFmt(l2, c2, "%s", GhTr(s.verdict));
}

volatile bool g_perfShow;   // the performance hotkey: summary kept in the headset

// the last 30 s, renewed with every report while the display is on
void PerfShow()
{
    AcquireSRWLockShared(&g_perfLock);
    PerfSum s = PerfSummarise(6);
    ReleaseSRWLockShared(&g_perfLock);
    char l1[100], l2[90];
    PerfTextShown(s, l1, sizeof(l1), l2, sizeof(l2));
    XrToastFor(7000, "%s\n%s", l1, l2);
}

bool XrPerfToast()
{
    g_perfShow = !g_perfShow;
    if (g_perfShow) {
        PerfShow();
    } else {
        XrToastFor(1500, "Performance display off");
    }
    AcquireSRWLockShared(&g_perfLock);
    PerfSum s = PerfSummarise(12);
    ReleaseSRWLockShared(&g_perfLock);
    char l1[100], l2[90];
    PerfText(s, l1, sizeof(l1), l2, sizeof(l2));
    Log("performance display %s (last minute, %zu windows): %s - %s", g_perfShow ? "ON" : "off", s.n, l1, l2);
    PerfWrite();
    return g_perfShow;
}

// the status window's line; false = nothing to suggest
bool XrPerfSuggestLine(char* out, size_t cap)
{
    unsigned w = 0, h = 0;
    float sc = 0.f;
    if (!PerfSuggest(&w, &h, &sc)) return false;
    if (sc > 0.f)
        snprintf(out, cap, "next: %ux%u per eye at %.0f%% render scale (now %ux%u at %.0f%%) - learning mode sets it", w, h,
                 sc * 100.f, FullW(), FullH(), 100.f * float(g_w) / float(g_ow));
    else
        snprintf(out, cap, "next: %ux%u per eye instead of %ux%u (%s) - learning mode sets it", w, h, FullW(), FullH(),
                 w * h < FullW() * FullH() ? (g_halfRate ? "for full rate with frame generation" : "for full rate") : "the GPU has room");
    return true;
}

float XrPerfTargetRate() { return TargetShown(PerfTarget()); }   // stereo pairs/s the headset asks for, as the readouts show them (0 = unknown)

void XrPerfStatusLine(char* out, size_t cap, char* verdict, size_t vcap)
{
    verdict[0] = 0;
    AcquireSRWLockShared(&g_perfLock);
    PerfSum s = PerfSummarise(12);
    ReleaseSRWLockShared(&g_perfLock);
    if (!s.n) {
        snprintf(out, cap, "-");
        return;
    }
    char l1[100], l2[90];
    PerfText(s, l1, sizeof(l1), l2, sizeof(l2));
    snprintf(out, cap, "%s", l1);
    snprintf(verdict, vcap, "%s", l2);
}

void XrReport()
{
    if (!g_xrEnabled) return;
    AcquireSRWLockShared(&g_lock);
    const XrVector3f& a = g_latestViews[0].pose.position;
    const XrVector3f& b = g_latestViews[1].pose.position;
    float ipd = sqrtf((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
    XrFovf l = g_latestViews[0].fov, r = g_latestViews[1].fov;
    XrQuaternionf q0 = g_latestViews[0].pose.orientation, q1 = g_latestViews[1].pose.orientation;
    ReleaseSRWLockShared(&g_lock);
    {   // where the runtime puts its second view, seen from its first: to the right is normal
        static int nSide;
        if (nSide < 3 && ipd > 0.001f) {
            nSide++;
            // the first view's "right" axis (its rotation applied to +x) and both views' yaw
            float rx = 1.f - 2.f * (q0.y * q0.y + q0.z * q0.z), ry = 2.f * (q0.x * q0.y + q0.w * q0.z), rz = 2.f * (q0.x * q0.z - q0.w * q0.y);
            float side = (b.x - a.x) * rx + (b.y - a.y) * ry + (b.z - a.z) * rz;
            float yaw0 = atan2f(2.f * (q0.w * q0.y + q0.x * q0.z), 1.f - 2.f * (q0.y * q0.y + q0.x * q0.x)) * 57.2958f;
            float yaw1 = atan2f(2.f * (q1.w * q1.y + q1.x * q1.z), 1.f - 2.f * (q1.y * q1.y + q1.x * q1.x)) * 57.2958f;
            Log("xr: runtime views: the second is %.1f mm to the %s of the first; yaw of the first %.2f, of the second %.2f deg "
                "(difference %.2f)", fabsf(side) * 1000.f, side >= 0.f ? "RIGHT" : "LEFT", yaw0, yaw1, yaw1 - yaw0);
        }
    }
    if (g_rewindSkips) Log("xr: %llu repeated rewind images skipped (5s)", g_rewindSkips);
    g_rewindSkips = 0;
    if (g_periodMax) {
        Log("xr: headset rate (5s): %.1f - %.1f Hz", 1e9 / double(g_periodMax), 1e9 / double(g_periodMin));
        LONG held = InterlockedExchange(&g_capHeld, 0);
        Log("xr: frame cap %s (frame_cap): %ld frame(s) held back to %.1f Hz, %.2f ms avg", g_frameCap ? "on" : "off", held,
            g_periodRef ? 1e9 / double(g_periodRef) : 0.0, held ? g_capMsSum / held : 0.0);
        g_capMsSum = 0;
        g_periodMin = g_periodMax = 0;
    }
    Log("xr: %llu stereo pairs, %llu mono frames, %llu desync drops (5s); render fov h=%.1f v=%.1f deg",
        g_pairs, g_monoFrames, g_desync, 2 * g_renderFov.angleRight * 57.2958f, 2 * g_renderFov.angleUp * 57.2958f);
    WarpReport(g_pairs, !g_afrWarp ? "warp off" : nullptr);
    if (g_opN)
        Log("xr: half rate, one head pose (5s): %u older pictures turned to the new frame's head direction, %.2f deg avg, %.2f max",
            g_opN, g_opSum / g_opN, g_opMax);
    g_opN = 0, g_opSum = g_opMax = 0;
    {
        void RsDiagReport();   // ghreshade.inc
        RsDiagReport();
    }
    Log("xr: runtime IPD %.1f mm; left eye fov L%.1f R%.1f U%.1f D%.1f, right eye L%.1f R%.1f U%.1f D%.1f",
        ipd * 1000, l.angleLeft * 57.2958f, l.angleRight * 57.2958f,
        l.angleUp * 57.2958f, l.angleDown * 57.2958f, r.angleLeft * 57.2958f, r.angleRight * 57.2958f,
        r.angleUp * 57.2958f, r.angleDown * 57.2958f);
    XrFrameTimingReport();
    Log("xr: frame queue at Present: avg %.2f min %u max %u", g_qDepthN ? double(g_qDepthSum) / g_qDepthN : 0.0,
        g_qDepthN ? g_qDepthMin : 0, g_qDepthMax);
    if (g_tagOff[0] + g_tagOff[1] + g_tagOff[2] + g_tagOff[3] + g_tagOff[4] + g_tagFar + g_tagNone)
        Log("eye tag (5s): render thread's frame - label's frame: -2 x%llu, -1 x%llu, 0 x%llu, +1 x%llu, +2 x%llu, further x%llu | "
            "no new tag x%llu, other eye x%llu, offset changed %llu times",
            g_tagOff[0], g_tagOff[1], g_tagOff[2], g_tagOff[3], g_tagOff[4], g_tagFar, g_tagNone, g_tagEyeDiff, g_tagChanges);
    memset(g_tagOff, 0, sizeof(g_tagOff));
    g_tagFar = g_tagNone = g_tagEyeDiff = g_tagChanges = 0;
    g_qDepthSum = g_qDepthN = 0;
    g_qDepthMin = ~0u;
    g_qDepthMax = 0;
    GhSmoothMotionCheck(g_pairs, g_desync);   // ghsmooth.inc
    PerfNote(g_pairs, g_monoFrames);
    if (g_perfShow) PerfShow();
    g_pairs = g_monoFrames = g_desync = 0;
}

void XrNoteRewind() { g_rewindMs = GetTickCount64(); }

// The probe helper's entry point: rundll32.exe "<this dll>",FhvrProbe (see XrProbeHeadset).
extern "C" __declspec(dllexport) void CALLBACK FhvrProbe(HWND, HINSTANCE, LPSTR, int)
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&FhvrProbe), &self);
    wchar_t ini[MAX_PATH], path[MAX_PATH], res[64] = L"fail: loader";
    GetModuleFileNameW(self, path, MAX_PATH);
    GH_DATA(self, L"gh6vr.ini", ini);
    wcscpy_s(wcsrchr(path, L'\\') + 1, 64, L"openxr_loader.dll");
    SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_MBUCCHIA_toolkit", L"1");
    SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_NOVENDOR_passthrough_forge", L"1");
    HMODULE m = LoadLibraryW(path);
    PFN_xrGetInstanceProcAddr gipa = m ? (PFN_xrGetInstanceProcAddr)GetProcAddress(m, "xrGetInstanceProcAddr") : nullptr;
    PFN_xrCreateInstance create = nullptr;
    XrInstance inst = XR_NULL_HANDLE;
    if (gipa && XR_SUCCEEDED(gipa(XR_NULL_HANDLE, "xrCreateInstance", (PFN_xrVoidFunction*)&create)) && create) {
        const char* exts[] = {XR_KHR_D3D12_ENABLE_EXTENSION_NAME};
        XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
        strcpy_s(ici.applicationInfo.applicationName, "GrayHorizonFH6");
        strcpy_s(ici.applicationInfo.engineName, "ForzaTech");
        ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
        ici.enabledExtensionCount = 1;
        ici.enabledExtensionNames = exts;
        XrResult r = create(&ici, &inst);
        if (XR_FAILED(r)) {
            swprintf_s(res, L"fail: no runtime (%d)", int(r));
            inst = XR_NULL_HANDLE;
        }
    }
    if (inst) {
        PFN_xrGetSystem getSystem = nullptr;
        PFN_xrEnumerateViewConfigurationViews enumViews = nullptr;
        PFN_xrDestroyInstance destroy = nullptr;
        gipa(inst, "xrGetSystem", (PFN_xrVoidFunction*)&getSystem);
        gipa(inst, "xrEnumerateViewConfigurationViews", (PFN_xrVoidFunction*)&enumViews);
        gipa(inst, "xrDestroyInstance", (PFN_xrVoidFunction*)&destroy);
        XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
        sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        XrSystemId sys = XR_NULL_SYSTEM_ID;
        XrResult r = getSystem ? getSystem(inst, &sgi, &sys) : XR_ERROR_FUNCTION_UNSUPPORTED;
        if (XR_FAILED(r)) swprintf_s(res, L"fail: no headset (%d)", int(r));
        else {
            XrViewConfigurationView v[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
            uint32_t n = 0;
            r = enumViews ? enumViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &n, v)
                          : XR_ERROR_FUNCTION_UNSUPPORTED;
            if (XR_SUCCEEDED(r) && n == 2) swprintf_s(res, L"%ux%u", v[0].recommendedImageRectWidth, v[0].recommendedImageRectHeight);
            else swprintf_s(res, L"fail: views (%d)", int(r));
        }
        if (destroy) destroy(inst);
    }
    WritePrivateProfileStringW(L"probe", L"result", res, ini);
}

// The flat screen's size in the headset (VR menu > Video > Flat screen size, 2026-10-25): -5 .. +5 steps of 10 %, 0 = the
// 3 m wide screen as before. gh?vr.ini flat_zoom, saved when it is changed.
volatile LONG g_flatZoom = LONG_MIN;   // not read yet
int XrFlatZoom()
{
    if (g_flatZoom == LONG_MIN) {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        int z = int(GetPrivateProfileIntW(L"settings", L"flat_zoom", 0, ini));
        InterlockedExchange(&g_flatZoom, (std::max)(-5, (std::min)(5, z)));
    }
    return int(g_flatZoom);
}
void XrFlatZoomStep(int dir)
{
    int z = (std::max)(-5, (std::min)(5, XrFlatZoom() + dir));
    if (z == XrFlatZoom()) return;
    InterlockedExchange(&g_flatZoom, z);
    wchar_t ini[MAX_PATH], v[16];
    XrSettingsPath(ini);
    swprintf_s(v, L"%d", z);
    WritePrivateProfileStringW(L"settings", L"flat_zoom", v, ini);
    Log("flat screen size %+d (%.0f%%)", z, 100.f * powf(1.1f, float(z)));
}
// The 3D menu screen's size (VR menu > Video > Menu size, GrayHorizon 2026-12-09: "a menu UI scale in addition to the flat view
// scale - FH6 could be a little smaller"): -5 .. +5 steps of 10 % on top of the flat screen size, its 0 at 59 % of it (the
// first version's -5, GrayHorizon's pick). gh6vr.ini menu_size (not that version's menu_zoom), default 0.
volatile LONG g_menuZoom = LONG_MIN;
int XrMenuZoom()
{
    if (g_menuZoom == LONG_MIN) {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        int z = int(GetPrivateProfileIntW(L"settings", L"menu_size", 0, ini));
        InterlockedExchange(&g_menuZoom, (std::max)(-5, (std::min)(5, z)));
    }
    return int(g_menuZoom);
}
void XrMenuZoomStep(int dir)
{
    int z = (std::max)(-5, (std::min)(5, XrMenuZoom() + dir));
    if (z == XrMenuZoom()) return;
    InterlockedExchange(&g_menuZoom, z);
    wchar_t ini[MAX_PATH], v[16];
    XrSettingsPath(ini);
    swprintf_s(v, L"%d", z);
    WritePrivateProfileStringW(L"settings", L"menu_size", v, ini);
    Log("menu screen size %+d (%.0f%% of the flat screen)", z, 100.f * powf(1.1f, float(z - 5)));
}

void XrRenderTag(unsigned frameNo, int eye)
{
    if (eye < 0) return;
    g_rtTid = GetCurrentThreadId();
    InterlockedExchange64(&g_rtTag, LONG64(frameNo) << 1 | (eye & 1));
}

