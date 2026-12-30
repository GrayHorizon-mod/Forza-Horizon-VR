// ghmenu.inc - the in-headset menu. Shared by the mods (a copy in each mod folder, like ghjoy.inc); camhook includes it
// after HotFire / HotStep, and its Hotkeys thread calls MenuTick() every pass. Source of truth: FHVRSettings\ghmenu.inc
// (2026-12-11: the sidebar menu, from FH6; GH_MENU_MENU_SIZE where the mod has XrMenuZoom - FH5 / FH6).
//
// The menu hotkey opens and closes it; menu_up / down / left / right / enter / back drive it. Those controls only do
// anything while it is open, and only then the game does not get them (ghjoy.inc hides the buttons, the keyboard hook
// the keys); the menu button itself never reaches the game. Everything it does goes through HotFire, the same as a key.
//
// Pages: the main one (recenter, seat, HUD, screenshot, video, car exposure), Video (resolution, displays, camera, picture, flat
// view) and its Resolution page, Adjust HUD, which
// runs the calibration mode the calibration hotkey starts, with the controls in place of its keys, and its Capture area.

#ifndef GH_MENU_GAME
#define GH_MENU_GAME "FH"   // camhook: "FH6" ... - the main page's title is "GrayHorizon FH6-1.0.8"
#endif
// GH_MENU_CAR_EXPO (camhook): the Cockpit page's "Exposure (saved per car)" row (xrhook XrCarExpo*)
// GH_MENU_GLOBAL_EXPO (camhook): the View page's "Exposure (global)" row (xrhook XrGlobalExpo*)
// GH_MENU_RES (camhook, FH4 since 2026-12-04): Video > Resolution, a preset and the render scale, applied live
// (camhook ResMenu*: the size changes at the next pause)
#ifndef GH_MENU_TAA_ON
#define GH_MENU_TAA_ON() g_taaWanted   // the temporal AA is on (FH4: TaaEnabled())
#endif

enum MenuPage { MP_MAIN, MP_VIDEO, MP_HUD, MP_CAPTURE, MP_RES, MP_TRIM, MP_LEARN, MP_WELCOME, MP_W_TRIM, MP_W_UP, MP_W_LEARN, MP_W_DONE, MP_HUDC, MP_SYS, MP_PIC, MP_W_FOV, MP_COUNT };
// (2026-12-11, GrayHorizon's sidebar mockup) the menu's five categories down its left: MP_MAIN is Cockpit, MP_HUD HUD (the
// Adjust HUD rows themselves: opening it starts calibration), MP_PIC View, MP_VIDEO Graphics (with the Resolution page's
// rows), MP_SYS System. MP_HUDC is no longer used. The other pages open inside their category; MP_RES is no
// longer used. The welcome pages and learning mode's summary keep the single panel of words.
struct MenuRow { const char* label; int id; };
enum MenuId {
    MI_RECENTER, MI_SEAT_FB, MI_SEAT_UD, MI_SPEEDO, MI_HIDE_HUD, MI_HUD, MI_SHOT, MI_VIDEO, MI_FLAT,
    MI_FPS, MI_PERF, MI_STABLE, MI_TAA, MI_SHARP, MI_FOV, MI_WARP, MI_BACK, MI_HALF,
    MI_TRIM, MI_TRIM_T, MI_TRIM_B, MI_TRIM_IN, MI_TRIM_OUT, MI_LEARN, MI_LEARN_AUTOHALF, MI_LEARN_GO, MI_LEARN_FULL, MI_LEARN_HALF,
    MI_ELEMENT, MI_ONOFF, MI_MOVE, MI_DEPTH, MI_SIZE, MI_ALPHA, MI_DIM, MI_CAPTURE, MI_HUD_DEFAULT,
    MI_CAP_MOVE, MI_CAP_SIZE, MI_CAP_STEP, MI_CAP_BACK, MI_FLAT_SIZE, MI_CAR_EXPO, MI_MENU_SIZE,
    MI_RES, MI_RES_PRESET, MI_RES_SCALE, MI_RES_APPLY, MI_RES_HS, MI_RES_UP, MI_RES_DLSSP, MI_EXPO_GLOBAL,
    MI_W_START, MI_W_SKIP, MI_W_NEXT, MI_W_LEARN, MI_W_LATER, MI_WELCOME,
    MI_U_SETUP, MI_U_KEEP, MI_U_RESTORE,   // the update page (2026-12-13): set up again / keep; System: the settings back
    MI_DONE_FULL, MI_DONE_HALF, MI_DONE_OK,
    MI_RESET_SEAT, MI_RESET_EXPO, MI_RESET_HUD,   // System > Reset (2026-12-11): Enter, then Enter again to do it
    MI_PHOTOS,   // View > 3D photos (GH_MENU_PHOTOS, 2026-12-11)
};
#ifndef GH_MENU_APPLY_LABEL
#define GH_MENU_APPLY_LABEL "Apply (game will pause)"   // (FH6: "Apply" - it resizes at once)
#endif
// no Close row: Back closes it
// Cockpit
// (2026-12-13, GrayHorizon: this car's exposure and the screenshot here, the ones used while driving; View keeps the global value)
const MenuRow kMenuMain[] = {{"Recenter", MI_RECENTER}, {"Seat forward / back", MI_SEAT_FB}, {"Seat up / down", MI_SEAT_UD},
                             {"Speedometer", MI_SPEEDO}, {"Hide HUD", MI_HIDE_HUD},   // (GrayHorizon 2026-12-13: right after the seat)
#ifdef GH_MENU_CAR_EXPO
                             {"Exposure (saved per car)", MI_CAR_EXPO},
#endif
                             {"Take a 3D screenshot", MI_SHOT}};
// View
const MenuRow kMenuPic[] = {
#ifdef GH_MENU_PHOTOS
                            {"View 3D screenshots", MI_PHOTOS},   // the 3D photo viewer (xrhook ghphoto.inc): the menu gives it the arrows
#endif
                            {"Stable camera", MI_STABLE}, {"Flat view", MI_FLAT}, {"Flat screen size", MI_FLAT_SIZE},
#ifdef GH_MENU_MENU_SIZE
                            {"Menu size", MI_MENU_SIZE},   // (the game's menus on their own screen)
#endif
#ifdef GH_MENU_GLOBAL_EXPO
                            {"Exposure (global)", MI_EXPO_GLOBAL},   // (last: rarely changed - GrayHorizon 2026-12-13)
#endif
};
// HUD
const MenuRow kMenuHudC[] = {{"Speedometer", MI_SPEEDO}, {"Hide HUD", MI_HIDE_HUD}, {"Adjust HUD", MI_HUD}};
// System
const MenuRow kMenuSys[] = {
                            // (GrayHorizon 2026-12-16: the displays first - the performance display is the most used row here)
                            {"Frame rate readout", MI_FPS}, {"Performance display", MI_PERF},
#ifdef GH_MENU_LEARN
                            {"Learning mode", MI_LEARN},
#endif
#ifdef GH_MENU_WELCOME
                            {"Welcome & setup guide", MI_WELCOME},
                            {"Restore settings from before the update", MI_U_RESTORE},
#endif
                            {"Reset seat position", MI_RESET_SEAT}, {"Reset exposure (global + this car)", MI_RESET_EXPO},
                            {"Reset this car's HUD layout", MI_RESET_HUD}};
// Graphics: the Resolution page's rows (no Learning mode: System has it), then the VR ones
const MenuRow kMenuVideo[] = {
#ifdef GH_MENU_RES
                              {"Size per eye", MI_RES_HS}, {"Upscaler", MI_RES_UP}, {"Anti-aliasing", MI_TAA}, {"DLSS preset", MI_RES_DLSSP},
                              {"Scale preset", MI_RES_PRESET}, {"Render scale", MI_RES_SCALE}, {"Sharpness", MI_SHARP},
                              {"Trim", MI_TRIM},
#ifdef GH_MENU_APPLY
                              {GH_MENU_APPLY_LABEL, MI_RES_APPLY},
#endif
#else
                              {"Anti-aliasing", MI_TAA},
                              {"Sharpness", MI_SHARP},
#endif
                              {"Foveated rendering", MI_FOV},
#if defined(GH_MENU_RES) && defined(GH_MENU_HALF)
                              {"Run at half frame rate", MI_HALF},   // (2026-12-04: live)
#endif
                              {"Frame generation", MI_WARP}};  // (2026-11-20: half rate only)   // (11-06: no exposure rows - the outside meter is always on at +2 stops)   // no Back rows: the back control does it
const MenuRow kMenuHud[] = {{"Element", MI_ELEMENT}, {"On / off", MI_ONOFF}, {"Move it", MI_MOVE}, {"Distance", MI_DEPTH},
                            {"Size", MI_SIZE}, {"Opacity", MI_ALPHA}, {"Background", MI_DIM}, {"Capture area", MI_CAPTURE},
                            {"Save as the default for all cars", MI_HUD_DEFAULT}};   // Back saves (for this car)
