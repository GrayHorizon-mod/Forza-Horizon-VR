// Shared between camhook.cpp (game thread) and xrhook.cpp (render thread).
#pragma once
#include <windows.h>

#include "ghversion.h"
#include "ghdata.h"
// a file in the mod's data folder (next to the DLL; Documents\GrayHorizon\FH5 for Game Pass - see ghdata.h)
#define GH_DATA(self, file, out) GhDataPath(self, L"FH5", L"gh5vr", file, out)
#define FH4VR_VERSION GH_VERSION

// Headset notification: one line of text, head-locked below the centre of view (hotkeys,
// VR start). gh4vr.ini osd=0 turns them off.
void XrToast(const char* fmt, ...);
void XrToastFor(unsigned ms, const char* fmt, ...);
bool XrSmoothOn();   // the NVIDIA Smooth Motion warning is up (ghsmooth.inc)
// The in-headset menu (ghmenu.inc builds it): "" hides it. Lines: the title, then one per row ('>' first =
// the selected row, ' ' otherwise; a '\t' puts the rest at the right as the row's value), then '~' first = a hint.
void XrMenuSet(const char* text);
extern volatile bool g_osd;
// gh4vr.ini safe_mode=1: upscaling, foveated rendering, anti-aliasing, per-eye rendering and
// every OpenXR API layer off for this run, without touching those settings (for bug reports).
extern volatile bool g_safeMode;
// half_rate=1: each headset refresh updates one eye and shows the other eye's last image again,
// so the game only needs the headset's refresh rate in fps (slower PCs).
extern volatile bool g_halfRate;
bool XrHalfRateFor(const wchar_t* ini, const wchar_t* id);   // half_rate: 0 / 1 as set, or auto (no line): learning mode's choice
extern bool g_halfRateAuto;
bool XrFullRateOutOfReach();   // the last learning found full rate out of reach for this headset
extern volatile bool g_dxCineFull;   // camhook: the cinematic camera in 3D - the upscaler takes the finished frame (dxhook)
extern volatile bool g_halfPace;   // the rate in use now (full while drone / a 3D menu asks for it; xrhook)
// afr_warp=1 (default): the left eye's picture is moved to the right eye's moment before a pair is shown (the
// eyes are drawn a game frame apart; without it, scenery passing the car shows a false depth). Hotkey.
extern volatile bool g_afrWarp;

// What one game frame is rendered for. eye: 0 left, 1 right, -1 mono (flat quad).
// Pose is OpenXR LOCAL space (right-handed, -z forward); tan* are the half-angle
// tangents of the symmetric frustum the game renders with.
constexpr int kTagCars = 96;     // every listed car, for its name tag alone (afr_warp layers; spike 2026-11-15)
constexpr int kOtherCars = 16;   // other cars with their own motion vectors (the nearest ones)

struct EyeRender {
    int eye;
    float px, py, pz;                // pose the game camera uses (recentered)
    float qx, qy, qz, qw;
    float tanL, tanR, tanU, tanD;
    float rpx, rpy, rpz;             // raw tracked pose, submitted to the compositor
    float rqx, rqy, rqz, rqw;
    float oqx, oqy, oqz, oqw;        // the runtime's own orientation of this eye's view (before any canting)
    float wqx, wqy, wqz, wqw;        // the OTHER eye's own orientation at the same moment (half rate: one head pose per headset frame)
    float rtL, rtR, rtU, rtD;        // the runtime's own FOV for this eye, tangents
    float cant;                      // canted mode: the image axis' yaw from the eye's forward, radians, + = right
    bool canted;                     // canted mode is in use for this eye - also with a cant of 0 (a headset whose
                                     // eyes look straight ahead: Quest; FH5 markers stood ~8 deg low, 2026-10-29)
    float hudA, hudB;                // UI NDC x -> a*x + b for this eye (per-eye mode; 1, 0 otherwise)
    float hudDepthB;                 // extra UI NDC shift putting the HUD at hud_depth metres (0 = infinity)
    float cullAspect;                // camera aspect to hand the game with cullTan (0 = the game's own)
    float cullTan;                   // tan of the vertical half-FOV the cull camera needs so its
                                     // frustum (at the settings aspect) covers both eyes
    // Camera the game actually rendered this frame with (temporal AA): world->eye rotation
    // (row vectors, eye = (world - camPos) * camRot), eye position in world, near plane of the
    // reverse-depth infinite projection, sub-pixel jitter in NDC. Filled in by camhook after
    // the frame is queued; camValid bit 1 = rotation, 2 = position.
    unsigned frameNo;
    int camValid;
    float camRot[9];
    double camPos[3];
    float camNear;
    float jitNdc[2];
    // the camera before the head pose (camValid bit 8): the game's own or the stabilized one, same
    // conventions as camRot / camPos (afr_warp carries the eye from one frame's base to the next)
    float baseRot[9];
    double basePos[3];
    // player car body this frame (camValid bit 4): rows = car right/up/forward in world, origin
    float carRot[9];
    double carPos[3];
    // other cars near the camera this frame: id = the game's object, then as the player car
    int nCars;
    unsigned long long ocId[kOtherCars];
    float ocRot[kOtherCars][9];
    double ocPos[kOtherCars][3];
    // every listed car (within 400 m), for the warp's name tags: the game's object, origin, up axis
    int nTag;
    unsigned long long tcId[kTagCars];
    float tcPos[kTagCars][3];
    float tcUp[kTagCars][3];
};