const MenuRow kMenuCapture[] = {{"Move it", MI_CAP_MOVE}, {"Resize it", MI_CAP_SIZE}, {"Step", MI_CAP_STEP}};
#ifndef GH_MENU_TRIM_APPLY_LABEL
#define GH_MENU_TRIM_APPLY_LABEL GH_MENU_APPLY_LABEL     // (FH6: a trim change pauses - the game lays its HUD out again)
#endif
// GH_MENU_LEARN: the learning mode row; GH_MENU_APPLY: an Apply row (FH4 applies in a pause; FH6 resizes safely while
// driving, so its changes apply by themselves a moment after the last press - no row)
const MenuRow kMenuRes[] = {
#ifdef GH_MENU_LEARN
                            {"Learning mode", MI_LEARN},
#endif
                            {"Size per eye", MI_RES_HS}, {"Upscaler", MI_RES_UP}, {"Anti-aliasing", MI_TAA}, {"DLSS preset", MI_RES_DLSSP},
                            {"Scale preset", MI_RES_PRESET}, {"Render scale", MI_RES_SCALE}, {"Sharpness", MI_SHARP},
                            {"Trim", MI_TRIM},
#ifdef GH_MENU_APPLY
                            {GH_MENU_APPLY_LABEL, MI_RES_APPLY},
#endif
};   // (Sharpness moved here from Video, 2026-12-04)
const MenuRow kMenuLearn[] = {{"Trim", MI_TRIM}, {"Upscaler", MI_RES_UP}, {"Learning", MI_LEARN_GO}, {"Full rate", MI_LEARN_FULL}, {"Half rate + frame gen", MI_LEARN_HALF},
#ifdef GH_MENU_WELCOME
                              {"Welcome & setup guide", MI_WELCOME},
#endif
};   // (2026-12-04: set these first, then start; the results last)
const MenuRow kMenuTrim[] = {{"Top", MI_TRIM_T}, {"Bottom", MI_TRIM_B}, {"Nose side", MI_TRIM_IN}, {"Outer side", MI_TRIM_OUT},
#ifdef GH_MENU_APPLY
                             {GH_MENU_TRIM_APPLY_LABEL, MI_RES_APPLY},
#endif
};   // (2026-12-04)
// GH_MENU_WELCOME (2026-12-04): a new headset (the setup start) opens these: welcome, trim, upscaler, then learning mode.
// Each page has a few lines of words ('|' lines, MenuDraw wraps them) above its rows.
const MenuRow kMenuWelcome[] = {{"Start", MI_W_START}, {"Skip for now", MI_W_SKIP}};
// The update page (2026-12-13, GrayHorizon): the welcome page in its place on the first drive after an update from an older
// version (gh?vr.ini [settings] last_version older or missing, and not a new headset): set up again - the settings are
// copied first, System > "Restore settings from before the update" puts them back - or keep them.
const MenuRow kMenuUpgrade[] = {{"Run setup again", MI_U_SETUP}, {"Keep my settings", MI_U_KEEP}};
bool g_menuUpgrade;   // the welcome page shows the update page
bool MenuUpgradeHave();   // (below: a copy from before an update is there)
const MenuRow kMenuWTrim[] = {{"Top", MI_TRIM_T}, {"Bottom", MI_TRIM_B}, {"Nose side", MI_TRIM_IN}, {"Outer side", MI_TRIM_OUT},
#ifdef GH_MENU_APPLY
                              {GH_MENU_TRIM_APPLY_LABEL, MI_RES_APPLY},
#endif
                              {"Next", MI_W_NEXT}};
const MenuRow kMenuWUp[] = {{"Upscaler", MI_RES_UP}, {"Anti-aliasing", MI_TAA}, {"Next", MI_W_NEXT}};
// The foveated rendering step (GrayHorizon 2026-12-17): picked before learning mode, which then fits the picture to it. Only
// where the card can do it (VrsSupported).
const MenuRow kMenuWFov[] = {{"Foveated rendering", MI_FOV}, {"Next", MI_W_NEXT}};
bool MenuWFovOk() { return VrsSupported(); }
const MenuRow kMenuWLearn[] = {{"Start learning mode", MI_W_LEARN}, {"Later", MI_W_LATER}};
// GH_MENU_LEARN_DONE (2026-12-06): learning mode's summary - what it found, in plain words, and a choice between full
// rate ("Smooth") and half rate + frame generation ("Sharp") when both were learned. Opened at the pause after it ends.
const MenuRow kMenuDone[] = {{"Smooth  (full rate)", MI_DONE_FULL}, {"Sharp  (half rate + frame gen)", MI_DONE_HALF}, {"Done", MI_DONE_OK}};
volatile bool g_menuWelcomeWant;   // MenuWelcome: open them at the menu's next pass (MenuTick's thread)
// Recentered every few seconds while the welcome page waits for its first answer (GrayHorizon 2026-12-04: the headset often goes
// on a while after the game starts - the menu would be wherever the headset happened to point)
bool g_welcomeRecenter;
ULONGLONG g_welcomeRecAt;

// What the arrows do while one of the "Move it" rows is taken (Enter or Back gives them back to the menu)
enum MenuArrows { MA_NONE, MA_ELEMENT, MA_CAPTURE_MOVE, MA_CAPTURE_SIZE, MA_PHOTOS };   // (MA_PHOTOS: the 3D photo viewer is up, the menu hidden)

struct MenuState {
    int page = MP_MAIN;
    int sel[MP_COUNT] = {};
    int arrows = MA_NONE;
    int capStep = 1;         // capture area: pixels a step (1 or 10)
    int trimBack = MP_VIDEO; // the page the Trim page goes back to (Graphics or Learning mode)
    bool side;               // the sidebar has the controls (up / down: the category)
    int confirm = -1;        // a reset row waiting for its second Enter (its id), until confirmAt + 4 s or another row
    ULONGLONG confirmAt;
    int cat;                 // the category open (0 Cockpit, 1 HUD, 2 Graphics, 3 System)
    bool calibByMenu;        // calibration was started from the menu: leaving the HUD pages saves and ends it
    int pendingMove;         // up / down presses not acted on yet (held: one step every 100 ms)
    bool pendingDefault;     // save the layout as the default on the next pass, once ending calibration has saved it
                             // for this car (the default's message then comes last, where it is seen)
    ULONGLONG lastMove;
} g_menu;

#ifdef GH_MENU_RES
bool MenuRateHave(bool half)
{
    char v[96];
    return ResMenuRateText(half, v, sizeof(v));
}
// The summary's choice between the rates: only when both have a size and the last learning's rate check did not find full
// rate out of reach (GrayHorizon, FH6 2026-12-13: a CPU-bound PC learned half rate only, and the page still offered "Smooth" at an
// old full-rate size bigger than the new half-rate one). GH_MENU_FULL_OUT_OF_REACH(): the mod's rate check (FH6).
bool MenuLearnBoth()
{
#ifdef GH_MENU_FULL_OUT_OF_REACH
    if (GH_MENU_FULL_OUT_OF_REACH()) return false;
#endif
    return MenuRateHave(false) && MenuRateHave(true);
}
#endif
const MenuRow* MenuRows(int page, int* n)
{
    switch (page) {
    case MP_VIDEO: {
        *n = int(sizeof(kMenuVideo) / sizeof(*kMenuVideo));
        // (2026-11-16) DLSS or FSR does the anti-aliasing: no Anti-aliasing row. (2026-11-20) Frame generation only at half rate
        // (the Resolution page's: without DLSS / FSR no preset or render scale; DLSS preset with DLSS; trim: canted)
        static MenuRow up[sizeof(kMenuVideo) / sizeof(*kMenuVideo)];
        int k = 0;
#ifdef GH_MENU_RES
        bool upOn = ResMenuUpscaler(), dlss = ResMenuDlssRunning();
#endif
        for (const MenuRow& r : kMenuVideo) {
            if ((r.id == MI_TAA && DlssActive()) || (r.id == MI_WARP && !g_halfRate)) continue;
#ifdef GH_MENU_RES
            if ((!upOn && (r.id == MI_RES_PRESET || r.id == MI_RES_SCALE)) || (!dlss && r.id == MI_RES_DLSSP) ||
                (r.id == MI_TRIM && !ResMenuTrimOk()))
                continue;
#endif
            up[k++] = r;
        }
        *n = k;
        if (g_menu.sel[MP_VIDEO] >= k) g_menu.sel[MP_VIDEO] = k - 1;
        return up;
    }
    case MP_HUD: *n = int(sizeof(kMenuHud) / sizeof(*kMenuHud)); return kMenuHud;
    case MP_HUDC: *n = int(sizeof(kMenuHudC) / sizeof(*kMenuHudC)); return kMenuHudC;
    case MP_SYS: *n = int(sizeof(kMenuSys) / sizeof(*kMenuSys)); return kMenuSys;
    case MP_PIC: *n = int(sizeof(kMenuPic) / sizeof(*kMenuPic)); return kMenuPic;
    case MP_CAPTURE: *n = int(sizeof(kMenuCapture) / sizeof(*kMenuCapture)); return kMenuCapture;
    case MP_RES: {   // without DLSS / FSR: no preset or render scale (the headset resolution is the render size)
        static MenuRow up[sizeof(kMenuRes) / sizeof(*kMenuRes)];
        int k = 0;
        bool upOn = ResMenuUpscaler(), dlss = ResMenuDlssRunning();
        for (const MenuRow& r : kMenuRes)
            if ((upOn || (r.id != MI_RES_PRESET && r.id != MI_RES_SCALE)) && (dlss || r.id != MI_RES_DLSSP) &&
                !(r.id == MI_TAA && DlssActive()) && (r.id != MI_TRIM || ResMenuTrimOk()))   // (anti-aliasing: only without an upscaler; trim: canted)
                up[k++] = r;
        *n = k;
        if (g_menu.sel[MP_RES] >= k) g_menu.sel[MP_RES] = k - 1;
        return up;
    }
    case MP_TRIM: *n = int(sizeof(kMenuTrim) / sizeof(*kMenuTrim)); return kMenuTrim;
    case MP_WELCOME:
        if (g_menuUpgrade) { *n = int(sizeof(kMenuUpgrade) / sizeof(*kMenuUpgrade)); return kMenuUpgrade; }
        *n = int(sizeof(kMenuWelcome) / sizeof(*kMenuWelcome));
        return kMenuWelcome;
    case MP_W_TRIM: *n = int(sizeof(kMenuWTrim) / sizeof(*kMenuWTrim)); return kMenuWTrim;
    case MP_W_LEARN: *n = int(sizeof(kMenuWLearn) / sizeof(*kMenuWLearn)); return kMenuWLearn;
    case MP_W_FOV: *n = int(sizeof(kMenuWFov) / sizeof(*kMenuWFov)); return kMenuWFov;
#ifdef GH_MENU_LEARN_DONE
    case MP_W_DONE: {   // a choice only where both rates have a result
        static MenuRow up[sizeof(kMenuDone) / sizeof(*kMenuDone)];
        int k = 0;
        bool both = MenuLearnBoth();
        for (const MenuRow& r : kMenuDone)
            if (both ? r.id != MI_DONE_OK : r.id == MI_DONE_OK) up[k++] = r;   // (both: the two choices, Back closes - room for two lines each)
        *n = k;
        if (g_menu.sel[MP_W_DONE] >= k) g_menu.sel[MP_W_DONE] = k - 1;
        return up;
    }
#endif
    case MP_W_UP: {   // (anti-aliasing: only without an upscaler, as on the Resolution page)
        static MenuRow up[sizeof(kMenuWUp) / sizeof(*kMenuWUp)];
        int k = 0;
        for (const MenuRow& r : kMenuWUp)
            if (!(r.id == MI_TAA && DlssActive())) up[k++] = r;
        *n = k;
        if (g_menu.sel[MP_W_UP] >= k) g_menu.sel[MP_W_UP] = k - 1;
        return up;
    }
    case MP_LEARN: {   // (trim: canted per-eye only)
        static MenuRow up[sizeof(kMenuLearn) / sizeof(*kMenuLearn)];
        int k = 0;
        for (const MenuRow& r : kMenuLearn)
            if ((r.id != MI_TRIM || ResMenuTrimOk()) && (r.id != MI_LEARN_FULL || MenuRateHave(false)) &&
                (r.id != MI_LEARN_HALF || MenuRateHave(true)))
                up[k++] = r;
        *n = k;
        if (g_menu.sel[MP_LEARN] >= k) g_menu.sel[MP_LEARN] = k - 1;
        return up;
    }
    default: *n = int(sizeof(kMenuMain) / sizeof(*kMenuMain)); return kMenuMain;
    }
}