// camhook -> the frame just queued by XrBeginGameFrame (game thread)
void XrSetFrameRotation(const float* rot9, float nearZ);
void XrSetFramePosition(const double* pos3);
void XrSetFrameBase(const float* rot9, const double* pos3);   // the camera before the head pose
void XrSetFrameJitter(float jx, float jy);
void XrSetFrameCar(const float* x16);   // car world matrix (rows right/up/forward, pos)
void XrSetFrameTagCars(int n, const unsigned long long* id, const float (*posUp)[6]);   // every listed car: origin, up axis
void XrSetFrameCars(int n, const unsigned long long* id, const float (*x16)[16]);   // other cars, same layout
void XrRenderSize(unsigned* w, unsigned* h);
// camhook, render thread (eye tag test, 2026-10-29): our frustum command just ran for this frame - it travels with
// the frame through the game's own render queue, so it names the frame being drawn
void XrRenderTag(unsigned frameNo, int eye);

// Upscaling (dxhook.cpp): the game renders smaller than the headset images; DLSS (or a plain
// bilinear fallback) rebuilds full size at present time, the HUD laid over separately.
void DxSetHudLayer(bool on, int alphaMode);      // camhook, at launch: hud_layer / hud_layer_alpha
struct ID3D12Device;
void DxHudLayerCreate(ID3D12Device* dev, unsigned w, unsigned h, unsigned lw, unsigned lh, int fmt);   // xrhook: no upscaling - layer at the game size
int DxHudLayerAlpha();                           // hud_layer_alpha
bool DxHudLayerLive();                           // dxhook: hud_layer is on and its texture exists
bool UiRedirectWanted();                         // camhook: the frame being built is a 3D frame (not a menu)
void DxSetUpscale(int mode, unsigned outW, unsigned outH, float scale);   // camhook, at launch
bool DxUpscaleOutput(unsigned* w, unsigned* h);                          // xrhook: headset image size
bool DxRequestRenderSize(unsigned w, unsigned h);                       // live render size: the game's own mode change (2026-12-04)
bool DxGameSize(unsigned* w, unsigned* h);
void DxSetHeadsetSize(unsigned ow, unsigned oh);                        // live headset image size: asked before the render size request
struct ID3D12Resource;
void DxRetire(ID3D12Resource* r);                                       // dxhook: released 30 presents later (live resize)
bool XrHsHalfScaleGet(const wchar_t* ini, float* sc);                     // this headset's upscale_scale_half at half rate (true: it has one)
bool XrEyeImageSize(unsigned* w, unsigned* h);                           // the headset images as made
void XrFullNow(UINT* w, UINT* h);                                        // the untrimmed headset image size now
void XrSetHeadsetResolution(const wchar_t* ini, const wchar_t* headset, int w, int h);
bool XrToastShowing();
void XrSetTrimLive(float top, float bottom, float inner, float outer, UINT fullW, UINT fullH);   // live trim (menu)
void XrTrimFreshEnd();
int DxUpscaleMode();                                                     // 0 none, 1 DLSS, 2 FSR (as running)
void DxRequestUpscaler(int mode, int preset, float jitSign, float mvSign);   // camhook menu: 1 DLSS / 2 FSR (-1 keep), preset (-100 keep)
bool DxUpscalerPending();
void XrPerfRestart(const char* why);   // the size / rate changed live: the measurements start over (20 s warm-up)
bool XrLearnDonePending();   // learning mode ended: its summary page waits for the next pause (2026-12-06)
void XrLearnDoneClear();
bool XrLearnRecHalf();       // the summary recommends half rate + frame generation
int XrRateSharp(bool half);  // a rate's result as a share of the headset's full detail (%), -1 none
bool XrTuneDrive(const wchar_t* ini, int* w, int* h, float* scale);   // learning mode's planned drive (untrimmed size, scale or 0)
bool XrTuneStatus(int* step, int* maxd, bool* half);                  // learning mode running for this headset
bool XrTuneStartLive();                                               // learning mode from the menu (no restarts)
void XrTuneStop();
bool XrRateResult(bool half, int* w, int* h, float* scale);           // the size (and render scale, 0 = none) saved for a rate
void TrimPreviewRecord(int e, UINT idx);   // xrhook: the trim preview's edges into eye e's image idx (its frame list)
void XrSetTrimPreview(bool on, const float* t);   // camhook Trim page: black edges for these trims (top, bottom, nose, outer), no resize
bool XrSetupStartNow();   // a setup start (this headset's sizes not known at launch)
bool XrSetupStartEnd();   // camhook: VR measured it - the setup start is over (true once)
bool XrResizeSettled();   // the last live size change's old headset images are gone: the next may start
bool XrTakeHeadsetSwitch();   // camhook: the headset in VR turned out another one - apply its own settings (once)
void XrRequestFullPace(bool on);   // drone / 3D menu: full rate at the half-rate size while on (no resize, no toast)
void XrRequestHalfRate(bool on);   // camhook menu: half rate on / off, applied by xrhook between headset frames
void DxSetUpscaleScale(float scale);   // camhook: live render scale (status line, DLSS quality hint)
void DxApplyUpscaler(unsigned eyeW, unsigned eyeH);   // xrhook, once its lists have finished
int DxVramMB();                                                         // this process's video memory in use, MB                              // the game's swap chain size
bool DlssActive();
const char* DlssStatusText();
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
// xrhook, per eye frame: bb in COPY_SOURCE (game size), img in COPY_DEST (output size).
void DxUpscaleRecord(ID3D12GraphicsCommandList* l, ID3D12Resource* bb, ID3D12Resource* img, const EyeRender& e);
struct tagRECT;
ID3D12Resource* DxWarpDepth(int* state);   // afr_warp: the depth the last upscaled eye frame used, and its state (null: none)
void DxWarpDepthNoUpscale();               // afr_warp, eye frame not upscaled: that frame's depth snapshot for DxWarpDepth
void DxOcBox(unsigned long long id, float B[3][4], float E[3][4]);
void DxOwnBox(float B[3][4], float E[3][4]);   // chase view: the player vehicle's box (road plane, big vehicle) into its matrices
void DxSetChase(bool on, bool newCar, float margin, bool apron);   // camhook: chase view on / a new player vehicle / floor above the road / shadow apron
bool DxChaseApron();   // afr_warp: move the road round the player's vehicle with it (chase view, road plane known)
float DxChaseApronScale();             // that, as the apron's size (0 = no apron)
void DxSetChaseApronScale(float s);
int DxOutsideCam();                   // the warp: 2 = bumper (no car box)
void DxSetOutsideCam(int kind);       // camhook: 1 hood, 2 bumper (no car box), 3 forzavista (plain), 0 none - the game's exposure as the chase view
void DxOwnCarIntoA(const float (*ownB)[4], float A[3][4]);   // other-car passes: the player car's matrix in A   // other car's measured box into its matrices
void DxSetWarpDepth(bool on);              // afr_warp on: snapshot the scene depth even without TAA or an upscaler
void DxSetWarpLayers(bool on);             // afr_warp at half rate: DxUpscaleRecord also keeps the picture before tags and HUD
// the last DxUpscaleRecord's world-only picture (headset size, state COPY_SOURCE) or null; *tag: the tag layer it was
// finished with (game size, state RENDER_TARGET); *hud: the flat HUD layer went over it too
ID3D12Resource* DxWarpWorld(ID3D12Resource** tag, bool* hud);
ID3D12Resource* DxTagLayerNow();           // this frame's tag layer (the eye just rendered; state RENDER_TARGET) or null
void DxSetToolkit(bool on);                // OpenXR Toolkit allowed: copied RTVs made again with CreateRenderTargetView
void DxHoldLists(bool on);
void XrToolkitRestartWarn(UINT ow, UINT oh);   // a size change that will restart VR (OpenXR Toolkit): the headset says so, 3.5 s
LONG DxViewCount();                      // render-target / depth views the game made so far (not our RTV resync)                 // OpenXR Toolkit allowed: pause the game's command lists while the session is made
void DxHudLayerErase(ID3D12GraphicsCommandList* l, const struct tagRECT* rects, unsigned n);   // wipe parts of the HUD layer (state RENDER_TARGET)
void XrSetHidePanels(bool on);                   // gh5vr.ini hud_hide_panels
ID3D12Resource* DxHudLayer(unsigned* w, unsigned* h);   // the HUD layer if this frame's UI went into it (state RENDER_TARGET), else null

void XrRequestRecenter();           // Ctrl+Space
void XrAdjustSeat(float dFwd, float dUp);   // Ctrl+arrows / Ctrl+PgUp/PgDn, metres
// Current car, identified by where the game puts the cockpit eye relative to the car body
// (metres, car space). Per-car seat offsets live in gh4vr.ini [seats].
// car id: the car's media name ("aud_rs4_06"; null / "" = not found), else where the eye sits in the car
void XrSetCar(const float* eyeInCar, const char* model);


extern volatile bool g_xrEnabled;
// Foveated rendering (dxhook.cpp): 0 off, 1 quality, 2 balanced, 3 performance.
extern volatile int g_foveated;
const char* VrsStatusText();
bool VrsSupported();
extern volatile bool g_autoXrDone;   // auto-start happened, or F8 was used (player's choice sticks)
extern volatile bool g_perEye;
extern volatile int g_cantMode;
extern volatile bool g_canted;           // per-eye as a turned symmetric frustum (ini canted)
extern volatile int g_hudMode;      // F7, per-eye HUD shift mode (camhook)
extern volatile float g_hudShift;   // per-eye HUD shift scale (gh4vr.ini hud_shift)
extern volatile float g_hudDepth;   // metres; 0 = HUD at infinity (gh4vr.ini hud_depth)
int XrCyclePanels();
int XrFlatZoom();                 // the flat screen's size in the headset, -5 .. +5 (0 = as before)
void XrFlatZoomStep(int dir);     // the menu: one step bigger (+1) / smaller (-1), saved in the ini
int CamFrozenMenu3D();           // camhook: a 3D menu while the game camera stands still: 1 / 0 / -1 not yet known (xrhook SubmitMono)
int XrMenuZoom();                 // the 3D menu screen's size on top of it, -5 .. +5 (0 = 59 %)
void XrMenuZoomStep(int dir);     // the menu: one step bigger / smaller, saved in the ini (menu_size)
bool XrCarExpoKnown();            // the car has a name (per-car exposure can be kept for it)
bool XrCarName(char* out, size_t n);   // its name, UTF-8, for the menu (2026-12-11)
bool XrResetCarHud();             // menu > System > Reset: this car's own HUD layout removed (false: no named car)
int XrResetSeat();                // ... this car's own seat removed (1), or the default seat back to built-in (2)
void XrResetExposure();           // ... exposure back to 0
int XrCarExpo();                 // this car's exposure, quarter stops, + brighter (menu "Car exposure")
void XrCarExpoStep(int dir);     // the menu: a quarter stop brighter (+1) / darker (-1), saved for this car
int XrGlobalExpo();              // Exposure (global), quarter stops, + brighter (Video menu; [settings] exposure_global)
void XrGlobalExpoStep(int dir);  // the menu: a quarter stop brighter (+1) / darker (-1), saved
int XrExpoTotal();               // what the exposure pass applies: global + this car, -12 .. +12
bool XrSpeedoShown();   // the speedometer element is on screen
bool XrHudHidden();                     // Hide HUD (menu row, hotkey hide_hud)
void XrHudHideToggle();
void XrPhotoOpen();                // the 3D photo viewer (ghphoto.inc): the newest photo, in place of the game
int XrPhotoInput(LONG up, LONG down, LONG left, LONG right, LONG enter, LONG back);   // the menu's controls: 0 nothing, 1 moved, 2 closed
bool XrPhotoBrowsing();            // the browser is up (the menu shows its panel), not a photo
void XrPhotoClose();
bool XrPhotoActive();
bool XrPlainViews();    // plain views this session (SteamVR, fovMutable 0, or plain_views=1): the eye timing warp does not run
bool XrHeadsetFocused();   // the headset session has the input focus: in VR with this game (2026-12-17)
void XrSetPerfMenu(bool on);   // a 3D menu, drone or Forzavista - not driving: no perf windows meanwhile (2026-12-17)
void XrSetMenuQuad(bool on, float scale);   // a 3D menu: the HUD layer as its own screen (flat-screen place, scale x its size)
bool XrFrozenMenuNow();                    // the last 3D picture kept under a 3D menu, camera stopped (camhook: the menu to the HUD layer)
bool XrHudQuadOn();                         // ... on now (the HUD layer is not laid over the eye pictures)
void XrSetSceneNoBacking(bool on);   // the cinematic view: the HUD elements without their dark backgrounds
void XrSetScenePanelsOff(bool off);   // a menu / announcement in 3D: the HUD elements (map, speedo...) off meanwhile
void XrSetPanelMode(int m);   // HUD panels: 0 both, 1 map, 2 speedo, 3 off (saved as hud_panels)
// Panel calibration (Ctrl+Shift+F8): capture rect in game pixels, placement in metres.
void XrPanelNudge(int panel, float dx, float dy, float dw, float dh, float dpx, float dpy, float dpz, float dsize);
void XrPanelShowAll();
void DxUpscaleDiag();                                // log the upscaler's inputs of the next eye frame
bool DxUpscaleDumpRes(struct ID3D12Resource** pre, struct ID3D12Resource** out);   // its input / output (capture)
void XrRequestScreenshot();   // screenshot hotkey: the right eye with the HUD elements, as a JPEG in Pictures\GrayHorizon
void XrRequestHudDump();   // capture hotkey: the next HUD layer goes to gh5vr_hud_<n>.raw
const char* XrPanelName(int panel);
bool XrPanelEnabled(int panel);
int XrPanelNext(int panel);
bool XrPanelToggle(int panel);   // enabled on / off, returns the new state
void XrPanelDim(int panel, float d);   // background brightness behind a panel, 0 (black) .. 1 (untouched)
void XrSavePanels();
void XrCalibSelect(int panel);   // the element being calibrated, -1 = none (its frame is outlined)
// settings per headset ([headset_<id>] in the ini, else [settings])
void XrCfgHeadset(const wchar_t* headset);
const wchar_t* XrCfgHs();   // the headset whose [headset_<id>] settings are in use
void XrHsString(const wchar_t* ini, const wchar_t* key, const wchar_t* def, wchar_t* out, unsigned n);
void XrHsHalfScale(const wchar_t* ini, float* sc);   // half rate: this headset's upscale_scale_half, if it has one
void XrHsWrite(const wchar_t* ini, const wchar_t* key, const wchar_t* value);
void XrHsLog(const wchar_t* ini);
bool XrPanelLook(int panel, float* alpha, float* dim);   // true: an always-on element (opacity / background can be set)
void XrPanelAlpha(int panel, float d);   // the element's own opacity, 0.1 .. 1
void XrSaveHudDefault();               // the layout on screen becomes the default for cars without their own
const char* XrHudSavedFor();           // where the last calibration went ("for this car (aud_rs4_06)" / "as the default")
const char* XrHudSavedForShown();      // the same, translated (the toast)
float XrScreenAspect();
void XrSettingsPath(wchar_t* path);
HMODULE GhReShadeModule();                  // camhook: ReShade in VR ([settings] reshade=1), nullptr = off
bool RsUiGet(void** tex, unsigned* w, unsigned* h, unsigned* fmt, long* ver, float* right, unsigned maxAgeMs);   // camhook (ghreshade.inc): ReShade's menu picture for the headset
void GhReShadeLoad(const wchar_t* ini);
void XrGpuFirstRun(const wchar_t* ini);            // a new graphics card: rescale the size tables
float XrGpuSide(const wchar_t* ini, int w, int h);   // the card's share of a w x h full size, per side (1 = all of it; pixel budget)
void XrGpuScale(const wchar_t* ini, int* w, int* h);   // an auto-detected size, brought to the card
// Performance summary (xrhook): the last minute as a headset notification, the session in <mod>_stats.txt
bool XrPerfToast();   // toggles the live display; true = now on
extern volatile bool g_perfShow;   // the live display is on (the menu shows it)
void XrPerfStatusLine(char* out, size_t cap, char* verdict, size_t vcap);   // the verdict: a line of its own
float XrPerfTargetRate();                          // stereo pairs/s the headset asks for (0 = unknown)
int DxGpuNow();                                    // latest GPU load, percent (-1 = no reading)
bool XrPerfSuggestLine(char* out, size_t cap);   // a size per eye to try (false = none)
bool DxPerfUpscaleTake(float* ms);   // dxhook: the upscale stage's GPU ms per eye picture since the last call
bool DxPerfGpuTake(float* avg, unsigned* mx);   // dxhook: GPU load since the last call (false = no reading)
bool DxPerfTempTake(float* avg, float* mx);     // dxhook: GPU temperature (C) since the last call (false = no reading)
// Snapshot for the status window.
struct XrStatusInfo {
    bool enabled, running, failed, noHmd, haveViews;
    char runtime[64];
    char why[200];                       // failed: the reason in plain words (empty = see the log)
    unsigned long long pairs, mono;      // cumulative
    float ipdMm;
    float fov[2][4];                     // per eye L R U D, degrees (magnitudes)
    unsigned w, h;                       // game swapchain = FH4 render resolution
    int panelMode;                       // 0 both, 1 map, 2 speedo, 3 off
    float seatFwd, seatUp;               // metres
    wchar_t car[48];                     // car id, empty if unknown
    bool carSeat;                        // the seat offset is this car's own
};
void XrGetStatus(XrStatusInfo* out);
// ghcrash.inc - the stack guard (1.0.6). Every hook that can run on a game thread is a thin wrapper:
//     static GhStackSlot slot = {"name", kGhStackNeed};
//     if (GhStackLow(slot)) return o_X(...);   // the game as if the mod were not there
//     return HookBody_X(...);                  // the hook's own work, __declspec(noinline)
// Some game threads run on small stacks the game manages itself (FH4 on some PCs: about 7 KB left), and the driver
// under our hooks ran out of it: guard-page violations in nvwgf2umx.dll / D3D12Core.dll (GitHub issue #3, Discord
// 2026-10-20). Nothing is logged on the game's thread; the crash logger's thread reports what the slots saw.
struct GhStackSlot {
    const char* name;
    size_t need;               // bytes of stack the hook's work plus the driver under it may use
    int always;                // log its first call even when it is on the thread's own stack
    size_t minRoom;            // least room seen
    LONG foreignAtMin;         // that least room was on a stack the game manages itself
    volatile LONG low;         // calls passed straight on
    volatile LONG listed;      // in the writer's list
    GhStackSlot* next;
    size_t minLogged;          // the rest: the writer thread's own
    LONG lowLogged;
    int lines, lowLines;
    bool seen;
};
constexpr size_t kGhStackNeed = 16 * 1024;
constexpr size_t kGhStackNeedSmall = 4 * 1024;   // bookkeeping that must not be skipped lightly (descriptor tracking, list Reset)
bool GhStackLow(GhStackSlot& s);   // true: less than s.need left - call the original and nothing else
// Headset fingerprint = the left eye's FOV in whole degrees, "L57_R46_U52_D52". gh4vr.ini
// [resolutions] maps fingerprints to render resolutions for resolution=auto.
bool HeadsetMatch(const wchar_t* a, const wchar_t* b);     // each angle within 1.5 deg
bool LookupResolution(const wchar_t* ini, const wchar_t* headset, int* w, int* h);
bool XrFullSize(const wchar_t* ini, const wchar_t* id, int mode, int* w, int* h);   // [full_sizes]: 0 canted, 1 off-center, 2 both eyes
bool XrAutoFull(const wchar_t* ini, const wchar_t* id, int* w, int* h, const char** how, float* scale = nullptr);   // auto: the measured size, else that for the card
void XrFixShape(const wchar_t* ini, int* w, int* h);   // resolution=WxH by hand: the per-eye mode's shape, the height kept
void XrStartPlan(const wchar_t* ini, const wchar_t* id);   // resolution=auto: the headset's own size, a setup start, or learning mode
void XrSetupNagStart();                     // the setup start's "restart the game" message in the headset...
void XrSetupNagScene(const char* scene);    // ...again each time the driving scene comes back
void XrSetupNagTick();                      // (shown afresh every 5 s while it is due)
int XrTrimHeight(const wchar_t* ini, int h);   // trim_top / trim_bottom: the picture height that is left (loads them)
void XrTrim(float* top, float* bottom);        // the shares in use (0..1)
int XrTrimWidth(const wchar_t* ini, int w);     // trim_inner / trim_outer: the picture width that is left (loads them)
void XrTrimSides(float* inner, float* outer);  // the shares in use (0..1; inner = nose side)
bool XrProbeHeadset(unsigned* w, unsigned* h);   // at launch, through a helper process
bool XrHeadsetByShape(const wchar_t* ini, unsigned w, unsigned h, wchar_t* id, size_t idLen);
bool XrAutoSizeFor(const wchar_t* ini, const wchar_t* id, unsigned recH, int* w, int* h);
extern wchar_t g_launchHeadset[64];      // fingerprint the resolution was chosen for at launch
extern wchar_t g_headsetNow[64];         // fingerprint seen in this VR session
extern wchar_t g_headsetRestart[64];     // non-empty: "WxH" the current headset wants (restart FH4)  // gh4vr.ini next to the DLL ([settings] resolution / scale / mirror)              // game swapchain width / height (0 before XR init)                // Alt+F20: both / map / speedo / off, returns the new mode     // F11: each eye renders its own off-center frustum
void XrNoteRewind();
void XrSetAutoStart(bool on);                    // auto_start=0: VR only on the F8 hotkey
void XrSetEarlyStart(unsigned w, unsigned h);   // start_early=1: XR starts once the game's swapchain is w x h (0 = any)
extern volatile float g_overscan;   // extra tan(FOV) rendered around the edges, F11
bool XrStereoReady();
extern volatile float g_fixedAspect;   // FH5: render aspect the game is locked to (0 = settable)
EyeRender XrBeginGameFrame(bool stereo);
bool XrPeekRenderFrame(EyeRender* out);   // oldest queued frame = the one being rendered now
void XrSetModule(HMODULE self);
void XrReport();
// GitHub #27 (2026-11-26): device removed with DXGI_ERROR_INVALID_CALL on the first stereo pair, nothing on the GPU.
// dxhook.cpp: Close() checked (a list closed with errors is not sent - executing it removes the device), the device
// checked after each submit for a while after the 3D view starts, and the first 3D frame's images described once.
struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
bool GhCloseList(ID3D12GraphicsCommandList* l, const char* what);   // false: closed with errors, do not execute it
void GhDevCheck(const char* where, int n = -1, bool always = false);   // after a submit: logs once where it was first seen removed
void GhDevCheckArm();                                // the 3D view (eye frames) starts: check the next 600 presents
void GhDevCheckPresent();                            // each Present: counts the armed window down
void GhDescOnce(const char* what, ID3D12Resource* r, bool always = false);   // while armed (or always): size / format, once per name
extern volatile bool g_dxCineFull;   // camhook: the cinematic camera in 3D - its letterbox opened (dxhook CineBand)