const char* OnOff(bool on) { return GhTr(on ? "on" : "off"); }

// afr_warp is on but the warp does not run: why, for the menu and the hotkey's toast (nullptr = it runs, or it is off).
// The same reasons as the log's "warp (5s): off - ..." line.
const char* WarpBlocked()
{
    if (!g_afrWarp) return nullptr;
    // (plain views - SteamVR, Meta Link - run the warp too since 2026-11-07: the left plain redraw waits for it)
    // (no upscaler needed since 2026-11-14: TAA's depth, or a depth snapshot taken for the warp alone)
    // (half rate runs it too since 2026-11-16)
    return nullptr;
}

// the element before p (the panels only have "next")
int MenuPanelPrev(int p)
{
    int q = p;
    for (int i = 0; i < 32; i++) {
        int n = XrPanelNext(q);
        if (n == p) return q;
        q = n;
    }
    return p;
}

std::string MenuValue(int id)
{
    char v[96] = "";
    if (id == MI_RESET_SEAT || id == MI_RESET_EXPO || id == MI_RESET_HUD)
        return g_menu.confirm == id ? GhTr("Enter again to reset") : "";
#ifdef GH_MENU_WELCOME
    if (id == MI_U_RESTORE) return g_menu.confirm == id ? GhTr("Enter again to restore") : MenuUpgradeHave() ? "" : GhTr("none saved");
#endif
    XrStatusInfo st;
    float al = 1.f, dm = 1.f;
    bool look = (id == MI_ALPHA || id == MI_DIM) && XrPanelLook(g_calibPanel, &al, &dm);   // an always-on element
    switch (id) {
    case MI_SEAT_FB:
        XrGetStatus(&st);
        GhFmt(v, "<  %+.0f cm  >", st.seatFwd * 100.f);
        break;
    case MI_SEAT_UD:
        XrGetStatus(&st);
        GhFmt(v, "<  %+.0f cm  >", st.seatUp * 100.f);
        break;
    case MI_HUD: case MI_VIDEO: case MI_CAPTURE: case MI_RES: case MI_WELCOME: strcpy_s(v, "\xE2\x80\xBA"); break;   // a page of its own
    case MI_SPEEDO: strcpy_s(v, OnOff(XrSpeedoShown())); break;
    case MI_HIDE_HUD: strcpy_s(v, OnOff(XrHudHidden())); break;
    case MI_FLAT: strcpy_s(v, OnOff(g_flatView)); break;
    case MI_FPS: strcpy_s(v, OnOff(g_fpsOsd)); break;
    case MI_PERF: strcpy_s(v, OnOff(g_perfShow)); break;
    case MI_STABLE: strcpy_s(v, OnOff(g_stableCam)); break;
    case MI_TAA: GhFmt(v, "<  %s  >", GhTr(GH_MENU_TAA_ON() ? "TAA" : "Off")); break;   // (no row with DLSS / FSR; arrows as the Upscaler row)
    case MI_SHARP: GhFmt(v, "<  %.1f  >", DlssActive() ? UpSharpness() : TaaSharpness()); break;
    case MI_FOV: {
        static const char* names[] = {"Off", "Quality", "Balanced", "Performance"};   // (capitalised as the welcome step's list)
        if (VrsSupported()) GhFmt(v, "<  %s  >", GhTr(names[g_foveated & 3]));
        else strcpy_s(v, GhTr("not available"));
        break;
    }
    case MI_WARP: strcpy_s(v, WarpBlocked() ? WarpBlocked() : OnOff(g_afrWarp)); break;
#ifdef GH_MENU_RES
    case MI_HALF: strcpy_s(v, OnOff(g_halfRate)); break;
#endif
    case MI_ELEMENT: GhFmt(v, "<  %s  >", GhTr(XrPanelName(g_calibPanel))); break;
    case MI_ONOFF: strcpy_s(v, OnOff(XrPanelEnabled(g_calibPanel))); break;
    case MI_MOVE: strcpy_s(v, GhTr(g_menu.arrows == MA_ELEMENT ? "arrows move it" : "")); break;
    case MI_DEPTH: strcpy_s(v, GhTr("<  nearer / farther  >")); break;
    case MI_SIZE: strcpy_s(v, GhTr("<  smaller / larger  >")); break;
    case MI_ALPHA:
        if (look) GhFmt(v, "<  %d%%  >", int(al * 100.f + 0.5f));
        else strcpy_s(v, GhTr("always solid"));
        break;
    case MI_DIM:
        if (look) GhFmt(v, "<  %d%%  >", int((1.f - dm) * 100.f + 0.5f));
        else strcpy_s(v, GhTr("none"));
        break;
    case MI_CAP_MOVE: strcpy_s(v, GhTr(g_menu.arrows == MA_CAPTURE_MOVE ? "arrows move it" : "")); break;
    case MI_CAP_SIZE: strcpy_s(v, GhTr(g_menu.arrows == MA_CAPTURE_SIZE ? "arrows resize it" : "")); break;
    case MI_CAP_STEP: GhFmt(v, g_menu.capStep == 1 ? "<  %d pixel  >" : "<  %d pixels  >", g_menu.capStep); break;
    case MI_FLAT_SIZE: GhFmt(v, XrFlatZoom() ? "<  %+d  >" : "<  %d  >", XrFlatZoom()); break;
#ifdef GH_MENU_MENU_SIZE
    case MI_MENU_SIZE: GhFmt(v, XrMenuZoom() ? "<  %+d  >" : "<  %d  >", XrMenuZoom()); break;
#endif
#ifdef GH_MENU_RES
    case MI_RES_PRESET: case MI_RES_SCALE: {
        int pct = 0;
        bool pending = false;
        if (!ResMenuPct(&pct, &pending)) { strcpy_s(v, GhTr("needs DLSS or FSR")); break; }
        UINT ow = 0, oh = 0, rw = 0, rh = 0;
        if (id == MI_RES_PRESET) GhFmt(v, "<  %s  >", GhTr(ResMenuPresetName(pct)));
        else if (ResMenuSizes(&ow, &oh, &rw, &rh)) GhFmt(v, "<  %d%%  >  %ux%u", pct, rw, rh);   // the render size
        else GhFmt(v, "<  %d%%  >", pct);
        break;
    }
    case MI_RES_APPLY:
        if (ResMenuBusy()) strcpy_s(v, GhTr("applying..."));
        break;
    case MI_RES_HS: {
        int pct = 0;
        UINT ow = 0, oh = 0, rw = 0, rh = 0;
        if (!ResMenuHsPct(&pct, nullptr, nullptr)) strcpy_s(v, GhTr("not measured yet"));
        else if (ResMenuSizes(&ow, &oh, &rw, &rh)) GhFmt(v, "<  %d%%  >  %ux%u", pct, ow, oh);   // each eye's picture
        else GhFmt(v, "<  %d%%  >", pct);
        break;
    }
    case MI_RES_UP: ResMenuUpText(v, sizeof(v)); break;
    case MI_TRIM:
        GhFmt(v, "%d / %d / %d / %d%%  \xE2\x80\xBA", ResMenuTrimPct(0), ResMenuTrimPct(1), ResMenuTrimPct(2), ResMenuTrimPct(3));
        break;
    case MI_TRIM_T: case MI_TRIM_B: case MI_TRIM_IN: case MI_TRIM_OUT: GhFmt(v, "<  %d%%  >", ResMenuTrimPct(id - MI_TRIM_T)); break;
    case MI_LEARN: {
        int st = 0, mx = 0;
        bool h = false;
        if (XrTuneStatus(&st, &mx, &h)) strcpy_s(v, GhTr("active  \xE2\x80\xBA"));
        else strcpy_s(v, "\xE2\x80\xBA");
        break;
    }
    case MI_LEARN_AUTOHALF: {
        static const char* n[3] = {"<  off  >", "<  if needed  >", "<  learn both  >"};
        strcpy_s(v, GhTr(n[ResMenuAutoHalf()]));
        break;
    }
    case MI_LEARN_FULL: case MI_LEARN_HALF: ResMenuRateText(id == MI_LEARN_HALF, v, sizeof(v)); break;
    case MI_LEARN_GO: ResMenuLearnText(v, sizeof(v)); break;
#ifdef GH_MENU_LEARN_DONE
    case MI_DONE_FULL: case MI_DONE_HALF: {   // "Headset 5696x7560  -  render scale 67%" \v "recommended  -  in use"
        // (GrayHorizon 2026-12-16: the size and render scale, as System > Learning mode shows them - one sharpness % made the
        // wrong one look sharper; "\v" puts the status on a third line, ghmenudraw.inc. Restored 2026-12-17: the foveated
        // welcome commit had copied an older master over it)
        bool half = id == MI_DONE_HALF;
        int rw = 0, rh = 0;
        float rs = 0.f;
        std::string s;
        if (XrRateResult(half, &rw, &rh, &rs)) {
            char t[96];
            if (rs > 0.f) GhFmt(t, "Headset %dx%d  -  render scale %d%%", rw, rh, int(rs * 100.f + 0.5f));
            else GhFmt(t, "Headset %dx%d", rw, rh);
            s = std::string(t) + "\v";
        }
        std::string st;
        if (half == XrLearnRecHalf()) st = GhTr("recommended");
        st += std::string(st.empty() ? "" : "  -  ") + GhTr(half == bool(g_halfRate) ? "in use" : "Enter: use");
        strcpy_s(v, (s + st).c_str());
        break;
    }
#endif
    case MI_RES_DLSSP: ResMenuPresetText(v, sizeof(v)); break;
#endif
#ifdef GH_MENU_GLOBAL_EXPO
    case MI_EXPO_GLOBAL:   // + brighter; every car ([settings] exposure_global)
        if (!XrGlobalExpo()) strcpy_s(v, "<  0  >");
        else GhFmt(v, "<  %+.2f stops  >", 0.25f * float(XrGlobalExpo()));
        break;
#endif
#ifdef GH_MENU_CAR_EXPO
    case MI_CAR_EXPO:   // + brighter; kept per car (gh?vr.ini [car_exposure])
        if (!XrCarExpoKnown()) strcpy_s(v, GhTr("no car yet"));
        else if (!XrCarExpo()) strcpy_s(v, "<  0  >");
        else GhFmt(v, "<  %+.2f stops  >", 0.25f * float(XrCarExpo()));
        break;
#endif
    }
    return v;
}

// " - Update Available" after the version in the title (2026-11-18): GrayHorizon Settings writes [settings]
// update_available=<version> when its update check finds one. Shown only while that version is newer than this
// DLL, so it goes away by itself once the update is installed. Read again at most every 5 s.
bool MenuUpdateAvailable()
{
    static DWORD last;
    static bool avail;
    DWORD now = GetTickCount();
    if (last && now - last < 5000) return avail;
    last = now | 1;
    wchar_t ini[MAX_PATH], v[32];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"settings", L"update_available", L"", v, 32, ini);
    int a = 0, b = 0, c = 0;
    avail = swscanf_s(v, L"%d.%d.%d", &a, &b, &c) >= 2 &&
            (a != GH_VERSION_MAJOR ? a > GH_VERSION_MAJOR : b != GH_VERSION_MINOR ? b > GH_VERSION_MINOR : c > GH_VERSION_PATCH);
    return avail;
}

#ifdef GH_MENU_RES
std::string MenuTrimTitle()   // with the headset image size the trim gives
{
    UINT ow = 0, oh = 0, rw = 0, rh = 0;
    char t[128];
    if (ResMenuSizes(&ow, &oh, &rw, &rh)) GhFmt(t, "Video: Trim  -  each eye %ux%u", ow, oh);
    else strcpy_s(t, GhTr("Video: Trim"));
    return t;
}
#endif
#ifdef GH_MENU_WELCOME
bool CardIsRtx(const wchar_t* ini);   // (camhook: an RTX card - DLSS can run; FH3 / FH4 define it below the include)
// The welcome pages: their title and words ('|' lines; "|" alone is a gap). Trim only where it applies (canted per-eye).
bool MenuWelcomePage(int p) { return p == MP_WELCOME || p == MP_W_TRIM || p == MP_W_UP || p == MP_W_FOV || p == MP_W_LEARN; }
std::string MenuWelcomeText(int page)
{
    bool trim = ResMenuTrimOk(), fov = MenuWFovOk();
    int steps = 2 + (trim ? 1 : 0) + (fov ? 1 : 0);
    int step = page == MP_W_TRIM ? 1 : page == MP_W_UP ? (trim ? 2 : 1) : page == MP_W_FOV ? (trim ? 3 : 2) : steps;
    char t[160];
    std::string s;
    auto para = [&](const char* w) { s += "\n|"; s += GhTr(w); };
    int num = 0;
    auto item = [&](const char* w) { GhFmt(t, "%d. ", ++num); s += "\n|"; s += t; s += GhTr(w); };   // (numbered: steps come and go)
    switch (page) {
    case MP_WELCOME:
        if (g_menuUpgrade) {
            GhFmt(t, "GrayHorizon has been updated to %s!", GH_VERSION);
            s = t;
            para("This version can get more out of your PC than the one you set up with, so we suggest running setup again:");
            s += "\n|";
            para(trim && fov ? "**Trim**, **upscaler**, **foveated rendering**, then a short test drive so the mod can tune itself."
                 : trim      ? "**Trim**, **upscaler**, then a short test drive so the mod can tune itself."
                 : fov       ? "**Upscaler**, **foveated rendering**, then a short test drive so the mod can tune itself."
                             : "**Upscaler**, then a short test drive so the mod can tune itself.");
            s += "\n|";
            para("Your current settings are saved first. If you liked them better, put them back any time under **System > Restore "
                 "settings from before the update**.");
            para("");
            break;
        }
        s = GhTr("Welcome to GrayHorizon!");   // (2026-12-11, GrayHorizon's wording for all four pages)
        para(steps == 4 ? "We detected a new headset. Four quick steps will dial in the sharpest picture your PC can smoothly run:"
             : steps == 3 ? "We detected a new headset. Three quick steps will dial in the sharpest picture your PC can smoothly run:"
                          : "We detected a new headset. Two quick steps will dial in the sharpest picture your PC can smoothly run:");
        s += "\n|";
        if (trim) item(N_("**Trim the hidden** edges of the screen"));
        item(N_("**Pick an upscaler** for your graphics card"));
        if (fov) item(N_("**Pick foveated rendering**: less detail at the edges, more speed"));
        item(N_("Take a short test drive so the mod can tune itself"));
        para("");
        break;
    case MP_W_TRIM: {
        GhFmt(t, "Step %d of %d: Trim", step, steps);
        s = t;
        UINT ow = 0, oh = 0, rw = 0, rh = 0;
        if (ResMenuSizes(&ow, &oh, &rw, &rh)) { GhFmt(t, "  -  each eye %ux%u", ow, oh); s += t; }
        para("Your headset lenses hide the very edges of the screen, so there's no reason to render them. Every percent you "
             "trim is free performance.");
        para("Look straight ahead\xE2\x80\x94the **yellow border** shows what gets cut. Raise **Top** until the yellow just "
             "enters your view, then back it off one step. Repeat for **Bottom**, **Nose side**, and **Outer side**.");
        para("");
        break;
    }
    case MP_W_UP:
        GhFmt(t, "Step %d of %d: Upscaler", step, steps);
        s = t;
        para("Rendering at a smaller size and upscaling gives you a sharper image at a smoother frame rate.");
        s += "\n|";
        {   // (DLSS only where it can run: an RTX card, as the Upscaler row's own choices)
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            if (CardIsRtx(ini)) para("\xE2\x80\xA2  **DLSS**: Best quality on NVIDIA RTX cards");
        }
        para("\xE2\x80\xA2  **FSR**: Works well on any graphics card");
        para("\xE2\x80\xA2  **Off**: Native resolution (needs a very fast GPU; unlocks TAA anti-aliasing below)");
        s += "\n|";
        para("Changes apply right away, so the view may hitch for a moment.");
        para("");
        break;
    case MP_W_FOV:
        GhFmt(t, "Step %d of %d: Foveated rendering", step, steps);
        s = t;
        para("Renders the edges of each eye's view at lower resolution\xE2\x80\x94where lens blur is already strongest\xE2\x80\x94"
             "and puts the saved GPU power toward sharper visuals.");
        s += "\n|";
        para("\xE2\x80\xA2  **Off**: Full detail across the whole view");
        para("\xE2\x80\xA2  **Quality**: Full detail out to 40\xC2\xB0 from center (recommended)");
        para("\xE2\x80\xA2  **Balanced**: Full detail out to 30\xC2\xB0 from center");
        para("\xE2\x80\xA2  **Performance**: Full detail out to 22\xC2\xB0 from center; fastest frame rates");
        s += "\n|";
        para("Cycle through the options while glancing toward the edges, and pick the lowest setting that still looks sharp. "
             "Learning Mode will calibrate the image to match.");
        para("");
        break;
    case MP_W_LEARN:
        GhFmt(t, "Step %d of %d: Learning mode", step, steps);
        s = t;
        para("Just drive as you normally would. GrayHorizon will test a few resolutions\xE2\x80\x94plus full frame rate vs. half "
             "rate with frame generation\xE2\x80\x94" "for about 3 minutes each, then keep the best match for your PC.");
        para("Expect the sharpness to shift between drives while it tests. You can tweak anything later under **Graphics** or "
             "**System > Learning mode**.");
        para("");
        break;
    }
    return s;
}
void MenuUpgradeVersionWrite();   // (below)
void MenuWelcome() { g_menuWelcomeWant = true, g_menuUpgrade = false; MenuUpgradeVersionWrite(); }   // (a new headset: no update page)
// --- the update page's files: [settings] last_version, and the copy of the ini taken before setup runs again
// The copy goes into a "GrayHorizon backup <date> <time> before update" folder beside the ini, as GrayHorizon Settings'
// Reset to defaults makes them (its Restore a backup lists these too). path: the ini in the newest such folder.
bool MenuUpgradeBackupPath(wchar_t* path)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    wchar_t* slash = wcsrchr(ini, L'\\');
    if (!slash) return false;
    std::wstring dir(ini, slash + 1), name(slash + 1), best;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"GrayHorizon backup * before update").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && GetFileAttributesW((dir + fd.cFileName + L"\\" + name).c_str()) != INVALID_FILE_ATTRIBUTES &&
                wcscmp(fd.cFileName, best.c_str()) > 0)
                best = fd.cFileName;   // (the date and time in the name: the largest is the newest)
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (best.empty()) return false;
    swprintf_s(path, MAX_PATH, L"%s%s\\%s", dir.c_str(), best.c_str(), name.c_str());
    return true;
}
bool MenuUpgradeHave()
{
    wchar_t bak[MAX_PATH];
    return MenuUpgradeBackupPath(bak);
}
bool MenuUpgradeBackup(std::wstring* where)   // the ini into a new "... before update" folder
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    wchar_t* slash = wcsrchr(ini, L'\\');
    if (!slash) return false;
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t dir[MAX_PATH];
    swprintf_s(dir, L"%.*sGrayHorizon backup %04u-%02u-%02u %02u%02u%02u before update", int(slash + 1 - ini), ini, t.wYear, t.wMonth,
               t.wDay, t.wHour, t.wMinute, t.wSecond);
    *where = dir;
    if (!CreateDirectoryW(dir, nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    return CopyFileW(ini, (std::wstring(dir) + L"\\" + (slash + 1)).c_str(), FALSE) != 0;
}
void MenuUpgradeVersionWrite()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    WritePrivateProfileStringW(L"settings", L"last_version", L"" GH_VERSION, ini);
}
// Once a session, when the player drives: last_version from before 1.7 (or missing: before 1.7 nothing wrote it) and
// no new headset this session -> the update page. Its version is written at once, so it shows once.
void MenuUpgradeCheck()
{
    // OFF for the test builds (GrayHorizon 2026-12-16: "remove the update welcome message - I just want to hand out some to
    // testers"): true again for the release. Off, nothing is written either, so the release still shows it.
    const bool kUpgradePageOn = true;
    if (!kUpgradePageOn) return;
    static bool done, newHs;
    if (done) return;
    if (XrSetupStartNow()) newHs = true;   // (a new headset: the welcome pages come instead)
    if (g_menuWelcomeWant || XrSetupStartNow()) return;
#ifdef GH_MENU_WELCOME_READY
    if (!GH_MENU_WELCOME_READY()) return;
#endif
    done = true;
    wchar_t ini[MAX_PATH], v[32];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"settings", L"last_version", L"", v, 32, ini);
    if (!wcscmp(v, L"" GH_VERSION)) return;
    MenuUpgradeVersionWrite();
    int a = 0, bb = 0, c = 0;
    // only from before 1.7 (GrayHorizon 2026-12-13: 1.7's new trims and learning are worth setting up again; later updates are not)
    bool older = !v[0] || (swscanf_s(v, L"%d.%d.%d", &a, &bb, &c) >= 2 && (a < 1 || (a == 1 && bb < 7)));
    Log("update page: last_version '%ls', now %s%s", v, GH_VERSION, newHs ? " - a new headset this session: no update page"
        : older ? " - the update page opens" : " - not older: nothing to show");
    if (newHs || !older) return;
    g_menuUpgrade = true;
    g_menuWelcomeWant = true;   // (opened as the welcome is: 5 s into the drive)
}
#ifdef GH_MENU_LEARN_DONE
// Learning mode's summary page: written for anyone (GrayHorizon: "so a 12 year old can use it").
std::string MenuDoneText()
{
    std::string s = GhTr("Learning mode is done!");
    auto para = [&](const char* w) { s += "\n|"; s += GhTr(w); };
    bool full = MenuLearnBoth(), half = full;   // (both: the choice; otherwise the rate in use, below)
    // (2026-12-11, GrayHorizon's wording; **bold** in ghmenudraw.inc)
    const char* when = N_("Changes take effect the next time you pause, and you can switch anytime under System > Learning mode.");
    if (full && half) {
        para("Your PC can run the game two ways. Both are ready \xE2\x80\x94 pick whichever looks and feels better to you:");
        para("**SMOOTH (Full Rate):** The game draws every frame. Motion feels the most natural, though the image is a bit softer.");
        para("**SHARP (Half Rate + Frame Gen):** The game draws every other frame and GrayHorizon generates the ones in between. "
             "You get a much sharper image, though fast-moving objects, road markers, and windshield cracks can shimmer or pulse. "
             "(Tip: Turn vehicle damage off in the game's Difficulty settings to prevent windshield cracks.)");
        para(XrLearnRecHalf() ? "We picked **Sharp** for you: on your PC, Smooth needs a much softer picture." : "We picked **Smooth** for you.");
        s += " ";
        s += GhTr(when);
    } else {
        para(g_halfRate ? "Your PC is set up for the best picture it can run smoothly (half rate + frame generation)."
                        : "Your PC is set up for the best picture it can run smoothly.");
        para(when);
    }
    para("");
    return s;
}
#endif
#else
bool MenuWelcomePage(int) { return false; }
void MenuWelcome() {}
#endif
// ---- the sidebar layout (2026-12-11): categories, section titles, sliders (ghmenudraw.inc draws it from these lines)
const int kMenuCats = 5;
const int kMenuCatPage[kMenuCats] = {MP_MAIN, MP_HUD, MP_PIC, MP_VIDEO, MP_SYS};
// the category a page is shown in
int MenuCatOf(int page)
{
    switch (page) {
    case MP_HUDC: case MP_HUD: case MP_CAPTURE: return 1;
    case MP_PIC: return 2;
    case MP_VIDEO: case MP_RES: return 3;
    case MP_TRIM: return g_menu.trimBack == MP_LEARN ? 4 : 3;
    case MP_SYS: case MP_LEARN: return 4;
    default: return 0;
    }
}
bool MenuCatPage(int page) { return page == MP_MAIN || page == MP_HUD || page == MP_PIC || page == MP_VIDEO || page == MP_SYS; }
// the section title over a category page's row (a new title where it changes)
const char* MenuSect(int page, int id)
{
    switch (page) {
    case MP_SYS:
        return id == MI_LEARN || id == MI_WELCOME || id == MI_U_RESTORE ? N_("Setup")
             : id == MI_RESET_SEAT || id == MI_RESET_EXPO || id == MI_RESET_HUD ? N_("Reset") : N_("Displays");
    }
    return nullptr;
}
// A row's value as a slider where its range is known: "\x01" 0..1 "\x01" the text. False: as it is.
bool MenuSlider(int id, std::string& v)
{
    char t[96];
    float f = -1.f;
    switch (id) {
#ifdef GH_MENU_RES
    case MI_RES_SCALE: {   // 33..100 %
        int pct = 0;
        bool pending = false;
        if (!ResMenuPct(&pct, &pending)) return false;
        UINT ow = 0, oh = 0, rw = 0, rh = 0;
        if (ResMenuSizes(&ow, &oh, &rw, &rh)) GhFmt(t, "%d%%  %ux%u", pct, rw, rh);
        else GhFmt(t, "%d%%", pct);
        f = (pct - 33) / 67.f;
        break;
    }
#endif
    case MI_SHARP: {   // 0..2 (UpSetSharpness / TaaSetSharpness)
        float sh = DlssActive() ? UpSharpness() : TaaSharpness();
        GhFmt(t, "%.1f", sh);
        f = sh / 2.f;
        break;
    }
    case MI_ALPHA: case MI_DIM: {
        float al = 1.f, dm = 1.f;
        if (!XrPanelLook(g_calibPanel, &al, &dm)) return false;
        f = id == MI_ALPHA ? al : 1.f - dm;
        GhFmt(t, "%d%%", int(f * 100.f + 0.5f));
        break;
    }
    default: return false;
    }
    f = f < 0.f ? 0.f : f > 1.f ? 1.f : f;
    char b[128];
    sprintf_s(b, "\x01%.3f\x01%s", f, t);
    v = b;
    return true;
}
// What the chosen row's controls do, for the footer (2026-12-11, GrayHorizon): 0 left / right change it, 1 Enter does it,
// 2 Enter (or right) opens a page, 3 any of them switches it.
int MenuRowKind(int id)
{
    switch (id) {
    case MI_RECENTER: case MI_SHOT: case MI_MOVE: case MI_CAP_MOVE: case MI_CAP_SIZE: case MI_HUD_DEFAULT: case MI_RES_APPLY:
    case MI_LEARN_GO: case MI_LEARN_FULL: case MI_LEARN_HALF: case MI_RESET_SEAT: case MI_RESET_EXPO: case MI_RESET_HUD:
    case MI_DONE_FULL: case MI_DONE_HALF: case MI_DONE_OK: case MI_W_START: case MI_W_SKIP: case MI_W_NEXT: case MI_W_LEARN:
    case MI_W_LATER: case MI_BACK: case MI_CAP_BACK: case MI_U_SETUP: case MI_U_KEEP: case MI_U_RESTORE:
        return 1;
    case MI_HUD: case MI_VIDEO: case MI_CAPTURE: case MI_RES: case MI_TRIM: case MI_LEARN: case MI_WELCOME: case MI_PHOTOS: return 2;
    case MI_SPEEDO: case MI_HIDE_HUD: case MI_FLAT: case MI_FPS: case MI_PERF: case MI_STABLE: case MI_TAA: case MI_WARP:
    case MI_HALF: case MI_ONOFF: case MI_CAP_STEP:
        return 3;
    }
    return 0;
}
std::string MenuTitle()   // the main title: "GrayHorizon FH6-1.0.8" (+ " - Update Available")
{
    return std::string("GrayHorizon " GH_MENU_GAME "-" GH_VERSION) + (MenuUpdateAvailable() ? GhTr(" - Update Available") : "");
}

void MenuShow()
{
    if (!g_ghMenuOpen) {
        XrMenuSet("");
        return;
    }
#ifdef GH_MENU_PHOTOS
    if (g_menu.arrows == MA_PHOTOS) {   // the 3D photos: the browser on the menu's panel (drawn by xrhook), nothing over a photo
        XrMenuSet(XrPhotoBrowsing() ? "\x02photos" : "");
        return;
    }
#endif
    std::string t;
    bool words = false;   // a page of words (the welcome, the summary): the single panel
#ifdef GH_MENU_WELCOME
    if (MenuWelcomePage(g_menu.page)) t = MenuWelcomeText(g_menu.page), words = true;
#endif
#if defined(GH_MENU_WELCOME) && defined(GH_MENU_LEARN_DONE)
    if (g_menu.page == MP_W_DONE) t = MenuDoneText(), words = true;
#endif
    int page = g_menu.page;
    if (!words) {
        t = MenuTitle();
        char car[64] = "";
        if (XrCarName(car, sizeof(car))) {
            char c[96];
            GhFmt(c, "Car: %s", car);
            t += std::string("\n^") + c;
        }
        // the categories: "=" state glyph name (Windows' icon font: Car, TV monitor, Camera, Color, Settings)
        static const char* glyph[kMenuCats] = {"\xEE\xA0\x84", "\xEE\x9F\xB4", "\xEE\x9C\xA2", "\xEE\x9E\x90", "\xEE\x9C\x93"};
        static const char* name[kMenuCats] = {N_("Cockpit"), N_("Adjust HUD"), N_("View"), N_("Graphics"), N_("System")};
        int cat = g_menu.side ? g_menu.cat : MenuCatOf(page);
        for (int i = 0; i < kMenuCats; i++) {
            t += "\n=";
            t += i == cat ? (g_menu.side ? ">" : "*") : " ";
            t += glyph[i];
            t += GhTr(name[i]);
        }
        if (g_menu.side) page = kMenuCatPage[cat];   // its rows, not chosen yet
        // a page inside its category: its title over its rows
        std::string head;
        if (page == MP_HUD || page == MP_CAPTURE) {
            char tt[160];
            GhFmt(tt, page == MP_HUD ? "Adjust HUD: %s" : "Capture area: %s", GhTr(XrPanelName(g_calibPanel)));
            head = tt;
        }
#ifdef GH_MENU_RES
        else if (page == MP_TRIM) head = MenuTrimTitle();
        else if (page == MP_LEARN) head = GhTr("Learning mode: set these first, then start");
#endif
        if (!head.empty()) t += "\n#" + head;
    }
    int n;
    const MenuRow* rows = MenuRows(page, &n);
    if (g_menu.confirm >= 0 && (g_menu.side || page != MP_SYS || GetTickCount64() - g_menu.confirmAt > 4000 ||
                                g_menu.sel[page] >= n || rows[g_menu.sel[page]].id != g_menu.confirm))
        g_menu.confirm = -1;   // (a reset not confirmed in time, or left)
    const char* sect = nullptr;
    for (int i = 0; i < n; i++) {
        if (!words && MenuCatPage(page)) {
            const char* s = MenuSect(page, rows[i].id);
            if (s && (!sect || strcmp(s, sect))) t += std::string("\n#") + GhTr(s);
            sect = s;
        }
        t += "\n";
        t += i == g_menu.sel[page] ? ">" : " ";
#ifdef GH_MENU_RES
        if (rows[i].id == MI_RES_APPLY && !ResMenuBusy() && !ResMenuApplyNeeded()) t += "\a";   // greyed: nothing to apply
#endif
        t += GhTr(rows[i].label);
        std::string v;
        if (words || !MenuSlider(rows[i].id, v)) v = MenuValue(rows[i].id);
        if (!v.empty()) t += "\t" + v;
    }
    if (g_menu.arrows) t += std::string("\n~") + GhTr("Arrows: move  -  Enter or Back: done");
    else if (g_menu.side) t += std::string("\n~") + GhTr("Up / down: category  -  Enter or right: open  -  Back: close");
    else {   // the chosen row's controls (GrayHorizon: Enter where Enter does it), then where Back goes
        static const char* what[4] = {N_("Left / right: change"), N_("Enter: select"), N_("Enter: open"), N_("Enter or left / right: switch")};
        int kind = n > 0 && g_menu.sel[page] < n ? MenuRowKind(rows[g_menu.sel[page]].id) : 0;
        bool closes = page == MP_WELCOME || page == MP_W_DONE;
        t += std::string("\n~") + GhTr("Up / down: choose") + "  -  " + GhTr(what[kind]) + "  -  " +
             GhTr(closes ? "Back: close" : !words && MenuCatPage(page) ? "Back: categories" : "Back: back");
    }
    XrMenuSet(t.c_str());
}

void MenuLeaveHud()
{
    g_menu.arrows = MA_NONE;
    if (g_calib && g_menu.calibByMenu) HotFire(HK_CALIB);   // ending calibration saves the layout (for this car)
    g_menu.calibByMenu = false;
}

void MenuClose()
{
#ifdef GH_MENU_PHOTOS
    if (g_menu.arrows == MA_PHOTOS) XrPhotoClose(), g_menu.arrows = MA_NONE;
#endif
    if (g_menu.page == MP_HUD || g_menu.page == MP_CAPTURE) MenuLeaveHud();
    g_ghMenuOpen = false;
    Log("menu: closed");
    Tone(900, 40);
}

void MenuOpen()
{
    g_menu = MenuState();   // the main page, Recenter selected: the menu's most used row is one press away
    g_ghMenuUsed = true;    // ghjoy.inc: the hooks that hide its controls from the game go in now
    g_ghMenuOpen = true;
    Log("menu: opened");
    Tone(1300, 40);
}

void MenuGo(int page)
{
    g_menu.side = false;   // (the welcome / summary open over the categories too)
    g_menu.page = page;
    g_menu.sel[page] = 0;
}

// Enter (dir 0) or left / right (-1 / +1) on the selected row
void MenuDo(int id, int dir)
{
    int p = g_calibPanel;
    switch (id) {
    case MI_RECENTER:   // and done: menu, Enter - the quickest recenter there is
        if (dir) break;
        HotFire(HK_RECENTER);
        MenuClose();
        break;
    case MI_SEAT_FB: if (dir) HotFire(dir > 0 ? HK_SEAT_FWD : HK_SEAT_BACK); break;
    case MI_SEAT_UD: if (dir) HotFire(dir > 0 ? HK_SEAT_UP : HK_SEAT_DOWN); break;
    case MI_HUD:
        if (dir < 0) break;
        if (!g_calib) {
            HotFire(HK_CALIB);
            g_menu.calibByMenu = true;
        }
        MenuGo(MP_HUD);
        break;
    case MI_SHOT: if (!dir) HotFire(HK_SHOT); break;
#ifdef GH_MENU_PHOTOS
    case MI_PHOTOS:   // the browser takes the controls; Back in it: back to this row
        if (dir < 0) break;
        g_menu.arrows = MA_PHOTOS;
        XrPhotoOpen();
        break;
#endif
    case MI_VIDEO: if (dir >= 0) MenuGo(MP_VIDEO); break;
    case MI_SPEEDO: HotFire(HK_PANELS); break;
    case MI_HIDE_HUD: XrHudHideToggle(); break;
    case MI_FLAT: HotFire(HK_FLAT); break;
    case MI_FPS: HotFire(HK_FPS); break;
    case MI_PERF: HotFire(HK_PERF); break;
    case MI_STABLE: HotFire(HK_STABLE); break;
    case MI_TAA: HotFire(HK_TAA); break;
    case MI_SHARP: if (dir) HotFire(dir > 0 ? HK_TAA_SHARPER : HK_TAA_SOFTER); break;
    case MI_FOV:   // the next of the four levels (Enter: up, wrapping); left: the one before (2026-12-11)
        if (dir < 0) InterlockedIncrement(&g_fovBackEvents);
        else HotFire(HK_FOVEATED);
        break;
    case MI_WARP: HotFire(HK_WARP); break;
#ifdef GH_MENU_RES
    case MI_HALF: MenuHalfToggle(); break;
#endif
    case MI_BACK: if (!dir) g_menu.page = MP_MAIN; break;
    // Adjust HUD: the calibration hotkey's keys, as rows (CalibKey)
    case MI_ELEMENT:
        if (!dir) break;
        g_calibPanel = dir > 0 ? XrPanelNext(p) : MenuPanelPrev(p);
        InterlockedIncrement(&g_calibBeep);
        break;
    case MI_ONOFF:
        XrPanelToggle(p);
        InterlockedIncrement(&g_calibBeep);
        break;
    case MI_MOVE: if (!dir) g_menu.arrows = MA_ELEMENT; break;
    case MI_DEPTH:
        if (!dir) break;
        XrPanelNudge(p, 0, 0, 0, 0, 0, 0, dir > 0 ? -0.01f : 0.01f, 0);   // ahead is -z: right = farther
        InterlockedIncrement(&g_calibBeep);
        break;
    case MI_SIZE:
        if (!dir) break;
        XrPanelNudge(p, 0, 0, 0, 0, 0, 0, 0, dir > 0 ? 0.005f : -0.005f);
        InterlockedIncrement(&g_calibBeep);
        break;
    case MI_ALPHA:   // the element itself: right = more solid (only the always-on ones have it; XrPanelAlpha says so)
        if (!dir) break;
        XrPanelAlpha(p, dir > 0 ? 0.05f : -0.05f);
        InterlockedIncrement(&g_calibBeep);
        break;
    case MI_DIM:     // the dark behind it: right = more of it
        if (!dir) break;
        XrPanelDim(p, dir > 0 ? -0.05f : 0.05f);
        InterlockedIncrement(&g_calibBeep);
        break;
    case MI_CAPTURE: if (dir >= 0) MenuGo(MP_CAPTURE); break;
    case MI_HUD_DEFAULT:   // save for this car (ending calibration), then the same layout as everyone's default
        if (dir) break;
        MenuLeaveHud();
        if (g_calib) HotFire(HK_CALIB);   // started with the calibration hotkey: end it here too
        g_menu.pendingDefault = true;
        g_menu.cat = MenuCatOf(MP_HUD), g_menu.side = true;   // calibration ended: back to the categories
        break;
    case MI_CAP_MOVE: if (!dir) g_menu.arrows = MA_CAPTURE_MOVE; break;
    case MI_CAP_SIZE: if (!dir) g_menu.arrows = MA_CAPTURE_SIZE; break;
    case MI_CAP_STEP: g_menu.capStep = g_menu.capStep == 1 ? 10 : 1; break;
    case MI_CAP_BACK: if (!dir) g_menu.page = MP_HUD; break;
#ifdef GH_MENU_RES
    case MI_RES: if (dir >= 0) MenuGo(MP_RES); break;
    case MI_RES_PRESET: if (dir) ResMenuPresetStep(dir); break;   // right: the next preset up (sharper), as the scale row
    case MI_RES_SCALE: if (dir) ResMenuScaleStep(dir); break;     // 1% a press
    case MI_RES_APPLY: if (!dir) ResMenuApply(); break;
    case MI_RES_HS: if (dir) ResMenuHsStep(dir); break;             // 1% a press, of this headset's full size
    case MI_RES_UP: if (dir) ResMenuUpStep(dir); break;             // DLSS <-> FSR at once; Off at the next start
    case MI_RES_DLSSP: if (dir) ResMenuDlssPresetStep(dir); break;
    case MI_TRIM: if (dir >= 0) { g_menu.trimBack = g_menu.page; MenuGo(MP_TRIM); } break;
    case MI_LEARN: if (dir >= 0) MenuGo(MP_LEARN); break;
    case MI_LEARN_AUTOHALF: if (dir) ResMenuAutoHalfStep(dir); break;
    case MI_LEARN_FULL: case MI_LEARN_HALF: if (!dir) ResMenuUseRate(id == MI_LEARN_HALF); break;
    case MI_LEARN_GO:   // started: the menu closes, so the drive can begin at once
        if (dir) break;
        ResMenuLearnToggle();
        if (ResMenuLearnOn()) MenuClose();
        break;
#ifdef GH_MENU_WELCOME
    case MI_WELCOME: if (dir >= 0) g_menuUpgrade = false, MenuGo(MP_WELCOME); break;
    case MI_U_SETUP: {   // the settings copied, then the welcome's steps (trim, upscaler, learning mode)
        if (dir) break;
        std::wstring where;
        bool ok = MenuUpgradeBackup(&where);
        Log("update page: setup again - settings copied to %ls%s", where.c_str(), ok ? "" : " FAILED");
        g_menuUpgrade = false;
        MenuGo(ResMenuTrimOk() ? MP_W_TRIM : MP_W_UP);
        break;
    }
    case MI_U_KEEP:
        if (dir) break;
        Log("update page: settings kept");
        g_menuUpgrade = false;
        MenuClose();
        XrToastFor(5000, "Setup is on System > Learning mode,\nwhenever you want it.");
        break;
    case MI_U_RESTORE: {   // Enter, then Enter again: the copy back over the ini (a restart reads all of it)
        if (dir) break;
        if (!MenuUpgradeHave()) { XrToast("No settings from before an update are saved"); break; }
        ULONGLONG now = GetTickCount64();
        if (g_menu.confirm != id || now - g_menu.confirmAt > 4000) {
            g_menu.confirm = id, g_menu.confirmAt = now;
            Tone(700, 40);
            break;
        }
        g_menu.confirm = -1;
        if (ResMenuLearnOn()) ResMenuLearnToggle();   // (learning mode would write its results over them)
        wchar_t ini[MAX_PATH], bak[MAX_PATH];
        XrSettingsPath(ini);
        bool ok = MenuUpgradeBackupPath(bak) && CopyFileW(bak, ini, FALSE) != 0;
        Log("update page: settings from before the update restored from %ls%s", bak, ok ? "" : " FAILED");
        XrToastFor(8000, ok ? "Your settings from before the update are back.\nRestart the game to use all of them."
                            : "Could not restore the settings");
        Tone(1300, 60);
        break;
    }
    case MI_W_START: if (!dir) MenuGo(ResMenuTrimOk() ? MP_W_TRIM : MP_W_UP); break;
    case MI_W_SKIP: case MI_W_LATER:
        if (dir) break;
        Log("welcome: %s", id == MI_W_SKIP ? "skipped" : "learning mode left for later");
        MenuClose();
        XrToastFor(5000, "Learning mode is on System > Learning mode,\nwhenever you want it.");
        break;
    case MI_W_NEXT:
        if (dir) break;
        if (g_menu.page == MP_W_TRIM) {   // a trim not applied yet: applied now (with the pause), the preview is not the picture
            if (!ResMenuBusy() && ResMenuApplyNeeded()) ResMenuApply();
            MenuGo(MP_W_UP);
        } else if (g_menu.page == MP_W_UP) {   // (turned off or on, the render size that goes with it - as Apply)
            if (!ResMenuBusy() && ResMenuApplyNeeded()) ResMenuApply();
            MenuGo(MenuWFovOk() ? MP_W_FOV : MP_W_LEARN);
        } else {   // the foveated rendering page (its level is live already)
            Log("welcome: foveated rendering %d picked", g_foveated & 3);
            MenuGo(MP_W_LEARN);
        }
        break;
#ifdef GH_MENU_LEARN_DONE
    case MI_DONE_FULL: case MI_DONE_HALF:
        if (dir) break;
        ResMenuUseRate(id == MI_DONE_HALF);
        Log("learning summary: %s chosen", id == MI_DONE_HALF ? "half rate (Sharp)" : "full rate (Smooth)");
        break;
    case MI_DONE_OK: if (!dir) MenuClose(); break;
#endif
    case MI_W_LEARN:   // started: the menu closes, so the drive can begin at once
        if (dir) break;
        if (!ResMenuLearnOn()) ResMenuLearnToggle();
        if (ResMenuLearnOn()) {
            Log("welcome: learning mode started from it");
            MenuClose();
        }
        break;
#endif
    case MI_TRIM_T: case MI_TRIM_B: case MI_TRIM_IN: case MI_TRIM_OUT: if (dir) ResMenuTrimStep(id - MI_TRIM_T, dir); break;  // at once (a short hitch)           // now: Esc pauses the game for it, the menu stays open
#endif
    case MI_RESET_SEAT: case MI_RESET_EXPO: case MI_RESET_HUD: {
        if (dir) break;
        ULONGLONG now = GetTickCount64();
        if (g_menu.confirm != id || now - g_menu.confirmAt > 4000) {   // the first Enter: asks
            g_menu.confirm = id, g_menu.confirmAt = now;
            Tone(700, 40);
            break;
        }
        g_menu.confirm = -1;
        if (id == MI_RESET_SEAT) XrToast(XrResetSeat() == 1 ? "Seat: this car uses the default seat again" : "Seat: the default seat is back to the built-in position");
        else if (id == MI_RESET_EXPO) XrResetExposure(), XrToast("Exposure back to 0 (global and this car)");
        else XrToast(XrResetCarHud() ? "HUD: this car uses the default layout again" : "HUD: no car known yet - nothing to reset");
        Tone(1300, 60);
        break;
    }
    case MI_FLAT_SIZE: if (dir) XrFlatZoomStep(dir); break;
#ifdef GH_MENU_MENU_SIZE
    case MI_MENU_SIZE: if (dir) XrMenuZoomStep(dir); break;
#endif   // (the 3D menu screen: seen when a game menu is up)   // the menu's own screen: seen as it changes
#ifdef GH_MENU_CAR_EXPO
    case MI_CAR_EXPO: if (dir) XrCarExpoStep(dir); break;   // a quarter stop a press, saved for this car
#ifdef GH_MENU_GLOBAL_EXPO
    case MI_EXPO_GLOBAL: if (dir) XrGlobalExpoStep(dir); break;   // a quarter stop a press, every car
#endif
#endif
    }
}

// The arrows while a "Move it" row has them: the element in the cockpit (1 cm), or the capture area (capStep pixels)
void MenuArrows(LONG up, LONG down, LONG left, LONG right)
{
    int p = g_calibPanel;
    float sx = float(right - left), sy = float(up - down);
    if (!sx && !sy) return;
    switch (g_menu.arrows) {
    case MA_ELEMENT: XrPanelNudge(p, 0, 0, 0, 0, sx * 0.01f, sy * 0.01f, 0, 0); break;
    case MA_CAPTURE_MOVE: XrPanelNudge(p, sx * g_menu.capStep, -sy * g_menu.capStep, 0, 0, 0, 0, 0, 0); break;   // pixels: y down
    case MA_CAPTURE_SIZE: XrPanelNudge(p, 0, 0, sx * g_menu.capStep, sy * g_menu.capStep, 0, 0, 0, 0); break;   // right / up = bigger
    }
    InterlockedIncrement(&g_calibBeep);
}

#ifdef GH_MENU_WELCOME
// The HUD tip (GrayHorizon 2026-12-16: "I get questions about the HUDs even though it's on the quick start"): once after the
// welcome - skipped, left for later, or learning mode and its summary done - after 10 s of driving with the menu closed.
bool g_hudTipWant;
// kept in the ini ([settings] hud_tip=1) until shown: learning mode often ends in a later game session than the welcome
// (GrayHorizon's FH6 run 2026-12-16: welcome at 17:14, learning done after a restart at 18:58 - no tip)
void HudTipSave(bool on)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    WritePrivateProfileStringW(L"settings", L"hud_tip", on ? L"1" : nullptr, ini);
}
// the menu button as the player has it: [hotkeys] menu= ("F12, FANATEC Wheel:B8" -> "F12 or FANATEC Wheel button 8")
std::string MenuKeyText()
{
    wchar_t ini[MAX_PATH], v[256];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"hotkeys", L"menu", L"F12", v, 256, ini);
    char a[512];
    WideCharToMultiByte(CP_UTF8, 0, v, -1, a, sizeof(a), nullptr, nullptr);
    std::string s(a), out;
    size_t i = 0;
    while (i <= s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        std::string k = s.substr(i, j - i);
        while (!k.empty() && k.front() == ' ') k.erase(0, 1);
        while (!k.empty() && k.back() == ' ') k.pop_back();
        size_t c = k.rfind(":B");
        if (c != std::string::npos && c + 2 < k.size() && isdigit((unsigned char)k[c + 2])) k = k.substr(0, c) + " button " + k.substr(c + 2);
        if (!k.empty()) out += (out.empty() ? "" : " or ") + k;
        i = j + 1;
    }
    return out.empty() ? "F12" : out;
}
void MenuWelcomeOpen()
{
    g_hudTipWant = true;
    HudTipSave(true);
    if (!g_ghMenuOpen) MenuOpen();
    else if (g_menu.page == MP_HUD || g_menu.page == MP_CAPTURE) MenuLeaveHud();
    MenuGo(MP_WELCOME);
    g_welcomeRecenter = true, g_welcomeRecAt = 0;
    Log("welcome: opened");
}
// NVIDIA Smooth Motion breaks the picture (ghsmooth.inc): its warning takes the place of the welcome pages, the HUD tip and
// learning mode's summary, and learning mode stops. A new headset gets its welcome once, so one that was pending or open
// is kept ([settings] welcome_pending: 1 the welcome, 2 the update page) and opens at the next start (2026-12-29).
void MenuSmoothMotion()
{
    static bool read, saved;
    wchar_t ini[MAX_PATH];
    if (!read) {
        read = true;
        XrSettingsPath(ini);
        int kept = GetPrivateProfileIntW(L"settings", L"welcome_pending", 0, ini);
        if (kept) {
            WritePrivateProfileStringW(L"settings", L"welcome_pending", nullptr, ini);
            if (!g_menuWelcomeWant && !XrSetupStartNow()) g_menuUpgrade = kept == 2, g_menuWelcomeWant = true;
            Log("welcome: kept from an earlier start (Smooth Motion was on) - opens when the player drives");
        }
    }
    if (!XrSmoothOn()) {
        if (saved) {   // the warning went away: they open in this session after all
            saved = false;
            XrSettingsPath(ini);
            WritePrivateProfileStringW(L"settings", L"welcome_pending", nullptr, ini);
        }
        return;
    }
    bool open = g_ghMenuOpen && MenuWelcomePage(g_menu.page);
    if (open) MenuClose(), g_menuWelcomeWant = true;
    if (g_menuWelcomeWant && !saved) {
        saved = true;
        XrSettingsPath(ini);
        WritePrivateProfileStringW(L"settings", L"welcome_pending", g_menuUpgrade ? L"2" : L"1", ini);
        Log("welcome: not now (Smooth Motion is on) - kept for the next start");
    }
    if (ResMenuLearnOn()) ResMenuLearnToggle();
}
#endif
// The Hotkeys thread, every pass: act on the menu's controls, then show it as it is now.
void MenuTick()
{
    LONG ev[7];
    for (int i = 0; i < 7; i++) ev[i] = InterlockedExchange(&g_ghMenuEvents[i], 0);   // HK_MENU .. HK_MENU_BACK
    if (g_menu.pendingDefault) {   // the last pass ended calibration (saved for this car): now the default
        g_menu.pendingDefault = false;
        HotFire(HK_HUD_DEFAULT);
    }
    if (ev[0] % 2) {   // the menu button (twice in one pass: nothing)
        if (g_ghMenuOpen) MenuClose();
        else MenuOpen();
    }
#ifdef GH_MENU_WELCOME
    MenuUpgradeCheck();   // (an update from an older version: the update page, as the welcome below)
    MenuSmoothMotion();
    if (g_menuWelcomeWant && !XrSmoothOn()) {   // when the player drives, for 5 s on end (GH_MENU_WELCOME_READY)
        static ULONGLONG readyFrom;
        static bool told;
        ULONGLONG now = GetTickCount64();
#ifdef GH_MENU_WELCOME_READY
        bool ready = GH_MENU_WELCOME_READY();
#else
        bool ready = true;
#endif
        if (!ready) {
            readyFrom = 0;
            if (!told) Log("welcome: waiting until the player drives"), told = true;
        } else if (!readyFrom) {
            readyFrom = now;
        } else if (now - readyFrom >= 5000) {
            g_menuWelcomeWant = false;
            readyFrom = 0, told = false;
            MenuWelcomeOpen();
        }
    }
#ifdef GH_MENU_LEARN_DONE
    if (!XrSmoothOn() && XrLearnDonePending() && GH_MENU_LEARN_DONE_READY()) {   // learning mode ended: its summary, in this pause
        XrLearnDoneClear();
        if (!g_ghMenuOpen) MenuOpen();
        else if (g_menu.page == MP_HUD || g_menu.page == MP_CAPTURE) MenuLeaveHud();
        MenuGo(MP_W_DONE);
        g_menu.sel[MP_W_DONE] = 0;
        {   // the recommended row first selected
            int n = 0;
            const MenuRow* r = MenuRows(MP_W_DONE, &n);
            for (int i = 0; i < n; i++)
                if (r[i].id == (XrLearnRecHalf() ? MI_DONE_HALF : MI_DONE_FULL)) g_menu.sel[MP_W_DONE] = i;
        }
        Log("learning summary: opened");
    }
#endif
    {   // once: a tip still owed from an earlier game session
        static bool tipRead;
        if (!tipRead) {
            tipRead = true;
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            if (GetPrivateProfileIntW(L"settings", L"hud_tip", 0, ini)) {
                g_hudTipWant = true;
                Log("welcome: HUD tip still to show (from an earlier session)");
            }
        }
    }
    if (!XrSmoothOn() && g_hudTipWant && !g_menuWelcomeWant && !g_ghMenuOpen && !ResMenuLearnOn()
#ifdef GH_MENU_LEARN_DONE
        && !XrLearnDonePending()
#endif
    ) {
        static ULONGLONG tipFrom;
        ULONGLONG now = GetTickCount64();
#ifdef GH_MENU_WELCOME_READY
        bool ready = GH_MENU_WELCOME_READY();
#else
        bool ready = true;
#endif
        if (!ready) {
            tipFrom = 0;
        } else if (!tipFrom) {
            tipFrom = now;
        } else if (now - tipFrom >= 10000) {
            g_hudTipWant = false;
            HudTipSave(false);
            std::string key = MenuKeyText();
            // the buttons on a line of their own, joined by " / " (GrayHorizon 2026-12-16: "F12 or FANATEC Wheel button 8"
            // made line 2 the widest by far, so the toast shrank and crowded)
            std::string keys = key;
            for (size_t at; (at = keys.find(" or ")) != std::string::npos;) keys.replace(at, 4, " / ");
            XrToastFor(12000, "HUD misaligned or panels missing?\nOpen the menu: %s\nthen Adjust HUD > Capture area.", keys.c_str());
            Log("welcome: HUD tip shown (menu button %s)", key.c_str());
        }
    }
    if (g_welcomeRecenter) {   // until the welcome is answered (Enter or Back), left, or the menu closed
        ULONGLONG now = GetTickCount64();
        if (!g_ghMenuOpen || g_menu.page != MP_WELCOME || ev[HK_MENU_ENTER - HK_MENU] || ev[HK_MENU_BACK - HK_MENU]) {
            g_welcomeRecenter = false;
        } else if (now - g_welcomeRecAt >= 3000) {
            if (g_welcomeRecAt) XrRequestRecenter();   // (the first pass: the menu just opened where the view is)
            g_welcomeRecAt = now;
        }
    }
#endif
    if (g_ghMenuOpen) {
        int n;
        const MenuRow* rows = MenuRows(g_menu.page, &n);
        int& sel = g_menu.sel[g_menu.page];
        LONG up = ev[HK_MENU_UP - HK_MENU], down = ev[HK_MENU_DOWN - HK_MENU];
        LONG left = ev[HK_MENU_LEFT - HK_MENU], right = ev[HK_MENU_RIGHT - HK_MENU];
        LONG enter = ev[HK_MENU_ENTER - HK_MENU], back = ev[HK_MENU_BACK - HK_MENU];
#ifdef GH_MENU_PHOTOS
        if (g_menu.arrows == MA_PHOTOS) {   // the 3D photos have the controls (browser and photo); Back in the browser: the menu again
            int r = XrPhotoInput(up, down, left, right, enter, back);
            if (r == 2) g_menu.arrows = MA_NONE, Tone(1000, 25);
            else if (r == 1) Tone(1500, 15);
        } else
#endif
        if (g_menu.arrows) {
            MenuArrows(up, down, left, right);
            if (enter || back) g_menu.arrows = MA_NONE;
        } else if (back) {
            if (g_menu.side || g_menu.page == MP_WELCOME || g_menu.page == MP_W_DONE) {
                MenuClose();
            } else if (MenuCatPage(g_menu.page)) {   // a category's rows: back to the categories
                if (g_menu.page == MP_HUD) MenuLeaveHud();   // (saves the layout for this car, ends calibration)
                g_menu.cat = MenuCatOf(g_menu.page);
                g_menu.side = true;
                Tone(1000, 25);
            } else if (MenuWelcomePage(g_menu.page)) {   // the step before
                g_menu.page = g_menu.page == MP_W_LEARN ? (MenuWFovOk() ? MP_W_FOV : MP_W_UP) : g_menu.page == MP_W_FOV ? MP_W_UP
                            : g_menu.page == MP_W_UP && ResMenuTrimOk() ? MP_W_TRIM : MP_WELCOME;
                Tone(1000, 25);
            } else {
                if (g_menu.page == MP_CAPTURE) {
                    g_menu.page = MP_HUD;
                } else if (g_menu.page == MP_RES) {
                    g_menu.page = MP_VIDEO;
                } else if (g_menu.page == MP_TRIM) {
                    g_menu.page = g_menu.trimBack == MP_LEARN ? MP_LEARN : MP_VIDEO;
                } else if (g_menu.page == MP_LEARN) {
                    g_menu.page = MP_SYS;
                } else if (g_menu.page == MP_HUD) {
                    MenuLeaveHud();
                    g_menu.page = MP_HUDC;
                } else {
                    g_menu.page = MP_MAIN;
                }
                Tone(1000, 25);
            }
        } else if (g_menu.side) {   // the categories: up / down choose one, Enter or right opens it
            int dir = up > down ? -1 : down > up ? 1 : 0;
            if (dir) g_menu.pendingMove = dir;
            ULONGLONG now = GetTickCount64();
            if (g_menu.pendingMove && now - g_menu.lastMove >= 100) {
                g_menu.cat = (g_menu.cat + g_menu.pendingMove + kMenuCats) % kMenuCats;
                g_menu.pendingMove = 0;
                g_menu.lastMove = now;
                Tone(1500, 15);
            }
            if (enter || right) {
                g_menu.page = kMenuCatPage[g_menu.cat];
                g_menu.side = false;
                if (g_menu.page == MP_HUD && !g_calib) {   // HUD: its rows are Adjust HUD's, which runs calibration
                    HotFire(HK_CALIB);
                    g_menu.calibByMenu = true;
                }
                Tone(1300, 20);
            }
        } else {
            // up / down: one row per press; held, one every 100 ms (key repeat comes far faster)
            int dir = up > down ? -1 : down > up ? 1 : 0;
            if (dir) g_menu.pendingMove = dir;
            ULONGLONG now = GetTickCount64();
            if (g_menu.pendingMove && now - g_menu.lastMove >= 100) {
                sel = (sel + g_menu.pendingMove + n) % n;
                g_menu.pendingMove = 0;
                g_menu.lastMove = now;
                Tone(1500, 15);
            }
            for (LONG i = 0; i < left; i++) MenuDo(rows[sel].id, -1);
            for (LONG i = 0; i < right; i++) MenuDo(rows[sel].id, 1);
            if (enter) MenuDo(rows[sel].id, 0);
        }
    }
    MenuShow();
}
