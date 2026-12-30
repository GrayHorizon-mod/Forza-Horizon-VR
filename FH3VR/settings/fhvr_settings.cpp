// GrayHorizon Settings - a settings window for the FH4 / FH5 / FH6 VR mods.
// FH3 (2026-10-28): beside GFSDK_Aftermath_Lib_UWP.x64.dll; FH3 is recognised by its exe (its gh3vr.ini is in the
// package's LocalState, see ghdata.h), and its live status lives in FH3's sandbox namespace (LiveMappingName).
// It sits next to the game (beside xinput1_3.dll) and edits the mod's ini: gh4vr.ini, gh5vr.ini or gh6vr.ini,
// whichever is in its folder. Only the keys whose value was changed here are written (through the Windows ini
// API, so comments and every other line stay as they are). The mods read the ini when the game starts.
//
// The form is pages on tabs: Status (the live status), Picture, Options, Menu, Hotkeys, Data Out and Tools. Under them
// a status line and the buttons (Save, Start Forza Horizon 3, Update). (2026-12-05, GrayHorizon: the live status was a panel
// beside the form, and Tools and Close were buttons - one page wide now.)
//
// Test switches: --ini <file> (edit that file), --save-test (save without a change and exit),
// --set-test (change a few settings, save and exit), --reset-test 1110 (Reset to defaults with those parts, see ghreset.inc).
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <tlhelp32.h>
#include <commctrl.h>
#include <shellapi.h>
#include <deque>
#include <map>
#include <string>
#include <vector>
#include <algorithm>
#include <cmath>
#include "ghupdate.h"
#include <userenv.h>   // FH3: DeriveAppContainerSidFromAppContainerName (OpenLiveMapping)
#pragma comment(lib, "userenv.lib")
#include <aclapi.h>
#include <shobjidl.h>   // FH3 start: IApplicationActivationManager, IShellLinkW
#include <shlobj.h>
#include <commdlg.h>
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "ole32.lib")   // FH3 + OpenXR Toolkit: its registry key opened to FH3's sandbox (GrantToolkitKey)
#include "ghdata.h"
#include "../../FHVRSettings/ghlang.h"   // translations (2026-11-26; the shared copy)
#include "ghruntime.inc"   // the VR runtime line (FH3: always SteamVR, the same file as in the mods)
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>   // FH3's controller names and numbers (WgiLearnPoll)
#pragma comment(lib, "runtimeobject.lib")
#include <uxtheme.h>
#include <shlwapi.h>   // DLLVERSIONINFO (g_classic)
#include <winrt/Windows.Foundation.h>   // the app launcher (OpenSandboxed)
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#pragma comment(lib, "windowsapp.lib")
#include <vssym32.h>
#include <dwmapi.h>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "dinput8.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "uxtheme.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' " \
                        "processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

namespace {

// translations (ghlang.h): Tr for a fixed string, Tf for one with numbers or names in it (printf style; a translation may
// number the arguments, %1$s). N_ marks a string in a table, translated where it is shown. Mk, Combo, Status and the
// notes translate what they are given, so a plain string there needs no Tr.
const wchar_t* Tr(const wchar_t* s) { return GhTrW(s); }
std::wstring Tf(const wchar_t* f, ...)
{
    va_list ap;
    va_start(ap, f);
    std::wstring r = GhVFmtW(f, ap);
    va_end(ap);
    return r;
}

struct Mod {
    const wchar_t* game;      // window title
    const wchar_t* ini;
    const wchar_t* log;
    const wchar_t* stats;
    const wchar_t* exe;       // the game's process
    int perEyeDef;            // per_eye when the ini has no line
    const wchar_t* resDef;    // resolution when the ini has no line
    const wchar_t* canted;    // the value of canted= for the canted mode
    bool panels;              // hud_panels in [settings]
    bool startEarly;          // start_early
    bool trim;                // trim_top / trim_bottom
    bool menu;                // the in-headset menu and its hotkeys
    bool liveMenu;            // the picture settings live in the headset menu: no Picture page, none of them saved here
    bool wheelPad = false;    // the wheel as a gamepad: Drone and Gamepad tabs (FH3 since FH3VR c811610, 2026-12-10)
                              // (FH4/5/6 2026-12-04; FH3 2026-12-05, GrayHorizon - its menu has the same rows)
};
const Mod kMods[] = {
    // FH3: the FH4 mod's settings (the port is FH4's code)
    {L"Forza Horizon 3", L"gh3vr.ini", L"gh3vr.log", L"gh3vr_stats.txt", L"forza_x64_release_final.exe", 0, L"auto", L"1", true, false, true, true, true, true},
    {L"Forza Horizon 4", L"gh4vr.ini", L"gh4vr.log", L"gh4vr_stats.txt", L"ForzaHorizon4.exe", 0, L"auto", L"1", true, false, true, true, true},
    {L"Forza Horizon 5", L"gh5vr.ini", L"gh5vr.log", L"gh5vr_stats.txt", L"ForzaHorizon5.exe", 1, L"off", L"2", true, true, true, true, true},
    {L"Forza Horizon 6", L"gh6vr.ini", L"gh6vr.log", L"gh6vr_stats.txt", L"ForzaHorizon6.exe", 1, L"off", L"1", true, true, true, true, true},
};
const Mod* g_mod;
std::wstring g_dir, g_ini, g_data;   // game folder, settings file, data folder (see main)
std::wstring g_self;           // this program, as it was started
// FH3 from the Microsoft Store: this program sits beside the GrayHorizon launcher ("GrayHorizon FH3.exe"), in a folder of
// the player's own - the game folder can't be written. The Start button runs the launcher.
const wchar_t kFh3Launcher[] = L"GrayHorizon FH3.exe";
bool g_launcher;
bool g_fh3Here;     // FH3 with the mod in its own folder (this program beside forza_x64_release_final.exe + gfsdk_orig.dll)
bool g_autoStart;   // --start
// The launcher's folder with GrayHorizon FH3.exe gone (2026-11-29: Microsoft Defender quarantines it as
// Trojan:Win32/Bearfoos.A!ml, a false alarm). The Start button used to vanish without a word; now it stays and explains.
bool g_launcherMissing;
bool InSandbox();
// FH3 starts from this window: say so where the player is told to run the game once (2026-11-29: a player started it
// from the Start menu - without the mod - again and again, and "Run the game once" never went away)
bool StartsHere() { return (g_launcher || g_fh3Here || g_launcherMissing) && !InSandbox(); }

// withPrev: a second box on the row above. inMenu: a setting the in-headset menu changes - no hotkey where the mod has the menu
// pad: a row of the Drone / Gamepad tabs (controller buttons only)
struct HotRow { const wchar_t* key; const wchar_t* def; const wchar_t* label; bool withPrev = false; bool inMenu = false; bool pad = false; };
const HotRow kHot[] = {
    {L"vr_toggle", L"F8", N_(L"VR on / off")},
    {L"recenter", L"Ctrl+Space", N_(L"Recenter")},
    {L"flat_view", L"F2", N_(L"Flat view on / off"), false, true},
    {L"console", L"F9", N_(L"Status window show / hide")},
    {L"seat_forward", L"Ctrl+Up", N_(L"Seat forward 1 cm")},   // (a row each since the pills, 2026-12-10)
    {L"seat_back", L"Ctrl+Down", N_(L"Seat back 1 cm"), true},
    {L"seat_up", L"Ctrl+PgUp", N_(L"Seat up 1 cm")},
    {L"seat_down", L"Ctrl+PgDn", N_(L"Seat down 1 cm"), true},
    {L"foveated", L"F10", N_(L"Foveated rendering: next level"), false, true},
    {L"anti_aliasing", L"Ctrl+Shift+F12", N_(L"Temporal anti-aliasing on / off"), false, true},
    {L"taa_sharper", L"Ctrl+Shift+PgUp", N_(L"Sharpening +0.1"), false, true},
    {L"taa_softer", L"Ctrl+Shift+PgDn", N_(L"Sharpening -0.1"), true, true},
    {L"panels", L"F11", N_(L"HUD: speedometer on / off")},
    {L"hide_hud", L"", N_(L"HUD: hide all / show again")},   // (also in the headset menu, 2026-11-14)
    {L"calibration", L"F7", N_(L"HUD calibration on / off"), false, true},
    {L"hud_save_default", L"Ctrl+Shift+F3", N_(L"HUD: save this layout as the default"), false, true},
    {L"fps", L"F5", N_(L"Frame rate readout in the headset")},
    {L"performance", L"F6", N_(L"Performance display in the headset")},
    {L"frame_capture", L"F4", N_(L"Capture (diagnostics)")},
    {L"screenshot", L"F3", N_(L"Screenshot (Pictures\\GrayHorizon)")},
    // the in-headset menu (all three mods since 2026-10-20): its controls only act, and only stop reaching the game, while it is open
    {L"menu", L"F12", N_(L"Menu in the headset")},
    {L"menu_up", L"Up, XInput:HatUp", N_(L"Menu: up / down")},
    {L"menu_down", L"Down, XInput:HatDown", N_(L"Menu: down"), true},
    {L"menu_left", L"Left, XInput:HatLeft", N_(L"Menu: left / right")},
    {L"menu_right", L"Right, XInput:HatRight", N_(L"Menu: right"), true},
    {L"menu_enter", L"Enter, XInput:B1", N_(L"Menu: enter / back")},
    {L"menu_back", L"Esc, XInput:B2", N_(L"Menu: back"), true},
    // the wheel as a gamepad (FH6, 2026-12-10): a controller button bound here becomes that pad button
    // ... and its moves (2026-12-10 later): act, and are hidden from the game, only while a mode is up; empty = the wheel's own
    {L"mode_up", L"", N_(L"Look up"), false, false, true},
    {L"mode_down", L"", N_(L"Look down"), false, false, true},
    {L"mode_left", L"", N_(L"Move left"), false, false, true},
    {L"mode_right", L"", N_(L"Move right"), false, false, true},
    {L"mode_rise", L"", N_(L"Move up"), false, false, true},
    {L"mode_lower", L"", N_(L"Move down"), false, false, true},
    {L"mode_hide_ui", L"", N_(L"Hide user interface"), false, false, true},   // (View; FH6VR 1fcab1d)
    {L"mode_lb", L"", N_(L"Reset cosmetic damage (photo mode)"), false, false, true},   // (LB)
    {L"mode_rb", L"", N_(L"Turbo / Stabilize (drone), Quickshot (photo mode)"), false, false, true},   // (RB)
    {L"pad_a", L"", N_(L"A"), false, false, true},
    {L"pad_b", L"", N_(L"B"), false, false, true},
    {L"pad_x", L"", N_(L"X"), false, false, true},
    {L"pad_y", L"", N_(L"Y"), false, false, true},
    {L"pad_lb", L"", N_(L"Left Bumper"), false, false, true},
    {L"pad_rb", L"", N_(L"Right Bumper"), false, false, true},
    {L"pad_lt", L"", N_(L"Left Trigger"), false, false, true},
    {L"pad_rt", L"", N_(L"Right Trigger"), false, false, true},
    {L"pad_back", L"", N_(L"View"), false, false, true},
    {L"pad_start", L"", N_(L"Menu"), false, false, true},
    {L"pad_ls", L"", N_(L"Left Stick"), false, false, true},
    {L"pad_rs", L"", N_(L"Right Stick"), false, false, true},
    {L"pad_up", L"", N_(L"D-pad Up"), false, false, true},   // (2026-12-21)
    {L"pad_down", L"", N_(L"D-pad Down"), false, false, true},
    {L"pad_left", L"", N_(L"D-pad Left"), false, false, true},
    {L"pad_right", L"", N_(L"D-pad Right"), false, false, true},
};
const int kHotN = int(sizeof(kHot) / sizeof(kHot[0]));

// picture: on the Picture page's "Frame timing" row instead of the Options page (GrayHorizon, 2026-10-24)
// (each had a hint for the hint line, gone 2026-10-24: the Options page needs none, and the Picture page's two have a note)
struct Check { const wchar_t* key; int def; const wchar_t* label; bool picture = false; bool pad = false; };   // (pad: the Drone tab)
const Check kChecks[] = {
    {L"vr", 1, N_(L"Enable GrayHorizon")},
    {L"auto_start", 1, N_(L"VR enabled on startup")},
    // (stable_camera's box went 2026-12-05, GrayHorizon: always on; an ini line still turns it off)
    {L"half_rate", 0, N_(L"Half rate"), true},
    {L"frame_gen", 1, N_(L"Frame generation"), true},   // (2026-11-20: the warp at half rate; grayed out at full rate)
    {L"console", 1, N_(L"Open this window when the game starts")},
    {L"safe_mode", 0, N_(L"Safe mode")},
    // (screenshot_sbs's box went 2026-12-11, GrayHorizon: "flat screenshots suck" - the mods always take both eyes now)
    {L"openxr_toolkit", 1, N_(L"Allow OpenXR Toolkit")},   // (2026-11-14: the mod keeps it working)
    // (hidden 2026-11-26 while the Game Pass install was not worked out; back 2026-11-28 with the Set up ReShade button beside it)
    {L"reshade", 0, N_(L"ReShade effects in VR")},   // (2026-11-17, ghreshade.inc)
    {L"dataout_start", 0, N_(L"Start FH3 Data Out with the game")},   // (2026-11-15: started with FH3 from here)
    // (end_thread box: not in FH3 - FH3 always runs on SteamVR, where end_thread is off anyway)
    {L"update_check", 1, N_(L"Look for updates on GitHub")},
    {L"wheel_pad", 0, N_(L"Use the wheel in the drone, photo mode and Forzavista"), false, true},   // (2026-12-10)
};
const int kCheckN = int(sizeof(kChecks) / sizeof(kChecks[0]));

enum {
    ID_RES = 100, ID_SIZE, ID_SIZETXT, ID_EYE, ID_AA, ID_SCALE, ID_FOV, ID_STATUS, ID_SAVE, ID_OPENINI, ID_OPENLOG,
    ID_OPENSTATS, ID_CLOSE, ID_TRIMT, ID_TRIMB, ID_HS, ID_HSNAME, ID_UPDATE, ID_TUNE, ID_TUNETXT, ID_SCALETXT, ID_RESET, ID_RST_SET, ID_RST_SEAT, ID_RST_HUD, ID_RST_LEARN, ID_TABS = 140, ID_NOTE = 141, ID_TRIMLEAD = 142, ID_START = 143,
    ID_TRIMI = 150, ID_TRIMO = 151,   // side trim: trim_inner (nose side) / trim_outer
    ID_LANG = 160,                    // the language (2026-11-26)
    ID_RESTORE = 178,                 // Restore a backup (2026-12-13, ghreset.inc)
    ID_RSSETUP = 170,                 // Set up ReShade (2026-11-28, ghrssetup.inc)
    ID_TOOL0 = 190,                   // the Tools page's buttons, ten (2026-12-05, ghsupport.inc)
    ID_BIND0 = 600,                   // the hotkeys' rows of pills, one per kHot entry (2026-12-10, ghbind.inc)
    ID_CHECK0 = 200, ID_HOT0 = 300,
    ID_DO_PATH = 400, ID_DO_BROWSE = 401, ID_DO_DEST0 = 402, ID_DO_RATE = 405, ID_DO_OXRMC = 406, ID_DO_SCREEN = 407, ID_DO_PRECISE = 408,
};

enum { PG_PICTURE = 0, PG_OPTIONS, PG_MENU, PG_CONTROLS, PG_DATAOUT, PG_STATUS, PG_TOOLS, PG_PAD, PG_DRONE };   // (Data Out: FH3 only)
std::vector<int> g_tabPage;   // the page of each tab (no Menu tab for a mod without the headset menu)

HWND g_wnd;
HINSTANCE g_inst;
HFONT g_font, g_small, g_bold, g_kpi;
int g_dpi = 96;
bool g_rebuilding;      // controls being refilled after a resize: their change notices are not the player's
int g_dragDpi;          // the scale the window is being dragged to, 0 when not dragging
int g_layoutH;          // the layout's height in points (Build's answer at the current scale)
void RebuildAt(int dpi);
void OnSizing(WPARAM edge, RECT* r);
void ScaleSave();
struct Placed { HWND w; int page; };
std::vector<Placed> g_placed;
// The Picture page's rows, laid out again whenever a choice hides or shows one (LayoutPicture): the rows below close up.
enum { RW_ALWAYS, RW_CHOSEN, RW_SIZETXT, RW_UPSCALER, RW_CANTED };   // shown: always / a size chosen with the slider / any size /
                                                                    // DLSS or FSR / always, greyed out unless canted
struct PicRow { std::vector<std::pair<HWND, int>> ctl; int h, when; };   // ctl: a control and its top in the row (pixels)
std::vector<PicRow> g_picRows;
int g_picY0;   // the first row's top
int g_page = PG_PICTURE;
bool g_hasFsr;

std::wstring g_sugSeen;   // [suggest] as last read (the mod rewrites it while you drive): Automatic's size line follows it
int g_fullW, g_fullH;   // the headset's 100% size in the per-eye mode chosen ([full_sizes], written by the mod in VR); 0 = not known yet
int g_keepW, g_keepH;   // the size the ini had: kept as it is until the slider or the per-eye mode is changed
int g_keepPct, g_keepEye, g_keepHalf;   // where the slider, the per-eye mode and half rate were when the size was loaded
const wchar_t kDelete[] = L"\x02";   // Collect: this key is taken out of the ini

int S(int v) { return MulDiv(v, g_dpi, 96); }

std::wstring Get(const wchar_t* sec, const wchar_t* key, const wchar_t* def)
{
    wchar_t b[512];
    GetPrivateProfileStringW(sec, key, def, b, 512, g_ini.c_str());
    std::wstring s = b;
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}
int GetInt(const wchar_t* key, int def) { return int(GetPrivateProfileIntW(L"settings", key, def, g_ini.c_str())); }

// ---- settings per headset: [headset_<id>] in the ini, else [settings] (as the mods read them)
std::wstring g_headset;                 // the headset chosen in the drop-down (its FOV fingerprint)
std::wstring g_headsetLast;             // the one connected last ([settings] headset)
std::vector<std::wstring> g_hsIds;      // the drop-down's entries
std::wstring HsSec() { return g_headset.empty() ? std::wstring(L"settings") : L"headset_" + g_headset; }
std::wstring HsGet(const wchar_t* key, const wchar_t* def)
{
    if (!g_headset.empty()) {
        std::wstring v = Get(HsSec().c_str(), key, L"");
        if (!v.empty()) return v;
    }
    return Get(L"settings", key, def);
}

// Dark theme (GrayHorizon, 2026-10-24: the black live panel stood out on a light window). Windows has dark styles for
// buttons, edits and drop-downs (SetWindowTheme below); labels, edits and lists take their colours from
// WM_CTLCOLOR*, and the two that ignore those, checkbox text and the tab strip, are drawn here (CheckDraw, TabProc).
// (2026-12-10, GrayHorizon's mockup: a navy-tinted dark and a brighter blue; it was neutral grey, 32/45/228)
const COLORREF kBg = RGB(19, 24, 31), kField = RGB(30, 37, 47), kFg = RGB(232, 236, 242), kDimFg = RGB(142, 152, 168),
               kNoteFg = RGB(176, 186, 200), kAccent = RGB(64, 156, 255), kTrimLead = RGB(225, 175, 85);
HBRUSH g_bgBrush, g_fieldBrush;
// Started by FH3's mod, this program runs in FH3's app sandbox, where Windows applies no visual styles (2026-10-28:
// classic white buttons and drop-downs there, dark ones when started from Explorer). Then push buttons and drop-downs
// are owner-drawn in the dark colours (DrawOwned); with styles available nothing changes.
bool g_classic;

HFONT FitFont(const wchar_t* text, int avail, HFONT f);
HWND Mk(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, HFONT f = nullptr)
{
    text = GhTrW(text);
    if (text && *text && !f) {   // (translations, 2026-11-26) one line that would be cut off: the smaller font
        DWORD bt = style & BS_TYPEMASK;
        if (!lstrcmpiW(cls, L"STATIC") && h <= 20) f = FitFont(text, w, nullptr);
        else if (!lstrcmpiW(cls, L"BUTTON") && (bt == BS_PUSHBUTTON || bt == BS_DEFPUSHBUTTON)) f = FitFont(text, w - 12, nullptr);
        else if (!lstrcmpiW(cls, L"BUTTON") && bt == BS_AUTOCHECKBOX) f = FitFont(text, w - 22, nullptr);
    }
    DWORD ex = !lstrcmpiW(cls, L"EDIT") ? WS_EX_CLIENTEDGE : 0;
    if (g_classic && !lstrcmpiW(cls, L"BUTTON") && ((style & BS_TYPEMASK) == BS_PUSHBUTTON || (style & BS_TYPEMASK) == BS_DEFPUSHBUTTON))
        style = (style & ~BS_TYPEMASK) | BS_OWNERDRAW;
    if (g_classic && !lstrcmpiW(cls, L"COMBOBOX")) style |= CBS_OWNERDRAWFIXED | CBS_HASSTRINGS;
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style, S(x), S(y), S(w), S(h), g_wnd, HMENU(INT_PTR(id)), g_inst, nullptr);
    SendMessageW(c, WM_SETFONT, WPARAM(f ? f : g_font), TRUE);
    if (!lstrcmpiW(cls, L"BUTTON")) SetWindowTheme(c, L"DarkMode_Explorer", nullptr);
    else if (!lstrcmpiW(cls, L"EDIT") || !lstrcmpiW(cls, L"COMBOBOX")) SetWindowTheme(c, L"DarkMode_CFD", nullptr);
    return c;
}

// g_classic: an owner-drawn push button or drop-down entry (the closed drop-down's face included)
void DrawOwned(const DRAWITEMSTRUCT* d)
{
    bool off = (d->itemState & ODS_DISABLED) != 0, sel = (d->itemState & ODS_SELECTED) != 0;
    HDC dc = d->hDC;
    RECT rc = d->rcItem;
    wchar_t t[256] = L"";
    if (d->CtlType == ODT_BUTTON) {
        GetWindowTextW(d->hwndItem, t, 256);
        HBRUSH fill = CreateSolidBrush(sel ? RGB(70, 70, 70) : RGB(51, 51, 51));
        FillRect(dc, &rc, fill);
        DeleteObject(fill);
        HBRUSH edge = CreateSolidBrush((d->itemState & ODS_FOCUS) ? kAccent : RGB(96, 96, 96));
        FrameRect(dc, &rc, edge);
        DeleteObject(edge);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, off ? kDimFg : kFg);
        HGDIOBJ of = SelectObject(dc, HFONT(SendMessageW(d->hwndItem, WM_GETFONT, 0, 0)));
        DrawTextW(dc, t, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, of);
        return;
    }
    if (d->CtlType != ODT_COMBOBOX) return;
    if (d->itemID != UINT(-1)) SendMessageW(d->hwndItem, CB_GETLBTEXT, d->itemID, LPARAM(t));
    bool face = (d->itemState & ODS_COMBOBOXEDIT) != 0;
    COLORREF bg = sel && !face ? RGB(38, 79, 120) : kField;
    HBRUSH fill = CreateSolidBrush(bg);
    FillRect(dc, &rc, fill);
    DeleteObject(fill);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, off ? kDimFg : kFg);
    RECT tr = rc;
    tr.left += S(4);
    DrawTextW(dc, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (face && (d->itemState & ODS_FOCUS) && !(d->itemState & ODS_NOFOCUSRECT)) DrawFocusRect(dc, &rc);
}

HBRUSH GhBackBrush(HWND c);   // (ghlook.inc: a card's colour or the window's)
// a checkbox's own text stays black on any theme: the box is drawn with the (dark) theme and the text here
LRESULT CheckDraw(NMCUSTOMDRAW* cd)
{
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND b = cd->hdr.hwndFrom;
    bool on = SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED, off = !IsWindowEnabled(b), hot = (cd->uItemState & CDIS_HOT) != 0,
         down = (cd->uItemState & CDIS_SELECTED) != 0;
    int st = off ? (on ? CBS_CHECKEDDISABLED : CBS_UNCHECKEDDISABLED) : down ? (on ? CBS_CHECKEDPRESSED : CBS_UNCHECKEDPRESSED)
             : hot ? (on ? CBS_CHECKEDHOT : CBS_UNCHECKEDHOT) : (on ? CBS_CHECKEDNORMAL : CBS_UNCHECKEDNORMAL);
    RECT rc = cd->rc;
    FillRect(cd->hdc, &rc, GhBackBrush(b));   // (on a card: its colour)
    SIZE sz{S(13), S(13)};
    HTHEME th = OpenThemeData(b, L"Button");
    if (th) GetThemePartSize(th, cd->hdc, BP_CHECKBOX, st, nullptr, TS_DRAW, &sz);
    RECT box{rc.left, (rc.top + rc.bottom - sz.cy) / 2, rc.left + sz.cx, (rc.top + rc.bottom - sz.cy) / 2 + sz.cy};
    if (th) {
        DrawThemeBackground(th, cd->hdc, BP_CHECKBOX, st, &box, nullptr);
        CloseThemeData(th);
    } else {
        DrawFrameControl(cd->hdc, &box, DFC_BUTTON, DFCS_BUTTONCHECK | (on ? DFCS_CHECKED : 0) | (off ? DFCS_INACTIVE : 0));
    }
    wchar_t t[256];
    GetWindowTextW(b, t, 256);
    HGDIOBJ of = SelectObject(cd->hdc, HFONT(SendMessageW(b, WM_GETFONT, 0, 0)));
    SetBkMode(cd->hdc, TRANSPARENT);
    SetTextColor(cd->hdc, off ? kDimFg : kFg);
    RECT tr{box.right + S(6), rc.top, rc.right, rc.bottom};
    DrawTextW(cd->hdc, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (cd->uItemState & CDIS_FOCUS) {
        RECT fr = tr;
        DrawTextW(cd->hdc, t, -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
        fr.top = rc.top + 1, fr.bottom = rc.bottom - 1, fr.left -= 1, fr.right += 2;
        DrawFocusRect(cd->hdc, &fr);
    }
    SelectObject(cd->hdc, of);
    return CDRF_SKIPDEFAULT;
}

// the tab strip, the buttons and the footer bar are drawn by ghlook.inc (2026-12-10); each page's and button's icon here
LRESULT CALLBACK TabProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR);
void GhTabsFit(HWND tab, int widthPt, int heightPt);
int GhFooterCreate(int y, int widthPt, bool withUpdate);
void GhFooterLaunch(int id, const wchar_t* text);   // (ghlook.inc)
void GhFooterLaunched();
LRESULT GhSwitchDraw(NMCUSTOMDRAW* cd);
struct BindRowDef { int hot; std::wstring caption; };   // (ghbind.inc: the hotkeys as pills, a box per action)
HWND GhBindList(const std::vector<BindRowDef>& rows, int x, int y, int w, int h, int labelW, int page);
int GhBindListNatural(HWND c);
void GhBindListSize(HWND c, int hPt);
int GhBindCapturingHot();
void GhBindPadOnly(HWND list);   // (ghbind.inc: controller buttons only)
void DroneEnable();
size_t GhCardCount();   // (ghlook.inc)
int GhCardSetBottom(size_t idx, int y);
HFONT GhBoldOf(HFONT f);   // (ghlook.inc)
const wchar_t* GhRichClass();   // (ghlook.inc: a note with **bold** parts)
int GhRichHeight(const wchar_t* t, int nw, HFONT f);
void GhBindsClear();
void GhBindsRefresh();
void GhBindCancel();
bool GhBindDeliver(const std::wstring& b);
void GhFooterTick();
void GhCaptionColour(HWND w);
HBRUSH GhBackBrush(HWND c);
int GhCardBegin(int page, int x, int y, int w, wchar_t glyph, const wchar_t* title, const wchar_t* desc);
int GhCardEnd(int y);
void GhCardsClear();
void GhCardsPaint(HDC dc);
wchar_t PageGlyph(int page)
{
    switch (page) {
    case PG_STATUS: return 0xE9D9;     // a pulse
    case PG_PICTURE: return 0xE91B;
    case PG_OPTIONS: return 0xE713;    // gear
    case PG_MENU: return 0xE8FD;       // list
    case PG_CONTROLS: return 0xE765;   // keyboard
    case PG_TOOLS: return 0xE90F;      // wrench
    case PG_PAD: return 0xE7FC;        // a game controller
    case PG_DRONE: return wchar_t(1);  // a quadcopter, drawn (ghlook.inc kGlyphDrone)
    case PG_DATAOUT: return 0xEC05;    // antenna
    }
    return 0;
}
wchar_t ButtonGlyphOwn(int id)
{
    switch (id) {
    case ID_START: return 0xE768;      // Start Forza Horizon 3 (play)
    case ID_DO_BROWSE: return 0xE838;  // Data Out: Browse (open folder)
    case ID_OPENSTATS: return 0xE9D2;   // a chart: the performance summary (Status page)
    case -1: break;
    }
    return 0;
}
HWND Label(const wchar_t* t, int x, int y, int w) { return Mk(L"STATIC", t, SS_LEFT | SS_ENDELLIPSIS, x, y + 3, w, 18, -1); }
// the font for words that must fit in avail points: g_font, or g_small when g_font is too wide (f: given = kept)
HFONT FitFont(const wchar_t* text, int avail, HFONT f)
{
    if (f || !text || !*text || !g_small) return f;
    HDC dc = GetDC(g_wnd);
    HGDIOBJ of = SelectObject(dc, g_font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &sz);
    SelectObject(dc, of);
    ReleaseDC(g_wnd, dc);
    return sz.cx > S(avail) ? g_small : nullptr;
}
// a button just wide enough for its words (at least minW points)
int BtnW(const wchar_t* text, int minW)
{
    HDC dc = GetDC(g_wnd);
    HGDIOBJ of = SelectObject(dc, g_font);
    SIZE sz{};
    const wchar_t* t = GhTrW(text);
    GetTextExtentPoint32W(dc, t, lstrlenW(t), &sz);
    SelectObject(dc, of);
    ReleaseDC(g_wnd, dc);
    int w = MulDiv(sz.cx, 96, g_dpi) + 24 + 26;   // (+26: the icon before the words, ghlook.inc, 2026-12-10)
    return w > minW ? w : minW;
}
HWND Place(HWND w, int page) { g_placed.push_back({w, page}); return w; }
HWND Combo(int id, int x, int y, int w, std::initializer_list<const wchar_t*> items)
{
    HWND c = Mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, x, y, w, 240, id);
    for (auto* i : items) SendMessageW(c, CB_ADDSTRING, 0, LPARAM(GhTrW(i)));
    return c;
}
int Sel(int id) { return int(SendDlgItemMessageW(g_wnd, id, CB_GETCURSEL, 0, 0)); }
void SetSel(int id, int i) { SendDlgItemMessageW(g_wnd, id, CB_SETCURSEL, WPARAM(i), 0); }
std::wstring Text(int id)
{
    wchar_t b[512];
    GetDlgItemTextW(g_wnd, id, b, 512);
    std::wstring s = b;
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}
// The line at the bottom. 2026-12-11, GrayHorizon: it went stale ("Saved ..." with the game running again, "Starting ..." for
// good), so GhFooterTick (ghlook.inc) clears it when the game starts or stops, and after 30 s unless StatusKeep wrote it.
ULONGLONG g_statusMs;     // when it was written (0: empty, or the idle line GhFooterTick keeps)
bool g_statusKeep;        // ... by StatusKeep: no time limit (still cleared when the game starts or stops)
int g_statusGame = -1;    // whether the game ran when it was written (-1: the next tick looks)
void Status(const wchar_t* t)
{
    SetDlgItemTextW(g_wnd, ID_STATUS, GhTrW(t));
    g_statusMs = *t ? GetTickCount64() : 0, g_statusKeep = false, g_statusGame = -1;
}
void StatusKeep(const wchar_t* t) { Status(t); g_statusKeep = true; }

bool GameRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok && !found; ok = Process32NextW(snap, &pe)) found = !lstrcmpiW(pe.szExeFile, g_mod->exe);
    CloseHandle(snap);
    return found;
}

// ---- hotkey text, the same grammar as the mods' ParseCombo
const wchar_t* kKeyNames[] = {L"Space", L"Tab", L"Enter", L"Backspace", L"Insert", L"Ins", L"Delete", L"Del", L"Home", L"End", L"PgUp",
                              L"PageUp", L"PgDn", L"PageDown", L"Up", L"Down", L"Left", L"Right", L"Pause", L"ScrollLock", L"Minus",
                              L"Equals", L"NumPlus", L"NumMinus", L"NumMul", L"NumDiv", L"NumDot", L"Esc", L"Escape"};
std::wstring Trim(std::wstring s)
{
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    while (!s.empty() && iswspace(s.front())) s.erase(s.begin());
    return s;
}
bool ComboOk(const std::wstring& s)
{
    bool key = false;
    size_t pos = 0;
    for (;;) {
        size_t plus = s.find(L'+', pos);
        std::wstring p = Trim(s.substr(pos, plus == std::wstring::npos ? std::wstring::npos : plus - pos));
        if (p.empty() || key) return false;
        if (!lstrcmpiW(p.c_str(), L"Ctrl") || !lstrcmpiW(p.c_str(), L"Control") || !lstrcmpiW(p.c_str(), L"Shift") || !lstrcmpiW(p.c_str(), L"Alt")) {
        } else {
            int n = 0;
            if ((p[0] == L'F' || p[0] == L'f') && p.size() >= 2 && p.size() <= 3 && swscanf_s(p.c_str() + 1, L"%d", &n) == 1 && n >= 1 && n <= 24) key = true;
            else if (p.size() == 1 && p[0] < 128 && isalnum(int(p[0]))) key = true;
            else if (p.size() == 4 && !_wcsnicmp(p.c_str(), L"Num", 3) && p[3] >= L'0' && p[3] <= L'9') key = true;
            else
                for (auto* k : kKeyNames)
                    if (!lstrcmpiW(p.c_str(), k)) key = true;
            if (!key) return false;
        }
        if (plus == std::wstring::npos) break;
        pos = plus + 1;
    }
    return key;
}
// a joystick button, the grammar of the mods' ParseJoy (ghjoy.inc): "<controller name>:B<1-128>" or ":HatUp" ...
bool JoyOk(const std::wstring& s)
{
    size_t colon = s.rfind(L':');
    if (colon == std::wstring::npos || Trim(s.substr(0, colon)).empty()) return false;
    std::wstring w = Trim(s.substr(colon + 1));
    int n = 0;
    if (w.size() >= 2 && (w[0] == L'B' || w[0] == L'b') && swscanf_s(w.c_str() + 1, L"%d", &n) == 1 && n >= 1 && n <= 128 &&
        std::to_wstring(n) == w.substr(1))
        return true;
    for (auto* h : {L"HatUp", L"HatRight", L"HatDown", L"HatLeft"})
        if (!lstrcmpiW(w.c_str(), h)) return true;
    return false;
}
bool HotkeyOk(const std::wstring& all)
{
    size_t pos = 0;
    for (;;) {
        size_t comma = all.find(L',', pos);
        std::wstring one = Trim(all.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos));
        if (!one.empty() && lstrcmpiW(one.c_str(), L"none") && !ComboOk(one) && !JoyOk(one)) return false;
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
    return true;
}

// ---- joystick buttons into the hotkey boxes: while a box has the focus, a button pressed on any game controller
// is added to it as "<controller name>:B<n>" (a hat: ":HatUp" ...), which the mods read with ghjoy.inc
struct JoyData { DWORD pov; BYTE btn[128]; };   // the buttons and the first hat, as in ghjoy.inc
DIOBJECTDATAFORMAT g_joyObjs[129];
DIDATAFORMAT g_joyFormat;
struct LearnDev {
    IDirectInputDevice8W* d;
    GUID inst;
    std::wstring name;
    JoyData last;
    bool primed;   // last holds a reading: a button already down when the box got the focus does not count
};
IDirectInput8W* g_di;
std::vector<LearnDev> g_learn;
ULONGLONG g_learnEnum;
bool g_learnHot;   // a hotkey box had the focus at the last poll

BOOL CALLBACK LearnEnum(LPCDIDEVICEINSTANCEW di, LPVOID)
{
    for (auto& l : g_learn)
        if (IsEqualGUID(l.inst, di->guidInstance)) return DIENUM_CONTINUE;
    LearnDev l = {};
    l.inst = di->guidInstance;
    l.name = di->tszProductName;
    l.name = Trim(l.name.substr(0, l.name.find(L',')));   // a comma separates hotkeys; the mods match a part of the name
    if (l.name.empty() || FAILED(g_di->CreateDevice(di->guidInstance, &l.d, nullptr))) return DIENUM_CONTINUE;
    if (FAILED(l.d->SetDataFormat(&g_joyFormat)) || FAILED(l.d->SetCooperativeLevel(g_wnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE))) {
        l.d->Release();
        return DIENUM_CONTINUE;
    }
    l.d->Acquire();
    g_learn.push_back(l);
    return DIENUM_CONTINUE;
}

void LearnAdd(int id, const std::wstring& bind)
{
    if (GhBindDeliver(bind)) return;   // (the pill waiting for it, ghbind.inc)
    std::wstring t = Text(id);
    size_t pos = 0;
    for (;;) {   // already in the box: nothing to do
        size_t comma = t.find(L',', pos);
        if (!lstrcmpiW(Trim(t.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos)).c_str(), bind.c_str())) return;
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
    t = t.empty() || !lstrcmpiW(t.c_str(), L"none") ? bind : t + L", " + bind;
    SetDlgItemTextW(g_wnd, id, t.c_str());
    SendDlgItemMessageW(g_wnd, id, EM_SETSEL, t.size(), t.size());
    Status(Tf(L"Added %s - Save to keep it.", bind.c_str()).c_str());
}

// FH3: its mod reads controllers through Windows.Gaming.Input (DirectInput sees none inside FH3's sandbox), which names
// and numbers them its own way ("Fanatec ClubSport Wheel V2.5", not DirectInput's "FANATEC Wheel"). So for FH3 the
// buttons are learnt the same way, and the box gets exactly what the mod will see: a wheel / button box's button n is
// its reading's button n-1 and the first switch is the hat; an Xbox pad is read as a Gamepad, in DirectInput's
// numbering (ghjoy.inc JoyXInputBit: B1-B4 A B X Y, B5 B6 the bumpers, B7 View, B8 Menu, B9 B10 the stick clicks).
namespace wgi = ABI::Windows::Gaming::Input;
bool IsFh3();
struct WLearn {
    IUnknown* id;   // the controller's identity (Windows keeps one object per controller)
    wgi::IRawGameController* rc;
    wgi::IGamepad* pad;
    std::wstring name;
    std::vector<boolean> b, last;
    std::vector<wgi::GameControllerSwitchPosition> sw;
    std::vector<DOUBLE> ax;
    int lastHat;
    UINT32 lastPad;
    bool primed;
};
std::vector<WLearn> g_wlearn;

void* WgiFactory(const wchar_t* name, REFIID iid)
{
    static bool ro;
    if (!ro) ro = true, RoInitialize(RO_INIT_SINGLETHREADED);   // (already initialised some other way: fine)
    HSTRING cls = nullptr;
    void* f = nullptr;
    WindowsCreateString(name, UINT32(wcslen(name)), &cls);
    if (FAILED(RoGetActivationFactory(cls, iid, &f))) f = nullptr;
    WindowsDeleteString(cls);
    return f;
}

void WgiLearnEnum()
{
    static auto rs = static_cast<wgi::IRawGameControllerStatics*>(
        WgiFactory(RuntimeClass_Windows_Gaming_Input_RawGameController, __uuidof(wgi::IRawGameControllerStatics)));
    static auto gs2 = static_cast<wgi::IGamepadStatics2*>(
        WgiFactory(RuntimeClass_Windows_Gaming_Input_Gamepad, __uuidof(wgi::IGamepadStatics2)));
    ABI::Windows::Foundation::Collections::IVectorView<wgi::RawGameController*>* list = nullptr;
    if (!rs || FAILED(rs->get_RawGameControllers(&list)) || !list) return;
    unsigned count = 0;
    list->get_Size(&count);
    for (unsigned i = 0; i < count; i++) {
        wgi::IRawGameController* c = nullptr;
        IUnknown* id = nullptr;
        if (FAILED(list->GetAt(i, &c)) || !c) continue;
        c->QueryInterface(IID_PPV_ARGS(&id));
        bool have = false;
        for (auto& w : g_wlearn) have = have || w.id == id;
        if (have) {
            if (id) id->Release();
            c->Release();
            continue;
        }
        WLearn w = {};
        w.id = id;
        w.rc = c;
        wgi::IRawGameController2* c2 = nullptr;
        if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c2))) && c2) {
            HSTRING h = nullptr;
            if (SUCCEEDED(c2->get_DisplayName(&h)) && h) {
                UINT32 n = 0;
                const wchar_t* t = WindowsGetStringRawBuffer(h, &n);
                w.name.assign(t, n);
                WindowsDeleteString(h);
            }
            c2->Release();
        }
        wgi::IGameController* gc = nullptr;
        if (gs2 && SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&gc))) && gc) {
            gs2->FromGameController(gc, &w.pad);
            gc->Release();
        }
        w.name = Trim(w.name.substr(0, w.name.find(L',')));   // a comma separates hotkeys
        if (w.name.empty()) w.name = w.pad ? L"Xbox controller" : L"game controller";
        INT32 nb = 0, ns = 0, na = 0;
        c->get_ButtonCount(&nb);
        c->get_SwitchCount(&ns);
        c->get_AxisCount(&na);
        w.b.resize(size_t(nb > 0 ? nb : 0));
        w.sw.resize(size_t(ns > 0 ? ns : 0));
        w.ax.resize(size_t(na > 0 ? na : 0));
        g_wlearn.push_back(w);
    }
    list->Release();
}

// the switch's direction 0-3 (up, right, down, left); -1 centred or a diagonal
int SwitchDir(wgi::GameControllerSwitchPosition p)
{
    switch (p) {
    case wgi::GameControllerSwitchPosition_Up: return 0;
    case wgi::GameControllerSwitchPosition_Right: return 1;
    case wgi::GameControllerSwitchPosition_Down: return 2;
    case wgi::GameControllerSwitchPosition_Left: return 3;
    default: return -1;
    }
}

void WgiLearnPoll(int id, const wchar_t* const* kHat)
{
    // a Gamepad's buttons in DirectInput's numbering (1-10), then the d-pad as the hat (up, right, down, left)
    static const UINT32 kPadBtn[10] = {0x4, 0x8, 0x10, 0x20, 0x400, 0x800, 0x2, 0x1, 0x1000, 0x2000};
    static const UINT32 kPadHat[4] = {0x40, 0x200, 0x80, 0x100};
    for (auto& w : g_wlearn) {
        if (w.pad) {
            wgi::GamepadReading r = {};
            if (FAILED(w.pad->GetCurrentReading(&r))) {
                w.primed = false;
                continue;
            }
            UINT32 now = UINT32(r.Buttons), rise = now & ~w.lastPad;
            if (w.primed) {
                for (int b = 0; b < 10; b++)
                    if (rise & kPadBtn[b]) LearnAdd(id, w.name + L":B" + std::to_wstring(b + 1));
                for (int d = 0; d < 4; d++)
                    if (rise & kPadHat[d]) LearnAdd(id, w.name + L":" + kHat[d]);
            }
            w.lastPad = now;
            w.primed = true;
            continue;
        }
        UINT64 ts = 0;
        if (FAILED(w.rc->GetCurrentReading(UINT32(w.b.size()), w.b.empty() ? nullptr : w.b.data(), UINT32(w.sw.size()),
                                           w.sw.empty() ? nullptr : w.sw.data(), UINT32(w.ax.size()),
                                           w.ax.empty() ? nullptr : w.ax.data(), &ts))) {
            w.primed = false;
            continue;
        }
        int hat = w.sw.empty() ? -1 : SwitchDir(w.sw[0]);
        if (w.primed) {
            for (size_t b = 0; b < w.b.size() && b < 128; b++)
                if (w.b[b] && !w.last[b]) LearnAdd(id, w.name + L":B" + std::to_wstring(b + 1));
            if (hat >= 0 && hat != w.lastHat) LearnAdd(id, w.name + L":" + kHat[hat]);
        }
        w.last = w.b;
        w.lastHat = hat;
        w.primed = true;
    }
}

// the hat's direction 0-3 (up, right, down, left), -1 centred
int HatDir(DWORD pov) { return LOWORD(pov) == 0xFFFF ? -1 : int((pov % 36000 + 4500) / 9000) % 4; }

void LearnPoll()
{
    int ch = GhBindCapturingHot();   // (2026-12-10: the pill waiting for a button - it was the box with the focus)
    int id = ch >= 0 ? ID_HOT0 + ch : 0;
    if (id < ID_HOT0 || id >= ID_HOT0 + kHotN) {
        if (g_learnHot) {
            for (auto& l : g_learn) l.primed = false;
            for (auto& w : g_wlearn) w.primed = false;
        }
        g_learnHot = false;
        return;
    }
    ULONGLONG now = GetTickCount64();
    static const wchar_t* kHat[4] = {L"HatUp", L"HatRight", L"HatDown", L"HatLeft"};
    if (IsFh3()) {
        // Windows fills its controller list a moment after the first ask, and it is cheap: asked every 2 s
        if (now - g_learnEnum > 2000) {
            WgiLearnEnum();
            g_learnEnum = now;
        }
        g_learnHot = true;
        WgiLearnPoll(id, kHat);
        return;
    }
    if (!g_learnHot && now - g_learnEnum > 2000) {   // look for controllers when a box gets the focus (finding them is slow)
        if (!g_di) {
            const DWORD optional = 0x80000000;   // DIDFT_OPTIONAL, only in the driver header dinputd.h
            g_joyObjs[0] = {&GUID_POV, offsetof(JoyData, pov), DIDFT_POV | DIDFT_ANYINSTANCE | optional, 0};
            for (int i = 0; i < 128; i++)
                g_joyObjs[1 + i] = {nullptr, DWORD(offsetof(JoyData, btn) + i), DIDFT_BUTTON | DIDFT_ANYINSTANCE | optional, 0};
            g_joyFormat = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_ABSAXIS, sizeof(JoyData), 129, g_joyObjs};
            DirectInput8Create(g_inst, DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr);
        }
        if (g_di) g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, LearnEnum, nullptr, DIEDFL_ATTACHEDONLY);
        g_learnEnum = now;
    }
    g_learnHot = true;
    for (auto& l : g_learn) {
        JoyData s = {};
        l.d->Poll();
        if (FAILED(l.d->GetDeviceState(sizeof(s), &s))) {
            l.d->Acquire();
            l.primed = false;
            continue;
        }
        if (l.primed) {
            for (int b = 0; b < 128; b++)
                if ((s.btn[b] & 0x80) && !(l.last.btn[b] & 0x80)) LearnAdd(id, l.name + L":B" + std::to_wstring(b + 1));
            int h = HatDir(s.pov);
            if (h >= 0 && h != HatDir(l.last.pov)) LearnAdd(id, l.name + L":" + kHat[h]);
        }
        l.last = s;
        l.primed = true;
    }
}

// ---- the settings as (section, key, value), read from the controls
struct KV { std::wstring sec, key, val; };
std::vector<KV> g_base;      // as loaded

int HalfCheck()
{
    for (int i = 0; i < kCheckN; i++) if (!wcscmp(kChecks[i].key, L"half_rate")) return ID_CHECK0 + i;
    return ID_CHECK0 + 4;
}
bool HalfOn() { return IsDlgButtonChecked(g_wnd, HalfCheck()) == BST_CHECKED; }
// Frame generation (frame_gen) only means something at half rate: grayed out at full rate (2026-11-20)
void FrameGenEnable()
{
    for (int i = 0; i < kCheckN; i++)
        if (!wcscmp(kChecks[i].key, L"frame_gen")) EnableWindow(GetDlgItem(g_wnd, ID_CHECK0 + i), HalfOn());
}
// Half rate keeps its own size and render scale. A plan with no half= line is a full-rate plan.
const wchar_t* ResSection()
{
    bool half = HalfOn();
    if (Sel(ID_EYE) == 0) return half ? L"resolutions_canted_half" : L"resolutions_canted";
    return half ? L"resolutions_half" : L"resolutions";
}
const wchar_t* SuggestSec() { return HalfOn() ? L"suggest_half" : L"suggest"; }
const wchar_t* ScaleKey() { return HalfOn() && !g_headset.empty() ? L"upscale_scale_half" : L"upscale_scale"; }
bool TuneHalfOk() { return (Get(L"tune", L"half", L"0") == L"1") == HalfOn(); }

// ---- the size per eye: a share (35 - 100%) of the headset's full size in the per-eye mode chosen, so its shape is always right
int R8(double v) { return (int(v) + 4) & ~7; }   // the mods round sizes to multiples of 8
// [full_sizes]: the headset's 100% size per mode (0 canted, 1 off-center, 2 both eyes), as the mod saved it in VR
bool FullSize(int mode, int* w, int* h)
{
    static const wchar_t* tag[3] = {L"canted ", L"off-center ", L"both eyes "};
    if (g_headset.empty() || mode < 0 || mode > 2) return false;
    std::wstring v = Get(L"full_sizes", g_headset.c_str(), L"");
    size_t p = v.find(tag[mode]);
    return p != std::wstring::npos && swscanf_s(v.c_str() + p + wcslen(tag[mode]), L"%dx%d", w, h) == 2 && *w >= 64 && *h >= 64;
}
// The slider's range, per side. 35%: below automatic on the slowest card the mods know (RTX 2060, 39%), with room for
// cards they do not know; per side, so 35% is about an eighth of the pixels. Up to 150% (2.25 times the pixels) for
// supersampling, asked for by a player, 2026-10-24: the mods take any size of your own (learning mode stays at 100%).
const int kPctMin = 35, kPctMax = 150;
// a size as a share of the full size, per side (by its pixels, so an old size of another shape lands where it belongs).
// Not held to the slider's range: the line under the slider shows the real share, automatic's included.
int PctOf(int w, int h)
{
    if (!g_fullW || w <= 0 || h <= 0) return 100;
    return int(100.0 * sqrt(double(w) * double(h) / (double(g_fullW) * double(g_fullH))) + 0.5);
}
int Pct() { return int(SendDlgItemMessageW(g_wnd, ID_SIZE, TBM_GETPOS, 0, 0)); }
void SetPct(int p) { SendDlgItemMessageW(g_wnd, ID_SIZE, TBM_SETPOS, TRUE, LPARAM(p < kPctMin ? kPctMin : p > kPctMax ? kPctMax : p)); }
// what the mod picks with resolution=auto when the headset has no size of its own: the full size at the ini's scale,
// brought to the graphics card (xrhook XrAutoFull and XrGpuScale)
bool g_autoMeasured;   // AutoSize: the size the mod measured on the last drive (else the estimate for the card)
std::wstring g_autoTune;   // AutoSize: "Tuning, drive 2 of 3. " while "Tune for my PC" runs
float g_autoScale;     // AutoSize: the render scale Automatic picks with DLSS / FSR (0 = none: no upscaler)
// DLSS or FSR chosen, as the mods decide it at start (xrhook XrUpscalerOn: DLSS only on an NVIDIA RTX card)
bool UpscalerChosen()
{
    int aa = Sel(ID_AA);
    if (aa == 3) return true;
    if (aa != 0) return false;
    std::wstring card = Get(L"settings", L"gpu_card", L"");
    return card.empty() || card.find(L"RTX") != std::wstring::npos;
}
bool AutoSize(int* w, int* h)
{
    g_autoMeasured = false;
    g_autoScale = 0.f;
    if (!g_fullW) return false;
    bool upOn = UpscalerChosen();
    g_autoTune.clear();
    {   // "Tune for my PC" in progress: the planned size and render scale of the drive it is on (the mods' XrAutoFull)
        int step = _wtoi(Get(L"tune", L"step", L"0").c_str()), tw = 0, th = 0;
        if (step >= 1 && TuneHalfOk() && !lstrcmpiW(Get(L"tune", L"headset", L"").c_str(), g_headset.c_str()) &&
            Get(L"tune", L"mode", L"") == std::to_wstring(Sel(ID_EYE))) {
            g_autoTune = L"Tuning, drive " + std::to_wstring(step) + L" of " + Get(L"tune", L"max", L"3") + L". ";
            if (swscanf_s(Get(L"tune", L"size", L"").c_str(), L"%dx%d", &tw, &th) == 2 && tw >= 320 && th >= 320) {
                if (tw > g_fullW || th > g_fullH) tw = g_fullW, th = g_fullH;
                *w = tw, *h = th;
                double v = _wtof(Get(L"tune", L"scale", L"").c_str());
                if (upOn && v >= 0.33 && v <= 1.0) g_autoScale = float(v);
                return true;
            }
        }
    }
    {   // the mod's measurement from the last drive with this headset in this per-eye mode (xrhook XrAutoFull): its
        // suggestion, or with none the size it was measured at, which was about right; never past the full size
        int mw = 0, mh = 0;
        const wchar_t* sug = SuggestSec();
        std::wstring sh = Get(sug, L"headset", L""), sm = Get(sug, L"mode", L"");
        if (!g_headset.empty() && !lstrcmpiW(sh.c_str(), g_headset.c_str()) && sm.size() == 1 && sm[0] - L'0' == Sel(ID_EYE) &&
            (swscanf_s(Get(sug, L"size", L"").c_str(), L"%dx%d", &mw, &mh) == 2 ||
             swscanf_s(Get(sug, L"from", L"").c_str(), L"%dx%d", &mw, &mh) == 2) && mw >= 320 && mh >= 320) {
            if (mw > g_fullW || mh > g_fullH) mw = g_fullW, mh = g_fullH;
            *w = mw, *h = mh;
            g_autoMeasured = true;
            if (upOn) {   // its render scale: the suggested one, or with no suggestion the one it was measured at
                double v = _wtof(Get(sug, Get(sug, L"size", L"").empty() ? L"from_scale" : L"scale", L"").c_str());
                if (v >= 0.33 && v <= 1.0) g_autoScale = float(v);
            }
            return true;
        }
    }
    double sc = _wtof(Get(L"settings", L"scale", L"1.0").c_str());
    if (sc < 0.25 || sc > 3.0) sc = 1.0;
    double f = _wtof(Get(L"settings", L"gpu_factor", L"1").c_str());
    if (f >= 0.02 && f < 0.99 && g_fullW > 0 && g_fullH > 0) {   // (the mods' XrGpuSide: the share as a pixel budget, gpu_ref_mp; 2026-11-20 from FHVRSettings)
        double ref = _wtof(Get(L"settings", L"gpu_ref_mp", L"16").c_str());
        if (ref < 1.0 || ref > 200.0) ref = 16.0;
        double px = double(g_fullW) * double(g_fullH) / 1e6;
        if (px < ref) f = (std::min)(1.0, f * ref / px);
    }
    double k = sc *(f >= 0.02 && f < 0.99 ? (std::min)(1.0, sqrt(f) * 1.15) : 1.0);   // (the mods' XrGpuSide: 15% per side over the card's share)
    if (upOn) {   // (xrhook XrAutoFull) the full size; the card's share goes into the render scale, 50% at the least
        double r = 0.67 * k, side = 1.0, rs = r;
        if (r < 0.5) rs = 0.5, side = r / 0.5;
        if (rs > 0.67) rs = 0.67;
        *w = R8(g_fullW * side), *h = R8(g_fullH * side);
        g_autoScale = float(floor(rs * 100.0 + 0.5) / 100.0);
        return true;
    }
    *w = R8(g_fullW * k), *h = R8(g_fullH * k);
    return true;
}
// the size per eye the controls stand for (false: none, the game's own setting)
bool CurSize(int* w, int* h)
{
    *w = *h = 0;
    int res = Sel(ID_RES);
    if (res == 2) return false;
    if (res == 0) return AutoSize(w, h);
    if (g_keepW > 0 && g_keepH > 0 && Pct() == g_keepPct && Sel(ID_EYE) == g_keepEye && (HalfOn() ? 1 : 0) == g_keepHalf) {   // untouched: exactly as in the ini
        *w = g_keepW, *h = g_keepH;
        return true;
    }
    if (g_fullW) {
        *w = R8(g_fullW * Pct() / 100.0), *h = R8(g_fullH * Pct() / 100.0);
        return true;
    }
    *w = g_keepW, *h = g_keepH;
    return *w > 0 && *h > 0;
}
// what the game renders for a size per eye, as the mod works it out: the trim (canted mode), then the upscaler's share
// The Render scale row: a slider from 33% to 100% with DLSS's stops marked under it. Manual: the choice is yours
// (g_scaleManual, percent, saved per headset). Automatic with an upscaler: the mod picks the scale, so the slider shows its
// pick greyed out; Manual's choice stays underneath. 100% is DLAA (FSR: native AA), the upscaler as anti-aliasing only.
// (Players asked for scales between the old three, 2026-10-23; the ini always took any value.)
const int kScaleLo = 33, kScaleHi = 100;
struct ScaleStop { int pct; const wchar_t *name, *tick; };
const ScaleStop kStops[] = {{33, N_(L"Ultra Performance"), N_(L"Ultra Perf.")}, {50, N_(L"Performance"), N_(L"Perf.")},
                            {58, N_(L"Balanced"), N_(L"Balanced")}, {67, N_(L"Quality"), N_(L"Quality")},
                            {77, N_(L"Ultra Quality"), N_(L"Ultra Q.")}, {100, L"DLAA", L"DLAA"}};
const int kStopN = int(sizeof(kStops) / sizeof(kStops[0]));
int g_scaleManual = 67;
bool TuneActive();   // learning mode is on for this headset and per-eye mode (below)
int ScalePos() { return int(SendDlgItemMessageW(g_wnd, ID_SCALE, TBM_GETPOS, 0, 0)); }
void SetScalePos(int p) { SendDlgItemMessageW(g_wnd, ID_SCALE, TBM_SETPOS, TRUE, LPARAM(p < kScaleLo ? kScaleLo : p > kScaleHi ? kScaleHi : p)); }
double ManualScale() { return g_scaleManual / 100.0; }
// a scale's name: a stop's own; between two stops none - the label shows the percentage alone (2026-11-14: "Balanced -
// Quality" there confused players; the stop names stay under the slider)
std::wstring ScaleName(int p)
{
    auto nm = [](const ScaleStop& t) { return std::wstring(Tr(t.pct == 100 && Sel(ID_AA) == 3 ? L"native AA" : t.name)); };
    for (int i = 0; i < kStopN; i++)
        if (kStops[i].pct == p) return nm(kStops[i]);
    return L"";
}
// a pointer drag that ends within 2 points of a stop lands on it; the arrow keys still go one point at a time
int ScaleSnap(int p)
{
    for (int i = 0; i < kStopN; i++)
        if (abs(p - kStops[i].pct) <= 2) return kStops[i].pct;
    return p;
}
void ShowAutoScale()
{
    HWND c = GetDlgItem(g_wnd, ID_SCALE);
    if (!c) return;
    // no size of your own: the scale learning mode would start at (moving it makes the size and scale yours); while
    // learning: the drive's own, greyed out
    bool planned = Sel(ID_RES) == 0 && g_autoScale > 0.f, aut = planned && TuneActive();
    int p = planned ? int(g_autoScale * 100.f + 0.5f) : g_scaleManual;
    SetScalePos(p);
    EnableWindow(c, !aut);
    std::wstring t = aut ? Tf(L"Learning: %d%%", p) : std::to_wstring(p) + L"%";
    std::wstring n = ScaleName(p);
    if (!n.empty() && !aut) t += L", " + n;   // (with "Learning: " in front the name no longer fits on the line)
    SetDlgItemTextW(g_wnd, ID_SCALETXT, t.c_str());
}
// The trims come off first, and the render scale is a share of what is left (the upscaler's output is trimmed too), so
// the line names the trimmed size: 100% then shows the same size, not one smaller than the size per eye above it
// (a player read "3072x3848 per eye" over "DLSS renders at 100%: 2824x2848" as DLSS not reaching full size, 2026-11-27).
std::wstring RenderText(int w, int h)
{
    int w0 = R8(w), h0 = R8(h);
    if (Sel(ID_EYE) == 0 && g_mod->trim) {
        int t = _wtoi(Text(ID_TRIMT).c_str()), b = _wtoi(Text(ID_TRIMB).c_str());
        t = t < 0 ? 0 : t > 40 ? 40 : t, b = b < 0 ? 0 : b > 40 ? 40 : b;
        h = int(double(h) * (1.0 - (t + b) / 100.0) + 0.5);
        int i = _wtoi(Text(ID_TRIMI).c_str()), o = _wtoi(Text(ID_TRIMO).c_str());   // side trim, as the mod's XrTrimWidth
        i = i < 0 ? 0 : i > 40 ? 40 : i, o = o < 0 ? 0 : o > 40 ? 40 : o;
        w = int(double(w) * (1.0 - (i + o) / 100.0) + 0.5);
    }
    w = R8(w);
    h = R8(h);
    int aa = Sel(ID_AA);
    bool trimmed = w != w0 || h != h0;
    if (aa != 0 && aa != 3) return trimmed ? Tf(L"After trims the game renders %dx%d.", w, h) : Tf(L"The game renders %dx%d.", w, h);
    double s = Sel(ID_RES) == 0 && g_autoScale > 0.f ? g_autoScale : ManualScale();
    const wchar_t* up = aa == 3 ? L"FSR" : L"DLSS";
    int pc = int(s * 100.0 + 0.5), rw = int(w * s + 4) & ~7, rh = int(h * s + 4) & ~7;
    if (trimmed) return Tf(L"After trims %dx%d. %s renders at %d%%: %dx%d.", w, h, up, pc, rw, rh);
    return Tf(L"%s renders at %d%%: %dx%d.", up, pc, rw, rh);
}

std::wstring g_langOther;   // [settings] language= with a code not in the list (a player's own lang\<code>.txt): kept
std::wstring LangValue()
{
    int l = Sel(ID_LANG);
    if (l > 0 && l <= kGhLangN) return GhWiden(kGhLangs[l - 1].code);
    return g_langOther.empty() ? std::wstring(kDelete) : g_langOther;
}
std::vector<KV> Collect()
{
    std::vector<KV> v;
    auto put = [&](const wchar_t* sec, const std::wstring& key, const std::wstring& val) { v.push_back({sec, key, val}); };
    int res = Sel(ID_RES), sw = 0, sh = 0;
    bool haveSize = CurSize(&sw, &sh);
    std::wstring size = std::to_wstring(sw) + L"x" + std::to_wstring(sh);
    bool pic = !g_mod->liveMenu;   // (live-menu games: the headset menu writes these while the game runs - never overwritten from here)
    if (!pic) {
    } else if (res == 0) {   // no size of the headset's own in this per-eye mode's table: the mod sizes it for the card
        put(L"settings", L"resolution", L"auto");
        if (!g_headset.empty()) put(ResSection(), g_headset, kDelete);
    } else if (res == 1) {   // the headset's own size, in this per-eye mode's table (a fixed resolution=WxH is moved there)
        if (haveSize && !g_headset.empty()) {
            put(L"settings", L"resolution", L"auto");
            put(ResSection(), g_headset, size);
        } else if (haveSize) {
            put(L"settings", L"resolution", size);
        }
    } else {
        put(L"settings", L"resolution", L"off");
    }
    int eye = Sel(ID_EYE);   // 0 canted, 1 off-centre, 2 off
    put(L"settings", L"per_eye", eye == 2 ? L"0" : L"1");
    if (eye != 2) put(L"settings", L"canted", eye == 0 ? g_mod->canted : L"0");
    int aa = Sel(ID_AA);     // 0 DLSS, 1 TAA (the mod's temporal AA), 2 none, 3 FSR (AMD's files there, or the ini has it)
    if (pic) {
    put(L"settings", L"upscale", aa == 0 ? L"dlss" : aa == 3 ? L"fsr" : L"off");
    if (aa == 1 || aa == 2) put(L"settings", L"anti_aliasing", aa == 1 ? L"1" : L"0");
    if (aa == 0 || aa == 3) {   // (with Automatic the slider shows the mod's pick; Manual's choice is kept)
        wchar_t sc[16];
        swprintf_s(sc, L"%.2f", g_scaleManual / 100.0);
        size_t n = wcslen(sc);
        if (n > 3 && sc[n - 1] == L'0') sc[n - 1] = 0;   // 0.5, 1.0 as the ini has always had them
        put(HsSec().c_str(), ScaleKey(), sc);
    }
    wchar_t n[8];
    swprintf_s(n, L"%d", Sel(ID_FOV));
    put(HsSec().c_str(), L"foveated", n);
    if (g_mod->trim) {
        std::wstring tt = Text(ID_TRIMT), tb = Text(ID_TRIMB);
        put(HsSec().c_str(), L"trim_top", tt.empty() ? L"0" : tt);
        put(HsSec().c_str(), L"trim_bottom", tb.empty() ? L"0" : tb);
        std::wstring ti = Text(ID_TRIMI), to = Text(ID_TRIMO);   // side trim, 2026-11-17
        put(HsSec().c_str(), L"trim_inner", ti.empty() ? L"0" : ti);
        put(HsSec().c_str(), L"trim_outer", to.empty() ? L"0" : to);
    }
    // (The HUD elements choice went, 2026-10-24: in the cockpit is the default, and the mods' hotkey still switches it.
    // "Start VR at the boot screens" went too: on in every shipped ini, and the mods take it as on when the line is missing.)
    if (!g_headset.empty()) {
        put(HsSec().c_str(), L"name", Text(ID_HSNAME));
    }
    }   // (pic)
    for (int i = 0; i < kCheckN; i++)
    {
        if (!pic && kChecks[i].picture) continue;
        if (!GetDlgItem(g_wnd, ID_CHECK0 + i)) continue;   // (not on this game's pages: its line is left alone)
        bool on = IsDlgButtonChecked(g_wnd, ID_CHECK0 + i) == BST_CHECKED;
        if (!wcscmp(kChecks[i].key, L"end_thread"))   // ticked: no key (automatic), or a hand-written 1 kept; unticked: 0
            put(L"settings", kChecks[i].key, !on ? L"0" : GetInt(L"end_thread", -1) == 1 ? L"1" : kDelete);
        else
            put(L"settings", kChecks[i].key, on ? L"1" : L"0");
    }
    for (int i = 0; i < kHotN; i++)
        if (GetDlgItem(g_wnd, ID_HOT0 + i)) put(L"hotkeys", kHot[i].key, Text(ID_HOT0 + i));
    put(L"settings", L"language", LangValue());
    return v;
}

void LayoutPicture();
// "Tune for my PC" ([tune] in the ini; the mod writes it as the drives go): the button and the line beside it.
// A few planned drives of about 3 minutes, in the game (a pause when the size changes, no restart); then the best size and render scale become this
// headset's Manual setting. With DLSS or FSR it learns the render scale too; without, the size alone.
bool TuneMine() { return !lstrcmpiW(Get(L"tune", L"headset", L"").c_str(), g_headset.c_str()) && Get(L"tune", L"mode", L"") == std::to_wstring(Sel(ID_EYE)) && TuneHalfOk(); }
bool TuneActive() { return _wtoi(Get(L"tune", L"step", L"0").c_str()) >= 1 && TuneMine(); }
void ShowTune()
{
    HWND btn = GetDlgItem(g_wnd, ID_TUNE);
    if (!btn) return;
    bool up = UpscalerChosen(), active = TuneActive(), done = !active && TuneMine() && Get(L"tune", L"done", L"") == L"1";
    int res = Sel(ID_RES);
    std::wstring t;
    if (g_headset.empty() || !g_fullW) {
        t = StartsHere() ? Tr(L"Start the game with the Start button: it sets itself up for this headset, and learning mode starts as you drive.")
                         : Tr(L"Start the game: it sets itself up for this headset, and learning mode starts as you drive.");
    } else if (active) {
        t = Tf(L"Learning mode: drive %s of %s. Just drive - pause when it asks.", Get(L"tune", L"step", L"1").c_str(),
               Get(L"tune", L"max", L"3").c_str());
    } else if (done && res == 1) {
        int rw = 0, rh = 0;
        double sc = 0.0;
        swscanf_s(Get(L"tune", L"result", L"").c_str(), L"%dx%d %lf", &rw, &rh, &sc);
        if (sc > 0.0)
            t = Tf(L"Learned in %s drives: %dx%d at %d%%. Render scale mattered %s%%, picture size %s%%.", Get(L"tune", L"drives", L"3").c_str(),
                   rw, rh, int(sc * 100.0 + 0.5), Get(L"tune", L"render", L"?").c_str(), Get(L"tune", L"output", L"?").c_str());
        else
            t = Tf(L"Learned in %s drives: %dx%d.", Get(L"tune", L"drives", L"3").c_str(), rw, rh);
    } else if (res == 0) {
        t = Tr(L"Learning mode starts by itself at the next game start. Or set the size manually with the slider.");
    } else {
        t = Tr(up ? L"Learning mode finds the best size and render scale for your PC in 3 drives of 3 minutes."
                  : L"Learning mode finds the best size for your PC in 3 drives of 3 minutes.");
    }
    if (HalfOn() && !g_headset.empty() && g_fullW) t += Tr(L" At half rate.");
    SetDlgItemTextW(g_wnd, ID_TUNETXT, t.c_str());
    // (no size of its own, sizes known: learning starts at the next game start, so the button stops it from starting)
    bool due = !active && res == 0 && !g_headset.empty() && g_fullW > 0;
    SetDlgItemTextW(g_wnd, ID_TUNE, Tr(active || due ? L"Stop learning mode" : L"Start learning mode"));
    EnableWindow(btn, active || (!g_headset.empty() && g_fullW > 0));
}

// the size row follows the resolution choice and the per-eye mode: a mode changed keeps the slider's share, in the new
// mode's shape. startAtAuto: switched to a chosen size just now, so the slider starts where automatic was.
void ShowSize(bool startAtAuto)
{
    int res = Sel(ID_RES), w = 0, h = 0;
    LayoutPicture();
    if (!FullSize(Sel(ID_EYE), &g_fullW, &g_fullH)) g_fullW = g_fullH = 0;
    if ((res == 0 || (res == 1 && startAtAuto)) && AutoSize(&w, &h)) SetPct(PctOf(w, h));   // automatic: the slider shows where it is
    if (res == 1 && startAtAuto && w > 0)   // just chosen: automatic's exact size until the slider is moved
        g_keepW = w, g_keepH = h, g_keepPct = Pct(), g_keepEye = Sel(ID_EYE), g_keepHalf = HalfOn() ? 1 : 0;
    EnableWindow(GetDlgItem(g_wnd, ID_SIZE), g_fullW > 0 && !TuneActive());   // (moving it makes the size your own)
    bool have = CurSize(&w, &h);
    std::wstring t;
    if (res == 2) t = Tr(L"The game's own resolution (resolution=off in the ini).\nMove the slider to use a size of your own.");
    else if (!g_fullW)   // the mod writes [full_sizes] in VR: until then there is nothing to slide over
        t = (have && res == 1 ? Tf(L"%dx%d per eye.", w, h) + L"\n" : std::wstring()) +
            (StartsHere() ? Tr(L"Start the game once with the Start button: it sets itself up for this headset.")
                          : Tr(L"Run the game once: it sets itself up for this headset."));
    else {   // two lines: the size against the full resolution, then what the game renders (learning mode's row says the rest)
        int pc = PctOf(w, h);
        t = (pc == 100 ? Tf(L"%dx%d per eye, full resolution", w, h)
             : pc > 100 ? Tf(L"%dx%d per eye, %d%% of full resolution (supersampled)", w, h, pc)
                        : Tf(L"%dx%d per eye, %d%% of full resolution", w, h, pc)) +
            L"\n" + RenderText(w, h);   // (its sentences end with their own full stop, 2026-11-26)
    }
    SetDlgItemTextW(g_wnd, ID_SIZETXT, t.c_str());
    ShowAutoScale();
    ShowTune();
}
void ShowScale() { LayoutPicture(); }   // the render scale row: only with DLSS or FSR
// another per-eye mode: the headset's own size for that mode if it has one, else none, so learning mode learns that mode
// at the next start (each mode has a shape and a size of its own); the game's own setting stays as it is
void EyeChanged()
{
    if (Sel(ID_RES) != 2 && !g_headset.empty()) {
        int w = 0, h = 0;
        std::wstring e = Get(ResSection(), g_headset.c_str(), L"");
        if (!FullSize(Sel(ID_EYE), &g_fullW, &g_fullH)) g_fullW = g_fullH = 0;
        if (swscanf_s(e.c_str(), L"%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
            SetSel(ID_RES, 1);
            g_keepW = w, g_keepH = h;
            SetPct(PctOf(w, h));
            g_keepPct = Pct(), g_keepEye = Sel(ID_EYE), g_keepHalf = HalfOn() ? 1 : 0;
        } else {
            SetSel(ID_RES, 0);
        }
    }
    ShowSize(false);
}

void ReloadScale()
{
    // Half rate's scale is this headset's own key. A missing key keeps the full-rate scale (that one is shared with [settings]).
    std::wstring raw;
    if (HalfOn() && !g_headset.empty()) raw = Get(HsSec().c_str(), L"upscale_scale_half", L"");
    double sc = _wtof((raw.empty() ? HsGet(L"upscale_scale", L"0.67") : raw).c_str());
    g_scaleManual = sc < 0.33 || sc > 1.0 ? 67 : int(sc * 100.0 + 0.5);
    SetScalePos(g_scaleManual);
}
// half frame rate has its own size and render scale, the same way a per-eye mode does
void HalfChanged()
{
    FrameGenEnable();
    EyeChanged();
    ReloadScale();
    ShowSize(false);
}

int PageOf(int id)
{
    if (id >= ID_CHECK0 && id < ID_CHECK0 + kCheckN && kChecks[id - ID_CHECK0].pad) return PG_DRONE;
    if (id >= ID_HOT0 && id < ID_HOT0 + kHotN && kHot[id - ID_HOT0].pad) return !wcsncmp(kHot[id - ID_HOT0].key, L"mode_", 5) ? PG_DRONE : PG_PAD;
    if (id >= ID_CHECK0 && id < ID_CHECK0 + kCheckN && !wcscmp(kChecks[id - ID_CHECK0].key, L"safe_mode")) return PG_TOOLS;
    if (id >= ID_CHECK0 && id < ID_CHECK0 + kCheckN)
        return kChecks[id - ID_CHECK0].picture ? PG_PICTURE : !wcscmp(kChecks[id - ID_CHECK0].key, L"dataout_start") ? PG_DATAOUT : PG_OPTIONS;
    if (id >= ID_DO_PATH && id <= ID_DO_PRECISE) return PG_DATAOUT;
    if (id >= ID_HOT0 && id < ID_HOT0 + kHotN) return !wcsncmp(kHot[id - ID_HOT0].key, L"menu", 4) ? PG_MENU : PG_CONTROLS;
    if (id == ID_EYE || id == ID_LANG || id == ID_RSSETUP) return PG_OPTIONS;
    return PG_PICTURE;
}
void ShowPage(int page)
{
    if (page < PG_PICTURE || page > PG_DRONE) page = PG_STATUS;
    if ((page == PG_PAD || page == PG_DRONE) && !g_mod->wheelPad) page = PG_STATUS;
    if (page == PG_PICTURE && g_mod->liveMenu) page = PG_OPTIONS;
    g_page = page;
    if (HWND t = GetDlgItem(g_wnd, ID_TABS))
        for (size_t i = 0; i < g_tabPage.size(); i++)
            if (g_tabPage[i] == page) TabCtrl_SetCurSel(t, int(i));
    for (auto& p : g_placed)
        if (p.w) ShowWindow(p.w, p.page == page ? SW_SHOW : SW_HIDE);
    LayoutPicture();
    InvalidateRect(g_wnd, nullptr, TRUE);   // (the page's cards)
}
void FocusControl(int id)
{
    ShowPage(PageOf(id));
    if (HWND c = GetDlgItem(g_wnd, id)) SetFocus(c);
}

// the drop-down: every headset the mod has seen ([headsets]), the one connected last first in mind
void FillHeadsets()
{
    g_headsetLast = Get(L"settings", L"headset", L"");
    g_hsIds.clear();
    static wchar_t sec[8192];
    DWORD n = GetPrivateProfileSectionW(L"headsets", sec, 8192, g_ini.c_str());
    for (const wchar_t* q = sec; n && *q; q += wcslen(q) + 1) {
        const wchar_t* eq = wcschr(q, L'=');
        std::wstring id(q, eq ? size_t(eq - q) : wcslen(q));
        while (!id.empty() && iswspace(id.back())) id.pop_back();
        if (!id.empty() && id[0] != L';') g_hsIds.push_back(id);
    }
    if (!g_headsetLast.empty() && std::find(g_hsIds.begin(), g_hsIds.end(), g_headsetLast) == g_hsIds.end()) g_hsIds.push_back(g_headsetLast);
    if (std::find(g_hsIds.begin(), g_hsIds.end(), g_headset) == g_hsIds.end()) g_headset = g_headsetLast;
    SendDlgItemMessageW(g_wnd, ID_HS, CB_RESETCONTENT, 0, 0);
    int pick = -1;
    for (size_t i = 0; i < g_hsIds.size(); i++) {
        std::wstring name = Get((L"headset_" + g_hsIds[i]).c_str(), L"name", L"");
        std::wstring t = name.empty() ? g_hsIds[i] : name + L"  (" + g_hsIds[i] + L")";
        if (g_hsIds[i] == g_headsetLast) t += Tr(L"  (last used)");
        SendDlgItemMessageW(g_wnd, ID_HS, CB_ADDSTRING, 0, LPARAM(t.c_str()));
        if (g_hsIds[i] == g_headset) pick = int(i);
    }
    if (g_hsIds.empty()) SendDlgItemMessageW(g_wnd, ID_HS, CB_ADDSTRING, 0, LPARAM(Tr(L"Not seen yet: start the game in VR once")));
    if (HWND cb = GetDlgItem(g_wnd, ID_HS)) {   // (2026-11-22) the open list as wide as its longest line: the box cut it off
        HDC dc = GetDC(cb);
        HGDIOBJ of = SelectObject(dc, HGDIOBJ(SendMessageW(cb, WM_GETFONT, 0, 0)));
        int wmax = 0, cnt = int(SendMessageW(cb, CB_GETCOUNT, 0, 0));
        for (int i = 0; i < cnt; i++) {
            wchar_t b[512];
            if (SendMessageW(cb, CB_GETLBTEXTLEN, i, 0) >= 511) continue;
            int n = int(SendMessageW(cb, CB_GETLBTEXT, i, LPARAM(b)));
            SIZE sz{};
            if (n > 0 && GetTextExtentPoint32W(dc, b, n, &sz) && sz.cx > wmax) wmax = sz.cx;
        }
        SelectObject(dc, of);
        ReleaseDC(cb, dc);
        RECT rc;
        GetWindowRect(cb, &rc);
        int want = wmax + GetSystemMetrics(SM_CXVSCROLL) + 12;
        SendMessageW(cb, CB_SETDROPPEDWIDTH, want > rc.right - rc.left ? want : 0, 0);
    }
    SetSel(ID_HS, pick < 0 ? 0 : pick);
    EnableWindow(GetDlgItem(g_wnd, ID_HS), g_hsIds.size() > 1);
    EnableWindow(GetDlgItem(g_wnd, ID_HSNAME), !g_headset.empty());
    SetDlgItemTextW(g_wnd, ID_HSNAME, g_headset.empty() ? L"" : Get(HsSec().c_str(), L"name", L"").c_str());
}

std::wstring SetupKey();
// the Drone tab's rows greyed out while its switch is off (2026-12-10, GrayHorizon)
void DroneEnable()
{
    HWND list = GetDlgItem(g_wnd, ID_BIND0 + PG_DRONE);
    if (!list) return;
    bool on = true;
    for (int i = 0; i < kCheckN; i++)
        if (kChecks[i].pad) on = IsDlgButtonChecked(g_wnd, ID_CHECK0 + i) == BST_CHECKED;
    EnableWindow(list, on);
}
extern std::wstring g_setupSeen;
void DoLoad();            // FH3: the Data Out page (below)
int DoSave(bool quiet);
bool DoDirty();
// the lists of pills as tall as their pills need, down to where the tallest page ends (2026-12-11: sized at Build they
// were still empty - the Menu page sat short once its bindings came in). Again after Load.
struct ListAt { HWND list; int y; size_t card; };
std::vector<ListAt> g_lists;
int g_listsBottom;
void FitLists()
{
    for (auto& l : g_lists) {
        int h = GhBindListNatural(l.list), room = g_listsBottom - 10 - 12 - l.y;
        if (h > room) h = room > 120 ? room : 120;
        GhBindListSize(l.list, h);
        GhCardSetBottom(l.card, l.y + h);
    }
    if (g_wnd) InvalidateRect(g_wnd, nullptr, TRUE);
}
void Load()
{
    g_setupSeen = SetupKey();
    FillHeadsets();
    g_sugSeen.clear();
    for (int i = 0; i < kCheckN; i++)   // before the size is read: half rate picks its own resolution table
        if (GetDlgItem(g_wnd, ID_CHECK0 + i)) CheckDlgButton(g_wnd, ID_CHECK0 + i, GetInt(kChecks[i].key, kChecks[i].def) ? BST_CHECKED : BST_UNCHECKED);
    FrameGenEnable();
    std::wstring eyeRes;
    int per = GetInt(L"per_eye", g_mod->perEyeDef), cant = GetInt(L"canted", 0);
    SetSel(ID_EYE, 0);   // canted only (1.3.0)
    (void)per, (void)cant;
    {   // the language: no line (or auto) = Automatic; a code this program does not list stays as it is until changed
        std::wstring lg = Get(L"settings", L"language", L"");
        int pick = 0;
        for (int i = 0; i < kGhLangN; i++)
            if (!lstrcmpiW(lg.c_str(), GhWiden(kGhLangs[i].code).c_str())) pick = i + 1;
        g_langOther = pick || lg.empty() || !lstrcmpiW(lg.c_str(), L"auto") ? L"" : lg;
        SetSel(ID_LANG, pick);
    }
    std::wstring res = Get(L"settings", L"resolution", g_mod->resDef);
    int w = 0, h = 0;
    g_keepW = g_keepH = 0;
    if (!FullSize(Sel(ID_EYE), &g_fullW, &g_fullH)) g_fullW = g_fullH = 0;
    if (!lstrcmpiW(res.c_str(), L"auto")) {
        // a size of the headset's own in the per-eye mode's table: chosen; none: automatic
        std::wstring e = g_headset.empty() ? L"" : Get(ResSection(), g_headset.c_str(), L"");
        SetSel(ID_RES, swscanf_s(e.c_str(), L"%dx%d", &w, &h) == 2 && w > 0 && h > 0 ? 1 : 0);
    } else if (swscanf_s(res.c_str(), L"%dx%d", &w, &h) == 2) {
        SetSel(ID_RES, 1);
    } else {
        SetSel(ID_RES, 2);
    }
    if (Sel(ID_RES) == 1) {
        g_keepW = w, g_keepH = h;
        SetPct(PctOf(w, h));
    }
    g_keepPct = Pct(), g_keepEye = Sel(ID_EYE), g_keepHalf = HalfOn() ? 1 : 0;
    ShowSize(false);
    std::wstring up = Get(L"settings", L"upscale", L"off");
    if (!lstrcmpiW(up.c_str(), L"fsr")) {
        if (!g_hasFsr) SendDlgItemMessageW(g_wnd, ID_AA, CB_ADDSTRING, 0, LPARAM(Tr(L"FSR (as set in the ini - AMD's files are missing)")));
        g_hasFsr = true;
        SetSel(ID_AA, 3);
    } else {
        SetSel(ID_AA, !lstrcmpiW(up.c_str(), L"dlss") ? 0 : GetInt(L"anti_aliasing", 0) ? 1 : 2);
    }
    ReloadScale();   // half rate: upscale_scale_half when this headset has one, else the full-rate scale
    ShowScale();
    SetSel(ID_FOV, _wtoi(HsGet(L"foveated", L"0").c_str()) & 3);
    if (g_mod->trim) {
        SetDlgItemTextW(g_wnd, ID_TRIMT, std::to_wstring(_wtoi(HsGet(L"trim_top", L"0").c_str())).c_str());
        SetDlgItemTextW(g_wnd, ID_TRIMB, std::to_wstring(_wtoi(HsGet(L"trim_bottom", L"0").c_str())).c_str());
        SetDlgItemTextW(g_wnd, ID_TRIMI, std::to_wstring(_wtoi(HsGet(L"trim_inner", L"0").c_str())).c_str());
        SetDlgItemTextW(g_wnd, ID_TRIMO, std::to_wstring(_wtoi(HsGet(L"trim_outer", L"0").c_str())).c_str());
    }
    for (int i = 0; i < kHotN; i++)
        if (GetDlgItem(g_wnd, ID_HOT0 + i)) SetDlgItemTextW(g_wnd, ID_HOT0 + i, Get(L"hotkeys", kHot[i].key, kHot[i].def).c_str());
    ShowSize(false);   // again, now that the anti-aliasing and render scale are loaded (Automatic's scale depends on them)
    DroneEnable();
    FitLists();
    g_base = Collect();
    DoLoad();   // FH3: the Data Out page (FH3DataOut.ini)
}

bool GrantToolkitKey();   // FH3 + OpenXR Toolkit (below)
std::wstring ReShadePrepare();   // FH3 + ReShade (below)
bool g_autoSaving, g_autoWarned;   // Save called by the autosave (no boxes; see AutoSaveNow) / its failure box shown once
bool Save(bool quiet)
{
    if (!g_mod->liveMenu && Sel(ID_RES) == 1) {
        int w = 0, h = 0;
        if (!CurSize(&w, &h)) {
            if (!quiet) {
                MessageBoxW(g_wnd, StartsHere() ? Tr(L"Start the game once with the Start button first: it sets itself up for this headset.")
                                                : Tr(L"Run the game once first: it sets itself up for this headset."),
                            L"GrayHorizon Settings", MB_ICONWARNING);
                FocusControl(ID_SIZE);
            }
            return false;
        }
    }
    for (int i = 0; i < kHotN; i++)
        if (GetDlgItem(g_wnd, ID_HOT0 + i) && !HotkeyOk(Text(ID_HOT0 + i))) {
            std::wstring m = Tf(L"The hotkey for \"%s\" is not understood:\n\n    %s\n\nWrite it like F6 or Ctrl+Shift+F6, or press a joystick "
                                L"button while the box has the focus. Several are separated by commas; \"none\" means no key.",
                                Tr(kHot[i].label), Text(ID_HOT0 + i).c_str());
            if (g_autoSaving)   // (saving by itself: said on the line at the bottom - no box while typing)
                Status(Tf(L"Not saved yet: the hotkey for \"%s\" is not understood (%s).", Tr(kHot[i].label), Text(ID_HOT0 + i).c_str()).c_str());
            else if (!quiet) {
                MessageBoxW(g_wnd, m.c_str(), L"GrayHorizon Settings", MB_ICONWARNING);
                FocusControl(ID_HOT0 + i);
            }
            return false;
        }
    int doSaved = DoSave(quiet);   // FH3: FH3DataOut.ini (a bad value: nothing is saved)
    if (doSaved < 0) return false;
    DWORD saveErr = 0;
    int wrote = doSaved, failed = 0;
    std::wstring langWas = Get(L"settings", L"language", kDelete);   // (changed: this window offers to restart in it, below)
    for (auto& kv : Collect()) {
        bool known = false, same = false;
        for (auto& b : g_base)
            if (b.sec == kv.sec && b.key == kv.key) known = true, same = b.val == kv.val;
        // a key that was not shown at load (the other resolution table): compare with the file
        if (!known) same = Get(kv.sec.c_str(), kv.key.c_str(), kv.val == kDelete ? kDelete : L"\x01") == kv.val;
        // [settings] resolution: always against the file. A fixed resolution=WxH loads as the headset's own size and
        // stands as "auto" in the controls from the start, so it never looked changed: the fixed size stayed and won over
        // the size saved per headset (Game Pass tester, 2026-11-25: the size per eye never kept).
        // The headset's own size goes with it: resolution=auto alone would bring up whatever stale size that table
        // still had (any save, a hotkey only, moves the fixed size into the table this way).
        if (known && same && ((kv.sec == L"settings" && kv.key == L"resolution") ||
                              (!g_headset.empty() && kv.sec == ResSection() && kv.key == g_headset)))
            same = Get(kv.sec.c_str(), kv.key.c_str(), kv.val == kDelete ? kDelete : L"\x01") == kv.val;
        if (same) continue;
        if (WritePrivateProfileStringW(kv.sec.c_str(), kv.key.c_str(), kv.val == kDelete ? nullptr : kv.val.c_str(), g_ini.c_str())) wrote++;
        else if (!failed++) saveErr = GetLastError();
    }
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());   // flush
    bool tkFail = false;   // FH3 + OpenXR Toolkit: its settings key opened to the sandbox (GrantToolkitKey)
    for (int i = 0; i < kCheckN; i++)
        if (!wcscmp(kChecks[i].key, L"openxr_toolkit") && g_mod == &kMods[0] && IsDlgButtonChecked(g_wnd, ID_CHECK0 + i) == BST_CHECKED)
            tkFail = !GrantToolkitKey();
    FillHeadsets();
    g_base = Collect();
    std::wstring t;
    if (failed) {
        // Windows' own reason (a Game Pass tester, 2026-11-25: saving failed with no hint why). Access denied in
        // Documents is most often Controlled folder access (Windows Security > Ransomware protection), which lets the
        // game write there but not this program.
        wchar_t why[256] = L"";
        FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, saveErr, 0, why, 256, nullptr);
        for (wchar_t* c = why; *c; c++)
            if (*c == L'\r' || *c == L'\n') *c = L' ';
        bool denied = saveErr == ERROR_ACCESS_DENIED || saveErr == ERROR_WRITE_PROTECT;
        t = Tf(L"Could not write %d setting(s) to %s - %s(error %lu).%s", failed, g_ini.c_str(), why, saveErr,
               denied ? Tr(L" If Windows Security blocked it: Ransomware protection > Controlled folder access > allow "
                           L"GrayHorizon Settings.exe, or check that the file is not read-only.")
                      : L"");
        if (!g_autoSaving || !g_autoWarned) MessageBoxW(g_wnd, t.c_str(), Tr(L"GrayHorizon Settings - not saved"), MB_ICONWARNING);
        if (g_autoSaving) g_autoWarned = true;   // (once: the next tries say it on the line at the bottom)
    }
    else if (!wrote) t = Tr(L"Nothing was changed.");
    else if (g_autoSaving)   // (each change saves itself: a short word)
        t = std::wstring(Tr(L"Saved.")) + L" " + Tr(GameRunning() ? L"The game is running: they apply the next time it starts." : L"They apply the next time the game starts.");
    else t = Tf(L"Saved %d setting(s) to %s. %s", wrote, g_ini.c_str(), GameRunning() ? Tr(L"The game is running: they apply the next time it starts.") : Tr(L"They apply the next time the game starts."));   // the full path: a tester, 2026-11-25
    Status(t.c_str());
    if (tkFail) Status(L"Saved - but OpenXR Toolkit's own settings could not be opened to FH3 from here: close the game and save again with GrayHorizon Settings started on its own.");
    else if (g_mod == &kMods[0]) {
        std::wstring rs = ReShadePrepare();
        if (!rs.empty()) Status(rs.c_str());
    }
    if (!failed && !quiet && Get(L"settings", L"language", kDelete) != langWas &&
        MessageBoxW(g_wnd, Tr(L"The language is saved. The game uses it the next time it starts.\n\nRestart GrayHorizon Settings now to show it here?"),
                    L"GrayHorizon Settings", MB_YESNO | MB_ICONQUESTION) == IDYES)
        PostMessageW(g_wnd, WM_APP + 30, 0, 0);   // (after Save returns: Restart closes this window)
    return !failed;
}

// FH3 + OpenXR Toolkit (2026-11-14): the Toolkit keeps its settings in HKCU\SOFTWARE\OpenXR_Toolkit\<app>, which FH3's app
// sandbox may not read or write ("Failed to write value: 5" in its log): its menu changes did not stay. Saving with
// "Allow OpenXR Toolkit" ticked gives FH3's package that key (made if missing) and the right to set values on its parent
// (the Toolkit notes "running" there). Only outside the sandbox: started by the mod with the game, this program is in
// the sandbox itself and cannot - then it says so. Returns false when it could not.
bool GrantToolkitKey()
{
    // (2026-11-15: ticked by default) nothing to do when OpenXR Toolkit is not installed - its implicit layer is not listed
    {
        HKEY k = nullptr;
        bool found = false;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &k) == ERROR_SUCCESS) {
            wchar_t name[1024];
            for (DWORD i = 0;; i++) {
                DWORD n = 1024;
                if (RegEnumValueW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
                _wcslwr_s(name);
                if (wcsstr(name, L"openxr-toolkit") || wcsstr(name, L"mbucchia_toolkit")) { found = true; break; }
            }
            RegCloseKey(k);
        }
        if (!found) return true;
    }
    PSID sid = nullptr;
    if (FAILED(DeriveAppContainerSidFromAppContainerName(L"microsoft.opuspg_8wekyb3d8bbwe", &sid))) return false;
    auto grant = [&](const wchar_t* path, DWORD rights, DWORD inherit) {
        HKEY k = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0, READ_CONTROL | WRITE_DAC, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
        PACL old = nullptr, acl = nullptr;
        PSECURITY_DESCRIPTOR sd = nullptr;
        bool ok = false;
        if (GetSecurityInfo(k, SE_REGISTRY_KEY, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old, nullptr, &sd) == ERROR_SUCCESS) {
            EXPLICIT_ACCESSW ea{};
            ea.grfAccessPermissions = rights;
            ea.grfAccessMode = GRANT_ACCESS;
            ea.grfInheritance = inherit;
            ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
            ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(sid);
            if (SetEntriesInAclW(1, &ea, old, &acl) == ERROR_SUCCESS) {
                ok = SetSecurityInfo(k, SE_REGISTRY_KEY, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr) == ERROR_SUCCESS;
                LocalFree(acl);
            }
            LocalFree(sd);
        }
        RegCloseKey(k);
        return ok;
    };
    bool ok = grant(L"SOFTWARE\\OpenXR_Toolkit", KEY_READ | KEY_SET_VALUE, NO_INHERITANCE) &&
              grant(L"SOFTWARE\\OpenXR_Toolkit\\GrayHorizonFH3", KEY_ALL_ACCESS, SUB_CONTAINERS_AND_OBJECTS_INHERIT);
    FreeSid(sid);
    return ok;
}

// ---- FH3 started from here (2026-11-15) -----------------------------------------------------------------------
// FH3 is started from GrayHorizon Settings (the Start button, or "--start" from the desktop shortcut / the launcher):
// this program runs outside FH3's sandbox, so before the game starts it opens OpenXR Toolkit's settings key to FH3,
// leaves a start marker in LocalState (the mod checks it: started another way, it warns and carries on), starts FH3
// Data Out when that is ticked and closes it again when FH3 closes. Log: gh3start.log beside gh3vr.log.
const wchar_t kStartMarker[] = L"gh3vr_started.txt";
const wchar_t kOldLink[] = L"Software\\Classes\\grayhorizon-fh3";   // the 11-15 helper link (gone): removed if found
const wchar_t kFh3Aumid[] = L"Microsoft.OpusPG_8wekyb3d8bbwe!OpusReleaseFinal";
const wchar_t kShortcutName[] = L"GrayHorizon FH3.lnk";

void StartLog(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list a;
    va_start(a, fmt);
    vswprintf_s(msg, fmt, a);
    va_end(a);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1200];
    int n = sprintf_s(line, "%04d-%02d-%02d %02d:%02d:%02d %ls\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, msg);
    HANDLE f = CreateFileW((g_data + L"gh3start.log").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD w;
    if (n > 0) WriteFile(f, line, DWORD(n), &w, nullptr);
    CloseHandle(f);
}

DWORD FindProcess(const wchar_t* exe)
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{sizeof(e)};
    DWORD pid = 0;
    for (BOOL more = Process32FirstW(s, &e); more && !pid; more = Process32NextW(s, &e))
        if (!_wcsicmp(e.szExeFile, exe)) pid = e.th32ProcessID;
    CloseHandle(s);
    return pid;
}

// FH3DataOut.exe: it comes with GrayHorizon FH3, beside this program - the one place it is looked for (2026-11-15)
std::wstring DataOutPath()
{
    std::wstring c = g_dir + L"FH3DataOut.exe";
    return GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES ? c : L"";
}

// the 11-15 helper link is gone: take it off the PC if an earlier build left it
void RemoveOldLink()
{
    HKEY k = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kOldLink, 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    RegCloseKey(k);
    RegDeleteTreeW(HKEY_CURRENT_USER, kOldLink);
}

// Data Out (started with the game) is closed when FH3 closes; the game is looked for for 3 minutes
DWORD WINAPI GameWatchThread(LPVOID arg)
{
    HANDLE dout = HANDLE(arg);
    DWORD game = 0;
    for (int i = 0; i < 180 && !(game = FindProcess(kMods[0].exe)); i++) Sleep(1000);
    HANDLE gh = game ? OpenProcess(SYNCHRONIZE, FALSE, game) : nullptr;
    if (gh) {
        StartLog(L"FH3 running (pid %lu)", game);
        WaitForSingleObject(gh, INFINITE);
        CloseHandle(gh);
    } else {
        StartLog(L"FH3 didn't come up within 3 minutes");
    }
    if (dout) {
        if (WaitForSingleObject(dout, 0) == WAIT_TIMEOUT) TerminateProcess(dout, 0);
        CloseHandle(dout);
        StartLog(L"FH3 closed - FH3 Data Out closed too");
    } else if (gh) {
        StartLog(L"FH3 closed");
    }
    return 0;
}

bool GrantToolkitKey();

// FH3 + ReShade (2026-11-17, the mod's ghreshade.inc). Loaded the usual way ReShade crashed FH3; as a d3d12.dll proxy in
// the game folder it runs. FH3's sandbox can neither read ReShade's own install (C:\ProgramData\ReShade) nor list folders.
// So, from outside it, with "ReShade effects in VR" ticked:
//  - ReShade64.dll is copied to <FH3>\d3d12.dll (the game loads it itself); unticked, a ReShade d3d12.dll is renamed
//    d3d12.dll.off, so the game runs without it.
//  - <FH3>\ReShade.ini gets [INSTALL] BasePath = <LocalState>\ReShade (the only place FH3 can write: ReShade's own ini,
//    preset, cache and log go there), and that folder gets a ReShade.ini naming <FH3>\reshade-shaders if it has none.
//  - <FH3>\ReShade\GrayHorizon_ReShade_XR.json: a layer manifest naming <FH3>\d3d12.dll (the mod points the OpenXR loader
//    at it, so ReShade also works on the headset images).
//  - every file under <FH3>\reshade-shaders is listed into <LocalState>\ReShade\gh_files.txt (the mod hands it to ReShade
//    if the sandbox refuses a folder listing).
// Returns a line for the log / status.
#pragma comment(lib, "version.lib")   // (IsReShadeDll)
static bool IsReShadeDll(const std::wstring& path)
{
    DWORD h = 0, n = GetFileVersionInfoSizeW(path.c_str(), &h);
    if (!n) return false;
    std::vector<BYTE> v(n);
    if (!GetFileVersionInfoW(path.c_str(), 0, n, v.data())) return false;
    struct { WORD lang, cp; } *tr = nullptr;
    UINT tl = 0;
    if (!VerQueryValueW(v.data(), L"\\VarFileInfo\\Translation", (void**)&tr, &tl) || tl < sizeof(*tr)) return false;
    wchar_t q[64];
    swprintf_s(q, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
    wchar_t* d = nullptr;
    UINT dl = 0;
    return VerQueryValueW(v.data(), q, (void**)&d, &dl) && d && wcsstr(d, L"ReShade");
}

std::wstring ReShadePrepare()
{
    // the DLL: Set up ReShade's copy (<FH3>\ReShade\ReShade64.dll, named by reshade_dll=, 2026-11-28) or ReShade's own install
    wchar_t srcBuf[MAX_PATH];
    GetPrivateProfileStringW(L"settings", L"reshade_dll", L"C:\\ProgramData\\ReShade\\ReShade64.dll", srcBuf, MAX_PATH, g_ini.c_str());
    std::wstring proxy = g_dir + L"d3d12.dll", src = srcBuf;
    if (!GetPrivateProfileIntW(L"settings", L"reshade", 0, g_ini.c_str())) {
        if (GetFileAttributesW(proxy.c_str()) != INVALID_FILE_ATTRIBUTES && IsReShadeDll(proxy)) {
            MoveFileExW(proxy.c_str(), (proxy + L".off").c_str(), MOVEFILE_REPLACE_EXISTING);
            return L"ReShade: off - d3d12.dll renamed d3d12.dll.off";
        }
        return L"";
    }
    WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
    bool haveSrc = GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &a) != 0;
    bool haveDst = GetFileAttributesExW(proxy.c_str(), GetFileExInfoStandard, &b) != 0;
    if (haveDst && !IsReShadeDll(proxy)) return L"ReShade: " + proxy + L" is some other program's - left alone, ReShade not set up";
    if (!haveSrc && !haveDst) return L"ReShade: not installed (" + src + L" missing) - press Set up ReShade on the Options page";
    if (haveSrc && (!haveDst || CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) != 0 || a.nFileSizeLow != b.nFileSizeLow))
        if (!CopyFileW(src.c_str(), proxy.c_str(), FALSE)) return L"ReShade: could not copy ReShade64.dll to " + proxy;
    // ReShade's folder in LocalState
    std::wstring base = g_data + L"ReShade";
    CreateDirectoryW(base.c_str(), nullptr);
    WritePrivateProfileStringW(L"INSTALL", L"BasePath", base.c_str(), (g_dir + L"ReShade.ini").c_str());
    std::wstring cfg = base + L"\\ReShade.ini";
    {   // each missing key (2026-11-28: per key, as Set up ReShade may already have made the file with the search paths)
        auto def = [&](const wchar_t* sec, const wchar_t* key, const std::wstring& val) {
            wchar_t cur[8] = L"";
            if (!GetPrivateProfileStringW(sec, key, L"", cur, 8, cfg.c_str())) WritePrivateProfileStringW(sec, key, val.c_str(), cfg.c_str());
        };
        def(L"GENERAL", L"EffectSearchPaths", g_dir + L"reshade-shaders\\Shaders\\**");
        def(L"GENERAL", L"TextureSearchPaths", g_dir + L"reshade-shaders\\Textures\\**");
        def(L"GENERAL", L"IntermediateCachePath", L".\\Cache");
        def(L"GENERAL", L"PresetPath", L".\\ReShadePreset.ini");
        def(L"INPUT", L"KeyOverlay", L"36,0,0,0");
        def(L"GENERAL", L"PerformanceMode", L"0");   // (2026-12-05: on, FH3's two ReShade runtimes recompiled every frame - the
                                                      // mod switches it off at each start too, ghreshade.inc RsPerformanceMode)
    }
    {   // ReShade's depth add-on off unless reshade_depth=1 (as the mods' ghreshade.inc RsDepthSetting; 11-17: VR ran at ~9 fps
        // with the GPU at 10% while it watched every draw; in VR its depth is one eye's at the render size anyway)
        bool depth = GetPrivateProfileIntW(L"settings", L"reshade_depth", 0, g_ini.c_str()) != 0;
        wchar_t cur[1024] = L"";
        GetPrivateProfileStringW(L"ADDON", L"DisabledAddons", L"", cur, 1024, cfg.c_str());
        std::wstring out, s = cur;
        bool had = false;
        for (size_t a = 0; a <= s.size();) {
            size_t e = s.find(L',', a);
            if (e == std::wstring::npos) e = s.size();
            std::wstring item = s.substr(a, e - a);
            if (item == L"Generic Depth") had = true;
            else if (!item.empty()) out += (out.empty() ? L"" : L",") + item;
            a = e + 1;
        }
        if (!depth) out = L"Generic Depth" + std::wstring(out.empty() ? L"" : L",") + out;
        if (had != !depth) WritePrivateProfileStringW(L"ADDON", L"DisabledAddons", out.empty() ? nullptr : out.c_str(), cfg.c_str());
    }
    // the layer manifest: library_path = the proxy (JSON: backslashes doubled)
    std::wstring rsDir = g_dir + L"ReShade";
    CreateDirectoryW(rsDir.c_str(), nullptr);
    {
        std::wstring lib;
        for (wchar_t c : proxy) lib += c == L'\\' ? std::wstring(L"\\\\") : std::wstring(1, c);
        std::wstring j = L"{\r\n\t\"file_format_version\": \"1.0.0\",\r\n\t\"api_layer\": {\r\n\t\t\"name\": \"XR_APILAYER_reshade\",\r\n"
                         L"\t\t\"library_path\": \"" + lib + L"\",\r\n\t\t\"api_version\": \"1.0\",\r\n\t\t\"implementation_version\": \"2\",\r\n"
                         L"\t\t\"description\": \"ReShade (FH3's d3d12.dll), written by GrayHorizon Settings for FH3's sandbox\"\r\n\t}\r\n}\r\n";
        int n = WideCharToMultiByte(CP_UTF8, 0, j.c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string u(n - 1, 0);
        WideCharToMultiByte(CP_UTF8, 0, j.c_str(), -1, u.data(), n, nullptr, nullptr);
        std::wstring json = rsDir + L"\\GrayHorizon_ReShade_XR.json";
        HANDLE f = CreateFileW(json.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        if (f == INVALID_HANDLE_VALUE) return L"ReShade: could not write " + json;
        DWORD w;
        WriteFile(f, u.data(), DWORD(u.size()), &w, nullptr);
        CloseHandle(f);
    }
    // the listing (UTF-8): D|F <tab> size <tab> last write <tab> full path
    std::string out;
    int files = 0;
    std::vector<std::wstring> todo{g_dir + L"reshade-shaders"};
    if (GetFileAttributesW(todo[0].c_str()) == INVALID_FILE_ATTRIBUTES)
        return L"ReShade: set up - but there is no " + todo[0] + L" folder with effects yet (put ReShade's reshade-shaders folder there)";
    while (!todo.empty()) {
        std::wstring d = todo.back();
        todo.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring full = d + L"\\" + fd.cFileName;
            bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (dir) todo.push_back(full); else files++;
            wchar_t head[96];
            swprintf_s(head, L"%c\t%llu\t%llu\t", dir ? L'D' : L'F', (unsigned long long)fd.nFileSizeHigh << 32 | fd.nFileSizeLow,
                       (unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime);
            std::wstring line = head + full + L"\n";
            int n = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, nullptr, 0, nullptr, nullptr);
            std::string u(n - 1, 0);
            WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, u.data(), n, nullptr, nullptr);
            out += u;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::wstring list = base + L"\\gh_files.txt";
    HANDLE f = CreateFileW(list.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return L"ReShade: could not write " + list;
    DWORD w;
    WriteFile(f, out.data(), DWORD(out.size()), &w, nullptr);
    CloseHandle(f);
    return L"ReShade: ready for FH3 (d3d12.dll in place, " + std::to_wstring(files) + L" effect files listed)";
}

// ---- SteamVR's files readable from FH3's sandbox (GitHub #27, 2026-12-03) --------------------------------------------
// SteamVR draws FH3's frames with a renderer that runs INSIDE the game (vrclient_x64.dll), and that renderer reads its
// shaders from <SteamVR>\resources\shaders. FH3 is a Store app in a sandbox, which can only read files that allow
// "ALL APPLICATION PACKAGES" (S-1-15-2-1) to read them. Program Files gives that by default; on the #27 tester's PC the
// SteamVR folder had lost it, the shaders came back empty and the headset showed only the HUD panels. Before each start
// the permissions of SteamVR's files are read (no admin needed); missing on any of them, the player is asked, and an elevated copy of this
// program (--grant-steamvr <folder>) adds read access for Store apps to the folder and everything in it: two icacls
// passes - the inheritable grant on the folders alone gives the files that are already there nothing.
bool g_svrBusy;   // the elevated grant is running (the Start button stays off)

static std::wstring SvrShaderFile(const std::wstring& dir) { return dir + L"\\resources\\shaders\\d3d11\\distort_vs.fxo"; }

// SteamVR folders on this PC (the one SteamVR itself names first), each with the shader file in it
std::vector<std::wstring> SteamVrFolders()
{
    std::vector<std::wstring> c, out;
    wchar_t buf[MAX_PATH * 2];
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH)) {   // openvrpaths.vrpath: "runtime" : [ "C:\\...\\SteamVR" ]
        HANDLE f = CreateFileW((std::wstring(buf) + L"\\openvr\\openvrpaths.vrpath").c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            std::string j(64 * 1024, 0);
            DWORD got = 0;
            ReadFile(f, j.data(), DWORD(j.size()), &got, nullptr);
            CloseHandle(f);
            j.resize(got);
            size_t r = j.find("\"runtime\""), b = r == std::string::npos ? r : j.find('[', r);
            size_t q = b == std::string::npos ? b : j.find('"', b);
            if (q != std::string::npos) {
                std::string p;
                for (size_t i = q + 1; i < j.size() && j[i] != '"'; i++) {
                    if (j[i] == '\\' && i + 1 < j.size()) i++;
                    p += j[i];
                }
                int n = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, buf, MAX_PATH * 2);
                if (n > 1) c.push_back(buf);
            }
        }
    }
    {   // Steam's own folder
        DWORD sz = sizeof(buf);
        if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS)
            c.push_back(std::wstring(buf) + L"\\steamapps\\common\\SteamVR");
    }
    if (GetEnvironmentVariableW(L"ProgramFiles(x86)", buf, MAX_PATH)) c.push_back(std::wstring(buf) + L"\\Steam\\steamapps\\common\\SteamVR");
    for (auto& p : c) {
        for (auto& ch : p) if (ch == L'/') ch = L'\\';
        while (!p.empty() && p.back() == L'\\') p.pop_back();
        wchar_t full[MAX_PATH];
        if (!GetFullPathNameW(p.c_str(), MAX_PATH, full, nullptr)) continue;
        if (GetFileAttributesW(SvrShaderFile(full).c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        bool dup = false;
        for (auto& o : out) dup |= !_wcsicmp(o.c_str(), full);
        if (!dup) out.push_back(full);
    }
    return out;
}

// 1: Store apps may read the file, 0: not, -1: its permissions couldn't be read
int AppPackagesCanRead(const std::wstring& file)
{
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS)
        return -1;
    int ok = dacl ? 0 : 1;   // (no DACL at all: everyone may)
    BYTE sid[SECURITY_MAX_SID_SIZE];
    DWORD sn = sizeof(sid);
    if (dacl && CreateWellKnownSid(WinBuiltinAnyPackageSid, nullptr, sid, &sn)) {
        for (DWORD i = 0; i < dacl->AceCount && !ok; i++) {
            ACE_HEADER* h = nullptr;
            if (!GetAce(dacl, i, (void**)&h) || h->AceType != ACCESS_ALLOWED_ACE_TYPE || (h->AceFlags & INHERIT_ONLY_ACE)) continue;
            auto* a = reinterpret_cast<ACCESS_ALLOWED_ACE*>(h);
            if (EqualSid(&a->SidStart, sid) && (a->Mask & (FILE_READ_DATA | GENERIC_READ | GENERIC_ALL))) ok = 1;
        }
    }
    LocalFree(sd);
    return ok;
}

// The same for all of SteamVR's shaders and its bin folder. One file isn't enough: an update can bring in files without
// the permission beside older ones that have it (12-22: a player with distort_vs.fxo readable and still only the HUD).
// 1: all readable, 0: at least one isn't, -1: no permissions could be read
int SteamVrReadable(const std::wstring& dir)
{
    int good = 0, bad = 0, unknown = 0;
    std::wstring first;
    std::vector<std::wstring> todo = {dir + L"\\resources\\shaders", dir + L"\\bin"};
    while (!todo.empty()) {
        std::wstring d = todo.back();
        todo.pop_back();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((d + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            std::wstring f = d + L"\\" + fd.cFileName;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) todo.push_back(f);
                continue;
            }
            int r = AppPackagesCanRead(f);
            if (r > 0) good++;
            else if (r < 0) unknown++;
            else if (!bad++) first = f;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    StartLog(L"SteamVR access: %ls - of %d files, Store apps can't read %d%ls%ls (permissions unreadable: %d)", dir.c_str(),
             good + bad + unknown, bad, bad ? L", the first " : L"", first.c_str(), unknown);
    return bad ? 0 : good ? 1 : -1;
}

// --grant-steamvr <folder> (elevated): exit code 0 Store apps can read it now, 2 still not, 1 couldn't run
int GrantSteamVrHeadless(const std::wstring& dir)
{
    if (GetFileAttributesW(SvrShaderFile(dir).c_str()) == INVALID_FILE_ATTRIBUTES) {
        StartLog(L"SteamVR access: %ls is not a SteamVR folder - nothing changed", dir.c_str());
        return 1;
    }
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring exe = std::wstring(sys) + L"\\icacls.exe";
    const std::wstring passes[] = {L"\"" + exe + L"\" \"" + dir + L"\" /grant *S-1-15-2-1:(OI)(CI)(RX) /T /C /Q",
                                   L"\"" + exe + L"\" \"" + dir + L"\\*\" /grant *S-1-15-2-1:(RX) /T /C /Q"};
    for (auto& p : passes) {
        std::wstring cmd = p;
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
            StartLog(L"SteamVR access: icacls couldn't be started (%lu)", GetLastError());
            return 1;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        StartLog(L"SteamVR access: %ls -> exit %lu", cmd.c_str(), code);
    }
    int r = SteamVrReadable(dir);
    StartLog(L"SteamVR access: %ls - Store apps %ls read SteamVR's files now", dir.c_str(), r == 1 ? L"CAN" : L"still CAN'T");
    return r == 1 ? 0 : 2;
}

// before each start: check, and offer the fix (FH3 only ever runs on SteamVR)
void SteamVrAccessBeforeStart()
{
    auto dirs = SteamVrFolders();
    if (dirs.empty()) {
        StartLog(L"SteamVR access: no SteamVR folder found - not checked");
        return;
    }
    std::vector<std::wstring> bad;
    for (auto& d : dirs) {
        int r = SteamVrReadable(d);
        StartLog(L"SteamVR access: %ls - %ls", d.c_str(), r == 1 ? L"ok" : r == 0 ? L"Store apps CAN'T read it" : L"permissions unreadable, not checked");
        if (!r) bad.push_back(d);
    }
    for (auto& d : bad) {
        std::wstring q = Tf(L"SteamVR can't read its own files from inside Forza Horizon 3 on this PC, so the headset would show "
                            L"only the HUD panels and no 3D view.\n\nGrayHorizon Settings can fix that by giving Store apps (FH3 is "
                            L"one) read access to the SteamVR folder:\n%s\n\nNothing else is changed. Windows asks for administrator "
                            L"rights. Fix it now?", d.c_str());
        if (MessageBoxW(g_wnd, q.c_str(), L"GrayHorizon Settings", MB_YESNO | MB_ICONWARNING) != IDYES) {
            StartLog(L"SteamVR access: fix declined");
            continue;
        }
        SHELLEXECUTEINFOW se{sizeof(se)};
        se.fMask = SEE_MASK_NOCLOSEPROCESS;
        se.hwnd = g_wnd;
        se.lpVerb = L"runas";
        se.lpFile = g_self.c_str();
        std::wstring args = L"--grant-steamvr \"" + d + L"\" --ini \"" + g_ini + L"\"";
        se.lpParameters = args.c_str();
        se.lpDirectory = g_dir.c_str();
        se.nShow = SW_HIDE;
        if (!ShellExecuteExW(&se) || !se.hProcess) {
            StartLog(L"SteamVR access: the administrator copy didn't start (%lu)", GetLastError());
            continue;
        }
        g_svrBusy = true;
        EnableWindow(GetDlgItem(g_wnd, ID_START), FALSE);
        Status(L"Giving Store apps read access to SteamVR's folder - this takes a little while ...");
        // (the window keeps answering while it runs)
        while (MsgWaitForMultipleObjects(1, &se.hProcess, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
            MSG m;
            while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
                if (m.message == WM_QUIT) {
                    PostQuitMessage(int(m.wParam));
                    break;
                }
                if (!IsDialogMessageW(g_wnd, &m)) {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            }
        }
        CloseHandle(se.hProcess);
        g_svrBusy = false;
        bool ok = SteamVrReadable(d) == 1;
        StartLog(L"SteamVR access: after the fix %ls", ok ? L"ok" : L"STILL MISSING");
        if (!ok)
            MessageBoxW(g_wnd, Tf(L"The SteamVR folder's permissions could not be changed:\n%s\n\ngh3start.log beside gh3vr.log has the details.",
                                  d.c_str()).c_str(), L"GrayHorizon Settings", MB_ICONWARNING);
    }
}

// everything that has to happen outside the sandbox before FH3 starts; false: don't start
bool BeforeFh3Start()
{
    StartLog(L"---- start from %ls", g_self.c_str());
    SteamVrAccessBeforeStart();
    {
        std::wstring rs = ReShadePrepare();   // (also renames a ReShade d3d12.dll away when ReShade is off)
        if (!rs.empty()) StartLog(L"%ls", rs.c_str());
    }
    if (GetPrivateProfileIntW(L"settings", L"openxr_toolkit", 1, g_ini.c_str()))
        StartLog(L"OpenXR Toolkit's settings key for FH3: %ls", GrantToolkitKey() ? L"ok (or the Toolkit isn't installed)" : L"FAILED");
    HANDLE f = CreateFileW((g_data + kStartMarker).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(f, "GrayHorizon Settings\r\n", 22, &w, nullptr);
        CloseHandle(f);
    } else {
        StartLog(L"couldn't write the start marker %ls%ls (%lu)", g_data.c_str(), kStartMarker, GetLastError());
    }
    HANDLE dout = nullptr;
    if (GetPrivateProfileIntW(L"settings", L"dataout_start", 0, g_ini.c_str())) {
        std::wstring exe = DataOutPath();
        if (exe.empty()) {
            StartLog(L"FH3 Data Out: FH3DataOut.exe not found");
            Status(L"FH3 Data Out wasn't started: FH3DataOut.exe isn't beside GrayHorizon Settings (it comes with the GrayHorizon FH3 download).");
        } else if (FindProcess(L"FH3DataOut.exe")) {
            StartLog(L"FH3 Data Out is running already");
        } else {
            std::wstring dir = exe.substr(0, exe.find_last_of(L'\\'));
            std::wstring cmd = L"\"" + exe + L"\"";
            STARTUPINFOW si{sizeof(si)};
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_SHOWMINNOACTIVE;   // never take the focus from the game
            PROCESS_INFORMATION pi{};
            if (CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, dir.c_str(), &si, &pi)) {
                CloseHandle(pi.hThread);
                dout = pi.hProcess;
                StartLog(L"FH3 Data Out started: %ls", exe.c_str());
            } else {
                StartLog(L"FH3 Data Out could not be started (%lu): %ls", GetLastError(), exe.c_str());
            }
        }
    }
    CloseHandle(CreateThread(nullptr, 0, GameWatchThread, dout, 0, nullptr));
    return true;
}

// FH3 with the mod in its own folder: Windows starts the app itself
bool ActivateFh3()
{
    IApplicationActivationManager* act = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&act));
    DWORD pid = 0;
    if (SUCCEEDED(hr)) {
        hr = act->ActivateApplication(kFh3Aumid, nullptr, AO_NONE, &pid);
        act->Release();
    }
    StartLog(L"ActivateApplication %ls: 0x%08lx, pid %lu", kFh3Aumid, hr, pid);
    return SUCCEEDED(hr);
}

// one offer of a desktop shortcut that starts FH3 through this program (HKCU\Software\GrayHorizon fh3_shortcut: asked)
void OfferShortcut()
{
    HKEY k = nullptr;
    DWORD asked = 0, sz = sizeof(asked);
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\GrayHorizon", 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS)
        return;
    if (RegQueryValueExW(k, L"fh3_shortcut", nullptr, nullptr, (BYTE*)&asked, &sz) == ERROR_SUCCESS && asked) {
        RegCloseKey(k);
        return;
    }
    asked = 1;
    RegSetValueExW(k, L"fh3_shortcut", 0, REG_DWORD, (const BYTE*)&asked, sizeof(asked));
    RegCloseKey(k);
    if (MessageBoxW(g_wnd, Tr(L"Forza Horizon 3 now starts from GrayHorizon Settings (the \"Start Forza Horizon 3\" button), so "
                              L"OpenXR Toolkit and FH3 Data Out can work.\n\nPut a \"GrayHorizon FH3\" shortcut on the desktop that "
                              L"starts FH3 this way?"),
                    L"GrayHorizon Settings", MB_YESNO | MB_ICONQUESTION) != IDYES)
        return;
    PWSTR desk = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk))) return;
    std::wstring lnk = std::wstring(desk) + L"\\" + kShortcutName;
    CoTaskMemFree(desk);
    IShellLinkW* sl = nullptr;
    IPersistFile* pf = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&sl));
    if (SUCCEEDED(hr)) {
        sl->SetPath(g_self.c_str());
        sl->SetArguments(L"--start");
        sl->SetWorkingDirectory(g_dir.c_str());
        sl->SetIconLocation(g_self.c_str(), 0);
        sl->SetDescription(Tr(L"Starts Forza Horizon 3 with GrayHorizon VR"));
        hr = sl->QueryInterface(IID_PPV_ARGS(&pf));
        if (SUCCEEDED(hr)) hr = pf->Save(lnk.c_str(), TRUE);
        if (pf) pf->Release();
        sl->Release();
    }
    Status(SUCCEEDED(hr) ? L"The \"GrayHorizon FH3\" shortcut is on the desktop." : L"Couldn't make the desktop shortcut.");
}

// ---- Data Out page (FH3, 2026-11-15) ----------------------------------------------------------------------------
// FH3 Data Out's own settings, kept in FH3DataOut.ini beside FH3DataOut.exe (the file the program reads; people who run
// it on its own can still edit that file). Its format: dest=host:port lines (up to 8), rate=, oxrmc=, screen=, precise=,
// no sections. Saving rewrites those keys and keeps every other line (notes), and destinations past the third.
struct DoVals {
    std::wstring dest[3], rate = L"60";
    bool oxrmc = true, screen = true, precise = true;
    bool operator==(const DoVals& o) const
    {
        return dest[0] == o.dest[0] && dest[1] == o.dest[1] && dest[2] == o.dest[2] && rate == o.rate && oxrmc == o.oxrmc &&
               screen == o.screen && precise == o.precise;
    }
};
DoVals g_doBase;
std::wstring g_doIni;                 // FH3DataOut.ini in use ("" = FH3DataOut.exe not found)
std::vector<std::wstring> g_doExtra;  // destinations past the third, kept as they are

std::vector<std::wstring> DoReadLines(const std::wstring& path)
{
    std::vector<std::wstring> out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    std::string raw;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(f, buf, sizeof(buf), &n, nullptr) && n) raw.append(buf, n);
    CloseHandle(f);
    if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB && (unsigned char)raw[2] == 0xBF) raw.erase(0, 3);
    size_t a = 0;
    while (a < raw.size()) {
        size_t b = raw.find('\n', a);
        std::string l = raw.substr(a, b == std::string::npos ? std::string::npos : b - a);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        int wn = MultiByteToWideChar(CP_UTF8, 0, l.c_str(), int(l.size()), nullptr, 0);
        std::wstring w(size_t(wn), L'\0');
        if (wn) MultiByteToWideChar(CP_UTF8, 0, l.c_str(), int(l.size()), &w[0], wn);
        out.push_back(w);
        if (b == std::string::npos) break;
        a = b + 1;
    }
    return out;
}
bool DoKey(const std::wstring& l, const wchar_t* key, std::wstring* val)
{
    size_t n = wcslen(key);
    if (l.compare(0, n, key) || l.size() <= n || l[n] != L'=') return false;
    if (val) *val = Trim(l.substr(n + 1));
    return true;
}

DoVals DoCollect()
{
    DoVals v;
    for (int i = 0; i < 3; i++) v.dest[i] = Trim(Text(ID_DO_DEST0 + i));
    v.rate = Trim(Text(ID_DO_RATE));
    v.oxrmc = IsDlgButtonChecked(g_wnd, ID_DO_OXRMC) == BST_CHECKED;
    v.screen = IsDlgButtonChecked(g_wnd, ID_DO_SCREEN) == BST_CHECKED;
    v.precise = IsDlgButtonChecked(g_wnd, ID_DO_PRECISE) == BST_CHECKED;
    return v;
}
bool DoDirty() { return GetDlgItem(g_wnd, ID_DO_RATE) && !g_doIni.empty() && !(DoCollect() == g_doBase); }

void DoLoad()
{
    if (!GetDlgItem(g_wnd, ID_DO_RATE)) return;
    std::wstring exe = DataOutPath();
    g_doIni = exe.empty() ? L"" : exe.substr(0, exe.find_last_of(L'\\') + 1) + L"FH3DataOut.ini";
    SetDlgItemTextW(g_wnd, ID_DO_PATH, exe.empty() ? Tr(L"Not found beside GrayHorizon Settings") : exe.c_str());
    DoVals v;
    g_doExtra.clear();
    int d = 0;
    if (!g_doIni.empty())
        for (auto& l : DoReadLines(g_doIni)) {
            std::wstring s = Trim(l), val;
            if (DoKey(s, L"dest", &val)) {
                if (d < 3) v.dest[d++] = val;
                else g_doExtra.push_back(val);
            } else if (DoKey(s, L"rate", &val)) v.rate = val;
            else if (DoKey(s, L"oxrmc", &val)) v.oxrmc = _wtoi(val.c_str()) != 0;
            else if (DoKey(s, L"screen", &val)) v.screen = _wtoi(val.c_str()) != 0;
            else if (DoKey(s, L"precise", &val)) v.precise = _wtoi(val.c_str()) != 0;
        }
    if (!d) v.dest[0] = L"127.0.0.1:8888";   // (the program's own default)
    for (int i = 0; i < 3; i++) SetDlgItemTextW(g_wnd, ID_DO_DEST0 + i, v.dest[i].c_str());
    SetDlgItemTextW(g_wnd, ID_DO_RATE, v.rate.c_str());
    CheckDlgButton(g_wnd, ID_DO_OXRMC, v.oxrmc ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(g_wnd, ID_DO_SCREEN, v.screen ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(g_wnd, ID_DO_PRECISE, v.precise ? BST_CHECKED : BST_UNCHECKED);
    bool on = !g_doIni.empty();
    const int ids[] = {ID_DO_DEST0, ID_DO_DEST0 + 1, ID_DO_DEST0 + 2, ID_DO_RATE, ID_DO_OXRMC, ID_DO_SCREEN, ID_DO_PRECISE};
    for (int id : ids)
        EnableWindow(GetDlgItem(g_wnd, id), on);
    for (int i = 0; i < kCheckN; i++)   // (no program: nothing to start, the box greyed out)
        if (!wcscmp(kChecks[i].key, L"dataout_start")) EnableWindow(GetDlgItem(g_wnd, ID_CHECK0 + i), on);
    g_doBase = v;
}

// a destination as FH3 Data Out takes it: host:port (a name or an IPv4 address, port 1-65535)
bool DoDestOk(const std::wstring& d)
{
    size_t c = d.rfind(L':');
    if (c == std::wstring::npos || !c || c + 1 >= d.size()) return false;
    for (size_t i = c + 1; i < d.size(); i++)
        if (!iswdigit(d[i])) return false;
    int port = _wtoi(d.c_str() + c + 1);
    return port >= 1 && port <= 65535 && d.find(L' ') == std::wstring::npos;
}

// 1 = written, 0 = nothing to do, -1 = not saved (a bad value: said so)
int DoSave(bool quiet)
{
    if (!DoDirty()) return 0;
    DoVals v = DoCollect();
    for (int i = 0; i < 3; i++)
        if (!v.dest[i].empty() && !DoDestOk(v.dest[i])) {
            if (g_autoSaving) Status(Tf(L"Not saved yet: FH3 Data Out \"%s\" is not a destination (address:port).", v.dest[i].c_str()).c_str());
            else if (!quiet) {
                MessageBoxW(g_wnd, Tf(L"FH3 Data Out: \"%s\" is not a destination.\n\nWrite it as address:port, for example "
                                      L"127.0.0.1:8888 (this PC) or 192.168.1.20:20777.", v.dest[i].c_str()).c_str(), L"GrayHorizon Settings", MB_ICONWARNING);
                FocusControl(ID_DO_DEST0 + i);
            }
            return -1;
        }
    double r = _wtof(v.rate.c_str());
    if (!(r >= 1 && r <= 1000)) {
        if (g_autoSaving) Status(L"Not saved yet: FH3 Data Out packets per second is 1 to 1000.");
        else if (!quiet) {
            MessageBoxW(g_wnd, Tr(L"FH3 Data Out: packets per second is 1 to 1000 (60 is the games' own rate)."), L"GrayHorizon Settings", MB_ICONWARNING);
            FocusControl(ID_DO_RATE);
        }
        return -1;
    }
    std::vector<std::wstring> keep;   // the file's other lines (notes) stay where they were
    for (auto& l : DoReadLines(g_doIni)) {
        std::wstring s = Trim(l);
        if (DoKey(s, L"dest", nullptr) || DoKey(s, L"rate", nullptr) || DoKey(s, L"oxrmc", nullptr) || DoKey(s, L"screen", nullptr) ||
            DoKey(s, L"precise", nullptr))
            continue;
        keep.push_back(l);
    }
    while (!keep.empty() && Trim(keep.back()).empty()) keep.pop_back();
    if (keep.empty()) keep.push_back(L"; FH3 Data Out settings (GrayHorizon Settings' Data Out page writes them; editing here works too)");
    for (int i = 0; i < 3; i++)
        if (!v.dest[i].empty()) keep.push_back(L"dest=" + v.dest[i]);
    for (auto& e : g_doExtra) keep.push_back(L"dest=" + e);
    keep.push_back(L"rate=" + v.rate);
    keep.push_back(std::wstring(L"oxrmc=") + (v.oxrmc ? L"1" : L"0"));
    keep.push_back(std::wstring(L"screen=") + (v.screen ? L"1" : L"0"));
    keep.push_back(std::wstring(L"precise=") + (v.precise ? L"1" : L"0"));
    std::string out;
    for (auto& l : keep) {
        int n = WideCharToMultiByte(CP_UTF8, 0, l.c_str(), int(l.size()), nullptr, 0, nullptr, nullptr);
        std::string a(size_t(n), '\0');
        if (n) WideCharToMultiByte(CP_UTF8, 0, l.c_str(), int(l.size()), &a[0], n, nullptr, nullptr);
        out += a + "\r\n";
    }
    HANDLE f = CreateFileW(g_doIni.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    DWORD w = 0;
    bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, out.data(), DWORD(out.size()), &w, nullptr) && w == out.size();
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (!ok) {
        if (!quiet) MessageBoxW(g_wnd, (L"Couldn't write " + g_doIni).c_str(), L"GrayHorizon Settings", MB_ICONWARNING);
        return -1;
    }
    g_doBase = v;
    return 1;
}

// FH3: started by the mod, this program is in FH3's app sandbox (its temp folder is ...\Packages\<family>\AC\Temp),
// where starting Notepad does nothing - the "Open ..." buttons were dead there (2026-10-28). Windows' app launcher
// (Windows.System.Launcher) is the sandbox's way: it opens the file with its usual program. On a thread of its own
// (the calls wait), and the folder in Explorer if the file itself cannot be handed over.
bool InSandbox()
{
    wchar_t t[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, t);
    return n > 0 && n < MAX_PATH && wcsstr(t, L"\\AC\\Temp");
}
DWORD WINAPI OpenSandboxed(LPVOID arg)
{
    std::wstring* p = static_cast<std::wstring*>(arg);
    bool ok = false;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        auto file = winrt::Windows::Storage::StorageFile::GetFileFromPathAsync(*p).get();
        ok = winrt::Windows::System::Launcher::LaunchFileAsync(file).get();
        if (!ok) {
            std::wstring dir = p->substr(0, p->find_last_of(L'\\'));
            ok = winrt::Windows::System::Launcher::LaunchFolderPathAsync(dir).get();
        }
    } catch (...) {
        ok = false;
    }
    if (!ok) PostMessageW(g_wnd, WM_APP + 7, 0, 0);   // the window says so (WndProc)
    delete p;
    return 0;
}
void Open(const wchar_t* name)
{
    std::wstring p = g_data + name;
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) {
        Status(Tf(L"%s is not there yet - the mod writes it while the game runs.", name).c_str());
        return;
    }
    if (InSandbox()) {
        CloseHandle(CreateThread(nullptr, 0, OpenSandboxed, new std::wstring(p), 0, nullptr));
        return;
    }
    ShellExecuteW(g_wnd, L"open", L"notepad.exe", (L"\"" + p + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

// FH3: wider than the others (604): its eight tabs keep their icons only at this width (GrayHorizon 2026-12-13). Measured per
// language (longest tab word + icon, x 8): English / Spanish / French / Chinese ~710, Japanese ~740, German ~780 ("Tastenkürzel"),
// (2026-12-13 translations) Japanese "ゲームパッド" and Spanish "Herramientas" are the longest: 840 fits them.
const int kFormW = 840, kPageW = 720, kPad = 12, kKpiH = 56, kGraphH = 100, kLiveMinLines = 12;
int g_liveBtnRes;   // the Status panel's top right, kept for the performance summary button (pixels; 2026-12-17, GrayHorizon)   // the window is one page wide
// (604: the live status text's 80 columns of 13 px Consolas and the margins. The form was 560 with the live panel beside
// it until 2026-12-05; the live status is the Status page now.)

// ---- live status: what the mod publishes while the game runs (the same block as in the mods' camhook.cpp)
struct FhvrLive {
    DWORD magic;              // 'FHVL'
    DWORD size;
    DWORD pid;
    volatile LONG seq;        // odd while the mod writes
    volatile LONG toggle;     // the status hotkey: +1 per press
    float fps, pairs, target, gpu;
    DWORD textLen;
    char text[16000];
};
const FhvrLive* g_liveMem;
HWND g_liveWnd;
HFONT g_mono;
bool g_liveMode;              // started by the mod (--live)
HWND g_fgAtStart;             // the window that had the focus when this one appeared (the game)
struct LiveSample { float pairs, gpu, target; };
std::deque<LiveSample> g_hist;    // one per status update of the mod (1 s), newest last
const size_t kHistN = 180;
std::string g_liveText;
std::wstring g_liveVerdict;   // the mod's performance verdict, taken out of g_liveText
LONG g_liveSeq = -1, g_liveToggle;
ULONGLONG g_liveSeenMs;
float g_liveFps, g_livePairs, g_liveTarget, g_liveGpu = -1.f;

std::wstring IniBase()
{
    std::wstring b = g_mod->ini;
    size_t dot = b.find_last_of(L'.');
    return dot == std::wstring::npos ? b : b.substr(0, dot);
}

bool IsFh3() { return g_mod && g_mod->ini[2] == L'3'; }

// The mod's live status block. FH3's mod runs in an AppContainer: "Local\..." there is the sandbox's own namespace,
// which a desktop program reaches by its full name (AppContainerNamedObjects\<the package's SID>\...). Started by
// the mod, this program is inside that sandbox too, and "Local\" works as it is.
// FH3's sandbox SID straight from the running game's token (2026-11-14): derived from the package name, the SID is
// right only when this program is not itself packaged - in a packaged context Windows derives a CHILD SID (11 parts
// instead of 7) and the object path came out wrong, so a Settings started on its own never saw the live status.
PSID Fh3TokenSid()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    PROCESSENTRY32W e{sizeof(e)};
    DWORD pid = 0;
    for (BOOL more = Process32FirstW(snap, &e); more && !pid; more = Process32NextW(snap, &e))
        if (!_wcsicmp(e.szExeFile, L"forza_x64_release_final.exe")) pid = e.th32ProcessID;
    CloseHandle(snap);
    if (!pid) return nullptr;
    PSID out = nullptr;
    HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid), tok = nullptr;
    if (ph && OpenProcessToken(ph, TOKEN_QUERY, &tok)) {
        BYTE buf[256];
        DWORD len = 0;
        if (GetTokenInformation(tok, TokenAppContainerSid, buf, sizeof(buf), &len)) {
            PSID sid = reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(buf)->TokenAppContainer;
            if (sid && IsValidSid(sid)) {
                DWORD n = GetLengthSid(sid);
                out = LocalAlloc(LMEM_FIXED, n);
                if (out && !CopySid(n, out, sid)) LocalFree(out), out = nullptr;
            }
        }
        CloseHandle(tok);
    }
    if (ph) CloseHandle(ph);
    return out;
}

HANDLE OpenLiveMapping()
{
    std::wstring name = L"FHVR_live_" + IniBase();
    HANDLE m = OpenFileMappingW(FILE_MAP_READ, FALSE, (L"Local\\" + name).c_str());
    if (m || !IsFh3()) return m;
    wchar_t path[MAX_PATH];
    ULONG len = 0;
    if (PSID sid = Fh3TokenSid()) {   // the game's own sandbox (see Fh3TokenSid)
        if (GetAppContainerNamedObjectPath(nullptr, sid, MAX_PATH, path, &len)) m = OpenFileMappingW(FILE_MAP_READ, FALSE, (std::wstring(path) + L"\\" + name).c_str());
        LocalFree(sid);
        if (m) return m;
    }
    PSID sid = nullptr;   // (the game not found by name: derived from the package name, as before)
    if (FAILED(DeriveAppContainerSidFromAppContainerName(L"microsoft.opuspg_8wekyb3d8bbwe", &sid))) return nullptr;
    if (GetAppContainerNamedObjectPath(nullptr, sid, MAX_PATH, path, &len)) m = OpenFileMappingW(FILE_MAP_READ, FALSE, (std::wstring(path) + L"\\" + name).c_str());
    FreeSid(sid);
    return m;
}

void LivePoll()
{
    ULONGLONG now = GetTickCount64();
    if (!g_liveMem) {
        HANDLE m = OpenLiveMapping();
        if (m) {
            g_liveMem = static_cast<const FhvrLive*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
            if (!g_liveMem) CloseHandle(m);
            else g_liveToggle = g_liveMem->toggle;
        }
    }
    if (g_liveMem && g_liveMem->magic == 0x4C564846) {
        for (int tries = 0; tries < 4; tries++) {
            LONG s1 = g_liveMem->seq;
            if (s1 & 1) {
                Sleep(1);
                continue;
            }
            DWORD n = g_liveMem->textLen;
            if (n > sizeof(g_liveMem->text) - 1) n = sizeof(g_liveMem->text) - 1;
            std::string t(g_liveMem->text, n);
            float fps = g_liveMem->fps, pairs = g_liveMem->pairs, target = g_liveMem->target, gpu = g_liveMem->gpu;
            if (g_liveMem->seq != s1) continue;
            if (s1 != g_liveSeq) {
                g_liveSeq = s1;
                g_liveSeenMs = now;
                // the mod pads each line to 96 columns: with word wrap the padding made a blank line after every one
                std::string c;
                c.reserve(t.size());
                for (char ch : t) {
                    if (ch == '\r') continue;
                    if (ch == '\n')
                        while (!c.empty() && c.back() == ' ') c.pop_back();
                    c += ch;
                }
                t.swap(c);
                // the verdict ("Limited by the CPU: ...") is shown on its own, in yellow under the graph: the mod's
                // "Summary:" line, or with a 1.1.1 mod the end of its "Last min:" line after " - "
                std::string verdict;
                size_t p = t.find("\n Summary:");
                if (p != std::string::npos) {
                    size_t e = t.find('\n', p + 1);
                    verdict = t.substr(p + 10, e == std::string::npos ? std::string::npos : e - p - 10);
                    t.erase(p, e == std::string::npos ? std::string::npos : e - p);
                } else if ((p = t.find("\n Last min:")) != std::string::npos) {
                    size_t e = t.find('\n', p + 1), d = t.find(" - ", p);
                    if (d != std::string::npos && (e == std::string::npos || d < e)) {
                        verdict = t.substr(d + 3, e == std::string::npos ? std::string::npos : e - d - 3);
                        t.erase(d, e == std::string::npos ? std::string::npos : e - d);
                    }
                }
                while (!verdict.empty() && verdict.front() == ' ') verdict.erase(verdict.begin());
                g_liveVerdict.assign(verdict.begin(), verdict.end());   // (ASCII from the mod)
                g_liveText.swap(t);
                g_liveFps = fps, g_livePairs = pairs, g_liveTarget = target, g_liveGpu = gpu;
                g_hist.push_back({pairs, gpu, target});
                while (g_hist.size() > kHistN) g_hist.pop_front();
            }
            break;
        }
        LONG tg = g_liveMem->toggle;
        if (tg != g_liveToggle) {   // the status hotkey in the game: never take the focus from it
            g_liveToggle = tg;
            bool show = IsIconic(g_wnd) || !IsWindowVisible(g_wnd);
            if (show) ShowPage(PG_STATUS);   // (shown to see the status: that page)
            ShowWindow(g_wnd, show ? SW_SHOWNOACTIVATE : SW_SHOWMINNOACTIVE);
        }
    }
    if (g_liveWnd && g_page == PG_STATUS && !IsIconic(g_wnd)) InvalidateRect(g_liveWnd, nullptr, FALSE);
}

// The saved settings, for the Status page while the game is not running (2026-12-11, a player asked to see the size per
// eye and the render size without starting the game): the values this window loaded, in the mod's status format so the
// same cards show them. Read only - they are changed in the headset menu on the Picture page.
std::wstring SavedText()
{
    if (!g_wnd || !GetDlgItem(g_wnd, ID_SIZETXT)) return L"";
    std::wstring t = L" saved settings - status\n";   // (the title line: the cards skip it)
    auto row = [&](const wchar_t* label, const std::wstring& v) { if (!v.empty()) t += std::wstring(L" ") + Tr(label) + L": " + v + L"\n"; };
    auto combo = [](int id) {   // the choice's name without its note in brackets
        std::wstring s = Text(id);
        size_t br = s.find(L" (");
        return br == std::wstring::npos ? s : s.substr(0, br);
    };
    auto on = [](const wchar_t* key) {
        for (int i = 0; i < kCheckN; i++)
            if (!wcscmp(kChecks[i].key, key)) return IsDlgButtonChecked(g_wnd, ID_CHECK0 + i) == BST_CHECKED;
        return false;
    };
    t += L" == HEADSET ==\n";
    std::wstring hs = g_headset.empty() ? L"" : Get(HsSec().c_str(), L"name", L"");
    if (hs.empty() && !g_headset.empty()) {   // L57_R46_U52_D52: its field of view
        hs = g_headset;
        for (auto& c : hs) if (c == L'_') c = L' ';
        hs = Tf(L"field of view %s deg", hs.c_str());
    }
    row(L"Headset", hs.empty() ? Tr(L"not seen in VR yet") : hs);
    t += L" == PICTURE ==\n";
    std::wstring sz = Text(ID_SIZETXT), sz2;
    size_t nl = sz.find(L'\n');
    if (nl != std::wstring::npos) sz2 = sz.substr(nl + 1), sz.resize(nl);
    while (!sz.empty() && sz.back() == L'.') sz.pop_back();
    while (!sz2.empty() && sz2.back() == L'.') sz2.pop_back();
    row(L"Size per eye", sz);
    row(L"Render", sz2);
    if (TuneActive() || (Sel(ID_RES) == 0 && g_fullW) || (TuneMine() && Get(L"tune", L"done", L"") == L"1")) row(L"Learning mode", Text(ID_TUNETXT));
    row(L"Anti-aliasing", combo(ID_AA));
    std::wstring fr = Tr(HalfOn() ? L"Half rate" : L"Full rate");
    if (HalfOn() && on(L"frame_gen")) fr += std::wstring(L", ") + Tr(L"frame generation");
    row(L"Frame rate", fr);
    row(L"Foveated rendering", combo(ID_FOV));
    if (g_mod->trim) {
        std::wstring tr;
        const struct { int id; const wchar_t* side; } sides[] = {{ID_TRIMT, L"top"}, {ID_TRIMB, L"bottom"}, {ID_TRIMI, L"inner"}, {ID_TRIMO, L"outer"}};
        for (auto& s : sides) {
            int v = _wtoi(Text(s.id).c_str());
            if (v > 0) tr += (tr.empty() ? L"" : L", ") + Tf(L"%s %d%%", Tr(s.side), v);
        }
        row(L"Picture trim", tr.empty() ? Tr(L"none") : tr);
    }
    return t;
}

LRESULT CALLBACK LiveProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ERASEBKGND) return 1;
    if (m != WM_PAINT) return DefWindowProcW(h, m, w, l);
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    HBRUSH bg = CreateSolidBrush(RGB(14, 18, 24));   // (a shade below the window's own, with a thin frame: it was black with a sunken edge)
    FillRect(mem, &rc, bg);
    DeleteObject(bg);
    HGDIOBJ oldFont = SelectObject(mem, g_mono);
    SetBkMode(mem, TRANSPARENT);
    bool live = g_liveSeenMs && GetTickCount64() - g_liveSeenMs < 4000;
    const COLORREF cText = RGB(204, 204, 204), cDim = RGB(120, 120, 120), cPairs = RGB(90, 215, 125), cGpu = RGB(240, 165, 60);
    int pad = S(10), lh = S(16);
    wchar_t t[200];
    int kpiH = S(kKpiH);
    int colW = rc.right > 2 * pad + g_liveBtnRes ? (rc.right - 2 * pad - g_liveBtnRes) / 2 : S(40);   // (the button at the right)
    if (!live) {
        SelectObject(mem, g_font);
        SetTextColor(mem, cDim);
        RECT nr{pad, S(6), rc.right - pad - g_liveBtnRes, kpiH};
        DrawTextW(mem, Tr(g_liveSeenMs ? L"The game has ended. This is the last status it sent."
                                       : L"The game is not running. These are your saved settings; the live status shows here while it runs."),
                  -1, &nr, DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
    } else {
        // (a "rate" box went: Full / Short against the headset's rate was too unreliable to show)
        wchar_t pairs[32], gpu[32];
        swprintf_s(pairs, L"%.0f", g_livePairs);
        if (g_liveGpu >= 0.f) swprintf_s(gpu, L"%.0f%%", g_liveGpu);
        else wcscpy_s(gpu, L"-");
        struct Kpi { const wchar_t* num; const wchar_t* sub; COLORREF col; };
        Kpi kpis[2] = {{pairs, Tr(L"pairs/s"), cPairs}, {gpu, L"GPU", g_liveGpu >= 0.f ? cGpu : cDim}};
        SelectObject(mem, g_kpi ? g_kpi : g_font);
        for (int i = 0; i < 2; i++) {
            RECT r{pad + i * colW, S(2), pad + (i + 1) * colW, S(36)};
            SetTextColor(mem, kpis[i].col);
            DrawTextW(mem, kpis[i].num, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(mem, g_small ? g_small : g_font);
        for (int i = 0; i < 2; i++) {
            RECT r{pad + i * colW, S(36), pad + (i + 1) * colW, kpiH};
            SetTextColor(mem, cDim);
            DrawTextW(mem, kpis[i].sub, -1, &r, DT_CENTER | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        }
    }
    // graph: the last 3 minutes, newest at the right. Right under it, always, the mod's status text: the most useful
    // part when something is wrong, and players did not find it behind a click (it had a "Details" heading, gone 2026-10-24).
    int graphTop = kpiH + S(4);
    bool graph = live || !g_hist.empty();   // (nothing arrived yet: no empty graph - the saved settings move up)
    int graphBottom = graph ? graphTop + S(kGraphH) : graphTop - S(6);
    if (graphBottom > rc.bottom - S(24)) graphBottom = rc.bottom - S(24);
    if (graph && graphBottom < graphTop + S(20)) graphBottom = graphTop + S(20);
    if (graph) {
    SelectObject(mem, g_mono);
    RECT g{pad, graphTop, rc.right - pad, graphBottom};
    HPEN frame = CreatePen(PS_SOLID, 1, RGB(50, 60, 74)), grid = CreatePen(PS_DOT, 1, RGB(34, 42, 54));
    HGDIOBJ oldPen = SelectObject(mem, grid);
    for (int i = 1; i < 4; i++) {
        int gy = g.top + (g.bottom - g.top) * i / 4;
        MoveToEx(mem, g.left, gy, nullptr);
        LineTo(mem, g.right, gy);
    }
    SelectObject(mem, frame);
    HGDIOBJ oldBrush = SelectObject(mem, GetStockObject(NULL_BRUSH));
    Rectangle(mem, g.left, g.top, g.right, g.bottom);
    float top = 80.f;
    for (auto& sm : g_hist) {
        if (sm.target * 1.15f > top) top = sm.target * 1.15f;
        if (sm.pairs * 1.05f > top) top = sm.pairs * 1.05f;
    }
    int gw = g.right - g.left - 2, gh = g.bottom - g.top - 2;
    auto px = [&](size_t i) { return g.left + 1 + int(double(gw) * double(kHistN - g_hist.size() + i) / double(kHistN - 1)); };
    auto py = [&](float v, float full) {
        float f = v / full;
        if (f < 0.f) f = 0.f;
        if (f > 1.f) f = 1.f;
        return g.bottom - 1 - int(float(gh) * f);
    };
    if (!g_hist.empty()) {
        float tg = g_hist.back().target;
        if (tg > 0.f) {
            HPEN tp = CreatePen(PS_DASH, 1, cDim);
            SelectObject(mem, tp);
            MoveToEx(mem, g.left + 1, py(tg, top), nullptr);
            LineTo(mem, g.right - 1, py(tg, top));
            SelectObject(mem, frame);
            DeleteObject(tp);
        }
        for (int pass = 0; pass < 2; pass++) {   // GPU in %, then pairs/s on top
            HPEN lp = CreatePen(PS_SOLID, S(2), pass ? cPairs : cGpu);
            SelectObject(mem, lp);
            bool down = false;
            for (size_t i = 0; i < g_hist.size(); i++) {
                float v = pass ? g_hist[i].pairs : g_hist[i].gpu;
                if (v < 0.f) {
                    down = false;
                    continue;
                }
                int X = px(i), Y = py(v, pass ? top : 100.f);
                if (down) LineTo(mem, X, Y);
                else MoveToEx(mem, X, Y, nullptr);
                down = true;
            }
            SelectObject(mem, frame);
            DeleteObject(lp);
        }
    }
    SelectObject(mem, oldBrush);
    SelectObject(mem, oldPen);
    DeleteObject(frame);
    DeleteObject(grid);
    SetTextColor(mem, cDim);
    swprintf_s(t, L"%.0f", top);
    TextOutW(mem, g.left + S(4), g.top + S(2), t, lstrlenW(t));
    TextOutW(mem, g.right - S(40), g.top + S(2), L"100%", 4);
    {   // (translated, 2026-11-26: "now" right-aligned by its own width)
        const wchar_t *ago = Tr(L"3 min ago"), *nw = Tr(L"now");
        SIZE ns{};
        GetTextExtentPoint32W(mem, nw, lstrlenW(nw), &ns);
        TextOutW(mem, g.left + S(4), g.bottom - lh - S(1), ago, lstrlenW(ago));
        TextOutW(mem, g.right - S(6) - ns.cx, g.bottom - lh - S(1), nw, lstrlenW(nw));
    }
    }   // (graph)
    {   // (2026-12-11, GrayHorizon's mockup: the mod's status as cards - one per section of its text, name and value columns)
        int ty = graphBottom + S(6);
        if (!g_liveVerdict.empty()) {
            SelectObject(mem, g_bold ? g_bold : g_font);
            SetTextColor(mem, live ? RGB(245, 205, 70) : cDim);
            RECT vr{pad + S(2), ty, rc.right - pad, ty + S(28)};
            DrawTextW(mem, g_liveVerdict.c_str(), -1, &vr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        if (!g_liveVerdict.empty()) ty += S(34);
        SelectObject(mem, g_font);
        std::wstring saved = g_liveText.empty() ? SavedText() : L"";
        if (g_liveText.empty() && saved.empty()) {
            SetTextColor(mem, cDim);
            RECT nr{pad, ty, rc.right - pad, rc.bottom - S(4)};
            DrawTextW(mem, Tr(L"No status has arrived yet."), -1, &nr, DT_LEFT | DT_TOP | DT_NOPREFIX);
        } else {
            struct Row { std::wstring label, value; };
            struct Sec { std::wstring name; std::vector<Row> rows; };
            std::vector<Sec> secs(1);
            std::wstring all = saved;
            if (all.empty()) {
                int wn = MultiByteToWideChar(CP_ACP, 0, g_liveText.c_str(), int(g_liveText.size()), nullptr, 0);
                all.assign(size_t(wn), L'\0');
                MultiByteToWideChar(CP_ACP, 0, g_liveText.c_str(), int(g_liveText.size()), all.data(), wn);
            }
            auto trim = [](std::wstring s) {
                while (!s.empty() && (s.back() == L' ' || s.back() == L'\r' || s.back() == L'\t')) s.pop_back();
                size_t i = 0;
                while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) i++;
                return s.substr(i);
            };
            // "a   b  |  c": the mod's column gaps and bars become dots
            auto pretty = [&](const std::wstring& v) {
                std::wstring o;
                for (size_t i = 0; i < v.size();) {
                    size_t j = i;
                    while (j < v.size() && v[j] == L' ') j++;
                    bool bar = j < v.size() && v[j] == L'|' && j > i;
                    if (bar) { j++; while (j < v.size() && v[j] == L' ') j++; }
                    if (bar || j - i >= 3) { if (!o.empty() && j < v.size()) o += L" \x2022 "; i = j; continue; }
                    if (j > i) { o.append(j - i, L' '); i = j; continue; }
                    o += v[i++];
                }
                return o;
            };
            struct Name { const wchar_t *from, *to; };
            static const Name kLabels[] = {{L"VR", L"Runtime"}, {L"Last min", L"Last minute"},
                                           {L"Motion compensation layer (OXRMC)", L"Motion comp (OXRMC)"}};
            static const Name kSecs[] = {{L"VR", L"VR & HEADSET"}, {L"VIDEO", L"VIDEO & OPTICS"}};
            size_t at = 0;
            bool first = true;
            while (at <= all.size()) {
                size_t e = all.find(L'\n', at);
                std::wstring ln = trim(all.substr(at, e == std::wstring::npos ? std::wstring::npos : e - at));
                at = e == std::wstring::npos ? all.size() + 1 : e + 1;
                if (ln.empty()) continue;
                if (first && secs.size() == 1 && ln.find(L"status") != std::wstring::npos) { first = false; continue; }   // (the mod's title line)
                first = false;
                if (ln.compare(0, 2, L"==") == 0) {
                    std::wstring n = ln;
                    while (!n.empty() && (n.back() == L'=' || n.back() == L' ')) n.pop_back();
                    n = trim(n.substr(n.find_first_not_of(L'=') == std::wstring::npos ? n.size() : n.find_first_not_of(L'=')));
                    for (auto& s : kSecs) if (n == s.from) n = s.to;
                    secs.push_back({n, {}});
                    continue;
                }
                Row r;
                size_t c = ln.find(L':');
                if (c != std::wstring::npos && c < 40 && c + 1 < ln.size() && ln[c + 1] == L' ') {
                    r.label = trim(ln.substr(0, c)), r.value = pretty(trim(ln.substr(c + 1)));
                    for (auto& s : kLabels) if (r.label == s.from) r.label = s.to;
                } else r.value = pretty(ln);
                // (GrayHorizon, 2026-12-11) dropped: "resolution=..." (no longer used), "not drawn" after the trim, and the
                // per-eye mode (always canted since 1.3.0) - its "Stable camera: ..." part becomes a row of its own
                {
                    std::vector<std::wstring> part;
                    for (size_t i = 0;;) {
                        size_t d = r.value.find(L" \x2022 ", i);
                        part.push_back(r.value.substr(i, d == std::wstring::npos ? std::wstring::npos : d - i));
                        if (d == std::wstring::npos) break;
                        i = d + 3;
                    }
                    std::wstring keep;
                    Row extra;
                    for (auto& q : part) {
                        if (q.find(L"resolution=") != std::wstring::npos) continue;
                        if (r.label == L"Per-eye rendering") {
                            if (q.compare(0, 14, L"Stable camera:") == 0) extra.label = L"Stable camera", extra.value = trim(q.substr(14));
                            continue;
                        }
                        if (!keep.empty()) keep += L" \x2022 ";
                        keep += q;
                    }
                    if (r.label == L"Picture trim" && keep.size() > 10 && keep.compare(keep.size() - 10, 10, L" not drawn") == 0)
                        keep.resize(keep.size() - 10);
                    r.value = keep;
                    if (!r.value.empty()) secs.back().rows.push_back(r);
                    if (!extra.label.empty()) secs.back().rows.push_back(extra);
                }
            }
            {   // the rows in the window's language (2026-12-13, GrayHorizon): the mod writes its status in English; the section
                // names, row names and the fixed values ("ON", "loaded" ...) are looked up, each part between dots on its own
                static const wchar_t* const kStatusWords[] = {
                    N_(L"HEADSET"), N_(L"PICTURE"), N_(L"VR & HEADSET"), N_(L"PERFORMANCE"), N_(L"VIDEO & OPTICS"), N_(L"PANELS AND SEAT"),
                    N_(L"Runtime"), N_(L"View"), N_(L"Headset"), N_(L"Headset id"), N_(L"Motion comp (OXRMC)"), N_(L"Speed"),
                    N_(L"Last minute"), N_(L"Summary"), N_(L"Suggested"), N_(L"Render"), N_(L"Detail distances"), N_(L"Picture trim"),
                    N_(L"Stable camera"), N_(L"Anti-aliasing"), N_(L"Foveated rendering"), N_(L"HUD elements"), N_(L"Car"),
                    N_(L"Seat offset"), N_(L"ON"), N_(L"off"), N_(L"loaded"), N_(L"not loaded"), N_(L"for this car"), N_(L"default"),
                    N_(L"waiting for the game to load (VR starts a few seconds after)"),
                    N_(L"no headset found - playing on the monitor (VR key to retry)"), N_(L"FLAT VIEW (flat view key to return to 3D)")};
                (void)kStatusWords;
                auto tr = [](std::wstring& w) { std::wstring t = Tr(w.c_str()); w = t; };
                for (auto& s : secs) {
                    tr(s.name);
                    for (auto& r : s.rows) {
                        if (!r.label.empty()) tr(r.label);
                        std::wstring o;
                        for (size_t i = 0;;) {
                            size_t d = r.value.find(L" \x2022 ", i);
                            std::wstring q = r.value.substr(i, d == std::wstring::npos ? std::wstring::npos : d - i);
                            tr(q);
                            o += q;
                            if (d == std::wstring::npos) break;
                            o += L" \x2022 ";
                            i = d + 3;
                        }
                        r.value = o;
                    }
                }
            }
            // the tightest that fits the panel: row padding, then the smaller font (GrayHorizon's 2026-12-11 mockup at the
            // window's own height - VIDEO ran off the bottom with a full FH5 status)
            int rowPad = S(10), headH = S(34), gap = S(8);
            HFONT rowF = g_font;
            SelectObject(mem, rowF);
            int labW = 0;
            for (auto& s : secs)
                for (auto& r : s.rows) {
                    SIZE z{};
                    GetTextExtentPoint32W(mem, r.label.c_str(), int(r.label.size()), &z);
                    if (z.cx > labW) labW = z.cx;
                }
            int cardL = pad, cardR = rc.right - pad, inL = cardL + S(16);
            if (labW > (cardR - cardL) * 2 / 5) labW = (cardR - cardL) * 2 / 5;
            int valL = inL + S(16) + labW + S(18), valR = cardR - S(14);
            TEXTMETRICW tm{};
            GetTextMetricsW(mem, &tm);
            int flh = tm.tmHeight;
            // a value, word-wrapped: the parts in brackets and the dots dimmer; returns its height
            auto value = [&](const std::wstring& v, int x0, int y0, int right, bool draw) {
                int x = x0, y = y0, depth = 0;
                SIZE sp{};
                GetTextExtentPoint32W(mem, L" ", 1, &sp);
                for (size_t i = 0; i < v.size();) {
                    if (v[i] == L' ') { i++; continue; }
                    size_t j = v.find(L' ', i);
                    if (j == std::wstring::npos) j = v.size();
                    SIZE z{};
                    GetTextExtentPoint32W(mem, v.c_str() + i, int(j - i), &z);
                    if (x > x0 && x + sp.cx + z.cx > right) x = x0, y += flh;
                    else if (x > x0) x += sp.cx;
                    bool dim = depth > 0 || v[i] == L'(' || v[i] == 0x2022;
                    for (size_t k = i; k < j; k++) depth += v[k] == L'(' ? 1 : v[k] == L')' ? -1 : 0;
                    if (depth < 0) depth = 0;
                    if (draw) {
                        SetTextColor(mem, !live ? cDim : dim ? RGB(130, 140, 156) : RGB(232, 236, 242));
                        TextOutW(mem, x, y, v.c_str() + i, int(j - i));
                    }
                    x += z.cx, i = j;
                }
                return y + flh - y0;
            };
            auto measure = [&]() {
                int tot = 0;
                for (auto& s : secs) {
                    if (s.rows.empty()) continue;
                    tot += (s.name.empty() ? S(8) : headH) + S(6) + gap;
                    for (auto& r : s.rows) tot += value(r.value, r.label.empty() ? inL : valL, 0, valR, false) + rowPad;
                }
                return tot;
            };
            struct Fit { int pad, head, gap; bool smallFont; };
            const Fit fits[] = {{10, 34, 8, false}, {9, 33, 8, false}, {8, 32, 7, false}, {7, 31, 6, false}, {6, 30, 6, false},
                                {4, 28, 6, true}, {2, 24, 4, true}};
            for (auto& f : fits) {
                rowPad = S(f.pad), headH = S(f.head), gap = S(f.gap);
                rowF = f.smallFont && g_small ? g_small : g_font;
                SelectObject(mem, rowF);
                GetTextMetricsW(mem, &tm);
                flh = tm.tmHeight;
                if (ty + measure() <= rc.bottom - S(4)) break;
            }
            HBRUSH cardBg = CreateSolidBrush(RGB(26, 32, 41));
            HPEN cardEdge = CreatePen(PS_SOLID, 1, RGB(44, 52, 64)), rowLine = CreatePen(PS_SOLID, 1, RGB(38, 46, 58));
            HFONT headF = GhBoldOf(g_small ? g_small : g_font);
            for (auto& s : secs) {
                if (s.rows.empty()) continue;
                // measured first, then the card behind, then its lines
                int h = s.name.empty() ? S(8) : headH;
                std::vector<int> rh;
                for (auto& r : s.rows) {
                    int vh = value(r.value, r.label.empty() ? inL : valL, 0, valR, false);
                    rh.push_back(vh + rowPad);
                    h += vh + rowPad;
                }
                h += S(6);
                SelectObject(mem, cardBg);
                SelectObject(mem, cardEdge);
                RoundRect(mem, cardL, ty, cardR, ty + h, S(12), S(12));
                int y = ty + S(8);
                if (!s.name.empty()) {
                    SelectObject(mem, headF);
                    SetTextColor(mem, RGB(150, 160, 176));
                    std::wstring up = s.name;
                    CharUpperBuffW(up.data(), DWORD(up.size()));
                    TextOutW(mem, inL, y + S(2), up.c_str(), int(up.size()));
                    SelectObject(mem, rowF);
                    y += headH - S(8);
                }
                for (size_t i = 0; i < s.rows.size(); i++) {
                    auto& r = s.rows[i];
                    int ry = y + rowPad / 2;
                    if (i) {
                        SelectObject(mem, rowLine);
                        MoveToEx(mem, inL, y, nullptr);
                        LineTo(mem, valR, y);
                    }
                    if (!r.label.empty()) {
                        SetTextColor(mem, live ? RGB(176, 186, 200) : cDim);
                        TextOutW(mem, inL, ry, L"\x2022", 1);
                        RECT lr{inL + S(16), ry, inL + S(16) + labW, ry + flh};
                        DrawTextW(mem, r.label.c_str(), int(r.label.size()), &lr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                    }
                    value(r.value, r.label.empty() ? inL : valL, ry, valR, true);
                    y += rh[i];
                }
                ty += h + gap;
            }
            SelectObject(mem, GetStockObject(NULL_BRUSH));
            SelectObject(mem, GetStockObject(BLACK_PEN));
            DeleteObject(cardBg), DeleteObject(cardEdge), DeleteObject(rowLine);
        }
    }
    HBRUSH edge = CreateSolidBrush(RGB(44, 52, 64));
    FrameRect(mem, &rc, edge);
    DeleteObject(edge);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldFont);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(h, &ps);
    return 0;
}

// the window's place on the desktop, per game (it usually lives on a side monitor)
void PlaceSave()
{
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (!GetWindowPlacement(g_wnd, &wp)) return;
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\GrayHorizon", 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    LONG xy[2] = {wp.rcNormalPosition.left, wp.rcNormalPosition.top};
    RegSetValueExW(k, IniBase().c_str(), 0, REG_BINARY, reinterpret_cast<const BYTE*>(xy), sizeof(xy));
    RegCloseKey(k);
}
bool PlaceLoad(POINT* p)
{
    LONG xy[2];
    DWORD sz = sizeof(xy);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\GrayHorizon", IniBase().c_str(), RRF_RT_REG_BINARY, nullptr, xy, &sz) != ERROR_SUCCESS ||
        sz != sizeof(xy))
        return false;
    POINT probe{xy[0] + 40, xy[1] + 20};
    if (!MonitorFromPoint(probe, MONITOR_DEFAULTTONULL)) return false;   // that monitor is gone
    p->x = xy[0], p->y = xy[1];
    return true;
}

// names under a slider's marks (the render scale's stops, the size's percentages): each just as wide as itself, and
// the ones at the ends kept inside the slider
void TickLabels(HWND tb, int cx, int cw, int y, int lo, int hi, const std::vector<std::pair<int, const wchar_t*>>& ticks)
{
    RECT ch{}, th{};
    SendMessageW(tb, TBM_GETCHANNELRECT, 0, LPARAM(&ch));
    SendMessageW(tb, TBM_GETTHUMBRECT, 0, LPARAM(&th));
    int tw = th.right - th.left, a = ch.left + tw / 2, b = ch.right - tw / 2, bw = S(cw + 6);
    HDC dc = GetDC(g_wnd);
    HGDIOBJ old = SelectObject(dc, g_small);
    auto markAt = [&](size_t k) { return a + (b - a) * (ticks[k].first - lo) / (hi - lo); };   // a mark, in the slider's pixels
    for (size_t k = 0; k < ticks.size(); k++) {
        auto& t = ticks[k];
        int mx = markAt(k);
        SIZE ts{};   // (wider names overlapped and cut off their neighbours)
        const wchar_t* name = GhTrW(t.second);
        GetTextExtentPoint32W(dc, name, int(wcslen(name)), &ts);
        int lw2 = ts.cx + S(2), l = mx - lw2 / 2;
        // (translations, 2026-11-26) no wider than the gap to the nearer neighbouring mark: a longer name ends in "..."
        int room = 1 << 20;
        if (k > 0) room = (std::min)(room, mx - markAt(k - 1) - S(3));
        if (k + 1 < ticks.size()) room = (std::min)(room, markAt(k + 1) - mx - S(3));
        DWORD ell = 0;
        if (lw2 > room && room > S(12)) lw2 = room, l = mx - lw2 / 2, ell = SS_ENDELLIPSIS;
        DWORD al = SS_CENTER;
        if (l < 0) l = 0, al = SS_LEFT;
        if (l + lw2 > bw) l = bw - lw2, al = SS_RIGHT;
        HWND c = CreateWindowExW(0, L"STATIC", name, WS_CHILD | WS_VISIBLE | al | ell | SS_NOPREFIX, S(cx - 6) + l, S(y + 26), lw2, S(14), g_wnd,
                                 HMENU(INT_PTR(-1)), g_inst, nullptr);
        SendMessageW(c, WM_SETFONT, WPARAM(g_small), TRUE);
        Place(c, PG_PICTURE);
    }
    SelectObject(dc, old);
    ReleaseDC(g_wnd, dc);
}

template <class Note> int SupportToolsPage(int x, int y, int w, Note note);   // (ghsupport.inc)
int Build()
{
    HWND tab = Mk(WC_TABCONTROLW, L"", WS_TABSTOP | WS_CLIPSIBLINGS, kPad, 8, kFormW, 30, ID_TABS);
    SetWindowSubclass(tab, TabProc, 1, 0);
    TCITEMW it{};
    it.mask = TCIF_TEXT;
    const wchar_t* pages[] = {N_(L"Picture"), N_(L"Options"), N_(L"Menu"), N_(L"Hotkeys"), N_(L"Data Out"), N_(L"Status"), N_(L"Tools"), N_(L"Gamepad"), N_(L"Drone")};
    for (int pg : {PG_STATUS, PG_PICTURE, PG_OPTIONS, PG_MENU, PG_CONTROLS, PG_DRONE, PG_PAD, PG_DATAOUT, PG_TOOLS}) {   // (Status first, Tools last)
        if ((pg == PG_PAD || pg == PG_DRONE) && !g_mod->wheelPad) continue;
        if (pg == PG_MENU && !g_mod->menu) continue;
        if (pg == PG_PICTURE && g_mod->liveMenu) continue;   // (in the headset menu now, seen as it changes)
        if (pg == PG_DATAOUT && g_mod != &kMods[0]) continue;
        it.pszText = const_cast<wchar_t*>(GhTrW(pages[pg]));
        TabCtrl_InsertItem(tab, int(g_tabPage.size()), &it);
        g_tabPage.push_back(pg);
    }
    GhTabsFit(tab, kFormW, 30);   // (ghlook.inc: every tab as wide, an icon in each)
    // (x / inner: 14 points inside the cards, which reach the form's edges - ghlook.inc, 2026-12-10)
    // (the pages' cards 720 wide, centred under the wider tab strip - GrayHorizon 2026-12-13)
    const int x = kPad + 14 + (kFormW - kPageW) / 2, y0 = 50, lw = 168, inner = kPageW - 28, cx = x + lw, cw = inner - lw;
    GhCardsClear();
    GhBindsClear();
    int y = y0;
    auto lab = [&](const wchar_t* t, int page, int yy) { Place(Label(t, x, yy, lw), page); };
    // a note: words that go with a setting or a page, wrapped to the width given; returns the height it took
    auto note = [&](const wchar_t* t, int page, int nx, int ny, int nw, HFONT f, int id = ID_NOTE) {
        t = GhTrW(t);
        HDC dc = GetDC(g_wnd);
        HGDIOBJ of = SelectObject(dc, f);
        RECT r{0, 0, S(nw), 0};
        DrawTextW(dc, t, -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, of);
        ReleaseDC(g_wnd, dc);
        int nh = MulDiv(r.bottom, 96, g_dpi) + 2;
        if (wcsstr(t, L"**")) {   // (bold parts: ghlook.inc draws it)
            nh = GhRichHeight(t, nw, f);
            Place(Mk(GhRichClass(), t, 0, nx, ny, nw, nh, id, f), page);
            return nh;
        }
        Place(Mk(L"STATIC", t, SS_LEFT | SS_NOPREFIX, nx, ny, nw, nh, id, f), page);
        return nh;
    };
    auto picNote = [&](const wchar_t* t) { y += note(t, PG_PICTURE, x, y, inner, g_small) + 8; };
    // a Picture row: the controls placed between row() and endRow(), each kept at its place in the row (LayoutPicture)
    size_t rowFrom = 0;
    int rowY = 0, rowWhen = RW_ALWAYS;
    auto row = [&](int when) { rowFrom = g_placed.size(), rowY = y, rowWhen = when; };
    auto endRow = [&]() {
        PicRow r{{}, y - rowY, rowWhen};
        for (size_t i = rowFrom; i < g_placed.size(); i++) {
            RECT cr;
            GetWindowRect(g_placed[i].w, &cr);
            MapWindowPoints(nullptr, g_wnd, reinterpret_cast<POINT*>(&cr), 2);
            r.ctl.push_back({g_placed[i].w, cr.top - S(rowY)});
        }
        g_picRows.push_back(r);
    };
    g_picY0 = y0;

    row(RW_ALWAYS);
    lab(L"Headset profile", PG_PICTURE, y);
    Place(Combo(ID_HS, cx, y, cw, {}), PG_PICTURE);
    y += 30;
    endRow();
    row(RW_ALWAYS);
    lab(L"Profile name", PG_PICTURE, y);
    Place(Mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, cx, y, cw, 22, ID_HSNAME), PG_PICTURE);
    y += 26;
    picNote(L"Each headset keeps its own size, render scale, foveated rendering and trim.");
    endRow();
    // (The Resolution list - Automatic / Manual / the game's own setting - went for learning mode, 2026-10-23. It stays,
    // hidden and never placed on a page, as the state underneath: 0 no size of the headset's own for this per-eye mode
    // (learning mode plans one), 1 the headset's own size, 2 resolution=off in the ini.)
    ShowWindow(Combo(ID_RES, cx, y, cw, {L"Automatic", L"Manual", L"Use the game's own settings"}), SW_HIDE);
    row(RW_ALWAYS);
    lab(L"Size per eye", PG_PICTURE, y);
    {   // 35 - 150% of the headset's full size for the per-eye mode, a mark every 25%; the line under it says what that is
        HWND tb = Mk(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_BOTTOM | WS_TABSTOP, cx - 6, y - 3, cw + 6, 30, ID_SIZE);
        SendMessageW(tb, TBM_SETRANGE, FALSE, MAKELPARAM(kPctMin, kPctMax));
        for (int t = 50; t < kPctMax; t += 25) SendMessageW(tb, TBM_SETTIC, 0, t);   // (the ends have their own)
        SendMessageW(tb, TBM_SETLINESIZE, 0, 1);
        SendMessageW(tb, TBM_SETPAGESIZE, 0, 5);
        Place(tb, PG_PICTURE);
        TickLabels(tb, cx, cw, y, kPctMin, kPctMax, {{50, L"50%"}, {75, L"75%"}, {100, N_(L"Full")}, {125, L"125%"}, {150, L"150%"}});
    }
    y += 44;
    endRow();
    row(RW_ALWAYS);
    Place(Mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, cx, y, cw, 36, ID_SIZETXT), PG_PICTURE);   // two lines
    y += 44;
    endRow();
    row(RW_SIZETXT);   // learning mode: not with the game's own setting
    Place(Mk(L"BUTTON", L"Start learning mode", BS_PUSHBUTTON | WS_TABSTOP, x, y, lw - 12, 26, ID_TUNE), PG_PICTURE);
    Place(Mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, cx, y + 1, cw, 36, ID_TUNETXT), PG_PICTURE);
    y += 44;
    endRow();
    row(RW_ALWAYS);
    lab(L"Anti-aliasing", PG_PICTURE, y);
    Place(Combo(ID_AA, cx, y, cw, {L"DLSS (NVIDIA RTX cards)", L"TAA", L"None"}), PG_PICTURE);
    // FSR: in any of the games whose folder has AMD's FidelityFX files - FH4's zip brings them, FH6 ships its own, FH5 has
    // none of its own (without them the mods fall back to plain scaling). Tested with FSR 3.1.5 in all three, 2026-10-23.
    if (GetFileAttributesW((g_dir + L"amd_fidelityfx_loader_dx12.dll").c_str()) != INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW((g_dir + L"amd_fidelityfx_upscaler_dx12.dll").c_str()) != INVALID_FILE_ATTRIBUTES) {
        SendDlgItemMessageW(g_wnd, ID_AA, CB_ADDSTRING, 0, LPARAM(Tr(L"FSR (AMD, any DirectX 12 card)")));
        g_hasFsr = true;
    }
    y += 26;
    picNote(L"DLSS and FSR render smaller and rebuild the full size: the fastest sharp picture. TAA smooths edges at the full size.");
    endRow();
    row(RW_UPSCALER);
    lab(L"Render scale", PG_PICTURE, y);
    Place(Mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, x, y + 20, lw - 8, 18, ID_SCALETXT, g_small), PG_PICTURE);
    {   // 33 - 100%, a mark at each of DLSS's stops and its name under it (the ends' names kept inside the slider)
        HWND tb = Mk(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_BOTTOM | WS_TABSTOP, cx - 6, y - 3, cw + 6, 30, ID_SCALE);
        SendMessageW(tb, TBM_SETRANGE, FALSE, MAKELPARAM(kScaleLo, kScaleHi));
        for (const ScaleStop& t : kStops)
            if (t.pct > kScaleLo && t.pct < kScaleHi) SendMessageW(tb, TBM_SETTIC, 0, t.pct);
        SendMessageW(tb, TBM_SETLINESIZE, 0, 1);
        SendMessageW(tb, TBM_SETPAGESIZE, 0, 1);   // a click beside the thumb: the next stop (WM_HSCROLL)
        Place(tb, PG_PICTURE);
        std::vector<std::pair<int, const wchar_t*>> names;
        for (const ScaleStop& t : kStops) names.push_back({t.pct, t.tick});
        TickLabels(tb, cx, cw, y, kScaleLo, kScaleHi, names);
    }
    y += 44;
    picNote(L"How much of each eye's size the game renders before DLSS or FSR rebuilds it: lower is faster, higher is sharper. "
            L"100% is DLAA (anti-aliasing only).");
    endRow();
    row(RW_ALWAYS);
    lab(L"Foveated rendering", PG_PICTURE, y);
    Place(Combo(ID_FOV, cx, y, cw, {L"Off", L"Quality", L"Balanced", L"Performance"}), PG_PICTURE);
    y += 26;
    picNote(L"Coarser shading toward the edges of the view.");
    endRow();
    row(RW_ALWAYS);   // half rate + frame generation (2026-11-20: two boxes again, frame generation needs half rate)
    lab(L"Frame rate", PG_PICTURE, y);
    for (int i = 0, n = 0; i < kCheckN; i++)
        if (kChecks[i].picture) {
            Place(Mk(L"BUTTON", kChecks[i].label, BS_AUTOCHECKBOX | WS_TABSTOP, cx + n * (cw / 2), y + 1, cw / 2 - 4, 20,
                     ID_CHECK0 + i), PG_PICTURE);
            n++;
        }
    y += 26;
    picNote(L"Half rate: renders at half the headset's refresh rate. Frame generation: DLSS or FSR highly recommended. The mod "
            L"generates its own frames between the game's for smoother performance. Please note that windshield and window "
            L"effects may be stretched and tags may flicker. Disable damage under difficulty settings for best results.");
    endRow();
    if (g_mod->trim) {
        row(RW_CANTED);
        y += note(L"Big performance gain:", PG_PICTURE, x, y, inner, g_bold, ID_TRIMLEAD) + 4;
        lab(L"Trim top / bottom (%)", PG_PICTURE, y);
        Place(Mk(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, cx, y, 70, 22, ID_TRIMT), PG_PICTURE);
        Place(Mk(L"STATIC", L"/", SS_CENTER, cx + 72, y + 3, 14, 18, -1), PG_PICTURE);
        Place(Mk(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, cx + 88, y, 70, 22, ID_TRIMB), PG_PICTURE);
        y += 26;
        lab(L"Trim inner / outer (%)", PG_PICTURE, y);   // side trim (2026-11-17): inner = the nose side of each eye
        Place(Mk(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, cx, y, 70, 22, ID_TRIMI), PG_PICTURE);
        Place(Mk(L"STATIC", L"/", SS_CENTER, cx + 72, y + 3, 14, 18, -1), PG_PICTURE);
        Place(Mk(L"EDIT", L"", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, cx + 88, y, 70, 22, ID_TRIMO), PG_PICTURE);
        y += 26;
        picNote(L"Some headsets do not show the whole picture the game draws. Increase until a black bar just appears at "
                L"the top or bottom of your view, then back off slightly. Inner / outer do the same at the sides of each eye: "
                L"inner is the side next to the nose, outer the side toward the ear. If using learning mode, restart it after "
                L"final adjustments.");
        endRow();
    }
    int picBottom = y;

    y = y0;
    if (g_mod->liveMenu)
        y += note(L"Looking for graphics, resolution, or frame rate settings? Open the in-headset menu while playing to adjust them "
                  L"live (saved per headset).",
                  PG_OPTIONS, x - 12, y, inner + 24, g_small) + 10;
    // (2026-12-10, GrayHorizon's mockup: the page as cards - ghlook.inc. The mod's boxes in two columns, so it stays as tall.)
    y = GhCardBegin(PG_OPTIONS, x - 14, y, inner + 28, 0xE7F4, N_(L"VR runtime and language"), nullptr);
    {   // FH3 can only use SteamVR (the Store app sandbox): the mod picks it whatever the Windows default is
        bool have = !GhFindRuntime(L"SteamVR", GhListRuntimes()).json.empty();
        lab(L"VR runtime", PG_OPTIONS, y);
        Place(Mk(L"STATIC", have ? L"SteamVR (always, for Forza Horizon 3)" : L"SteamVR - NOT INSTALLED: install SteamVR from Steam",
                 SS_LEFT, cx, y + 3, cw, 18, -1), PG_OPTIONS);
        y += 26;
        y += note(L"Forza Horizon 3 runs in the Microsoft Store app sandbox, where only SteamVR works. GrayHorizon uses SteamVR for "
                  L"this game even when another runtime is the Windows default.", PG_OPTIONS, x, y, inner, g_small) + 8;
    }
    // (canted per-eye is the only mode since 1.3.0, 2026-11-07: the choice is gone; a hidden box keeps Sel(ID_EYE) = 0 for
    // the code that sizes and saves by mode, and saving writes per_eye=1 + this game's canted value)
    ShowWindow(Combo(ID_EYE, cx, y, cw, {L"Canted"}), SW_HIDE);
    // the language (ghlang.h, 2026-11-26): [settings] language=, no line = Windows' display language. Shown after a restart
    // of this window (Save offers it); the mod takes it at the next game start.
    lab(L"Language", PG_OPTIONS, y);
    {
        HWND c = Place(Combo(ID_LANG, cx, y, cw, {L"Automatic (Windows language)"}), PG_OPTIONS);
        for (int i = 0; i < kGhLangN; i++) SendMessageW(c, CB_ADDSTRING, 0, LPARAM(kGhLangs[i].name));
    }
    y += 22;
    y = GhCardEnd(y);
    y = GhCardBegin(PG_OPTIONS, x - 14, y, inner + 28, 0xE713, L"GrayHorizon", nullptr);
    {
        int half = (inner - 12) / 2, col = 0, rs = -1;
        for (int i = 0; i < kCheckN; i++) {
            if ((kChecks[i].picture || kChecks[i].pad || !wcscmp(kChecks[i].key, L"dataout_start"))) continue;
            if (!wcscmp(kChecks[i].key, L"reshade")) { rs = i; continue; }   // (its own row, last)
            if (!wcscmp(kChecks[i].key, L"safe_mode")) continue;   // (on the Tools page's Help card - GrayHorizon 2026-12-13)
            Place(Mk(L"BUTTON", kChecks[i].label, BS_AUTOCHECKBOX | WS_TABSTOP, x + col * (half + 12), y, half, 20, ID_CHECK0 + i), PG_OPTIONS);
            if ((col ^= 1) == 0) y += 26;
        }
        if (col) y += 26;
        if (rs >= 0) {   // the box, and Set up ReShade at the end of its row (2026-11-28)
            int bw = BtnW(L"Set up ReShade...", 150);
            Place(Mk(L"BUTTON", kChecks[rs].label, BS_AUTOCHECKBOX | WS_TABSTOP, x, y + 5, inner - bw - 8, 20, ID_CHECK0 + rs), PG_OPTIONS);
            Place(Mk(L"BUTTON", L"Set up ReShade...", BS_PUSHBUTTON | WS_TABSTOP, x + inner - bw, y, bw, 30, ID_RSSETUP), PG_OPTIONS);
            y += 30;
        } else {
            y -= 6;
        }
    }
    y = GhCardEnd(y);
    // start fresh (ghreset.inc): the parts to put back as a new install has them; the learned picture size stays unless ticked
    y = GhCardBegin(PG_OPTIONS, x - 14, y, inner + 28, 0xE777, N_(L"Reset to defaults"),
                    N_(L"Restores selected items to default (a backup is saved automatically). **Please close the game before "
                       L"resetting.**"));
    {
        const wchar_t* rst[4] = {N_(L"Settings and hotkeys"), N_(L"Seat positions"), N_(L"HUD layouts"), N_(L"Learned picture size (learning mode starts over)")};
        int half = (inner - 12) / 2;
        for (int i = 0; i < 4; i++) {
            Place(Mk(L"BUTTON", rst[i], BS_AUTOCHECKBOX | WS_TABSTOP, x + (i % 2) * (half + 12), y, half, 20, ID_RST_SET + i), PG_OPTIONS);
            if (i % 2) y += 26;   // (two side by side; all unticked at first - GrayHorizon, 2026-12-10)
        }
        int rbw = BtnW(L"Reset to defaults...", 180);
        Place(Mk(L"BUTTON", L"Reset to defaults...", BS_PUSHBUTTON | WS_TABSTOP, x, y + 4, rbw, 30, ID_RESET), PG_OPTIONS);
        // (2026-12-13, GrayHorizon: the backups the reset and the headset's update page make, put back)
        Place(Mk(L"BUTTON", L"Restore a backup...", BS_PUSHBUTTON | WS_TABSTOP, x + rbw + 8, y + 4, BtnW(L"Restore a backup...", 170), 30, ID_RESTORE), PG_OPTIONS);
        y += 34;
    }
    int optBottom = GhCardEnd(y);

    // how to fill in a box, on the Menu and Hotkeys pages (in place of the hint line, 2026-10-24)
    int toolsBottom = SupportToolsPage(x, y0, inner, note) + 4;   // the Tools page (ghsupport.inc)
    int listCap = optBottom > toolsBottom ? optBottom : toolsBottom;   // the hotkey lists scroll past the other pages' height
    if (listCap < 560) listCap = 560;
    // a list of boxes from y on a card that started at cardIdx: as tall as it needs, up to listCap; returns the page's bottom
    g_lists.clear();
    auto listEnd = [&](HWND list, int y, size_t cardIdx) {
        g_lists.push_back({list, y, cardIdx});
        int h = GhBindListNatural(list);
        int room = listCap - 10 - 12 - y;
        if (h > room) h = room > 120 ? room : 120;
        GhBindListSize(list, h);
        return GhCardSetBottom(cardIdx, y + h);
    };
    int menuBottom = 0;
    if (g_mod->menu) {   // one per line, each box the width of the page
        int my = y0, ml = 135;
        my = GhCardBegin(PG_MENU, x - 14, my, inner + 28, 0xE8FD, N_(L"Menu in the headset"), nullptr);   // (a card, 2026-12-10)
        my += note(L"Click + Add (or an existing binding), then press any keyboard key (with Ctrl, Shift, or Alt) or button on your "
                   L"wheel or gamepad. Click **X** to cancel or remove a binding.\n\n**Note:** Open / close works anytime. All other "
                   L"controls only activate while the VR menu is open\u2014otherwise, they pass straight through to the game.",
                   PG_MENU, x, my, inner, g_font) + 14;   // (GrayHorizon's words, 2026-12-10)
        size_t card = GhCardCount() - 1;
        std::vector<BindRowDef> defs;
        struct MenuRow { const wchar_t* key; const wchar_t* caption; };
        const MenuRow rows[] = {{L"menu", N_(L"Open / close")}, {L"menu_up", N_(L"Up")},        {L"menu_down", N_(L"Down")}, {L"menu_left", N_(L"Left")},
                                {L"menu_right", N_(L"Right")},  {L"menu_enter", N_(L"Enter")}, {L"menu_back", N_(L"Back")}};
        for (auto& r : rows)
            for (int i = 0; i < kHotN; i++)
                if (!lstrcmpW(kHot[i].key, r.key)) defs.push_back({i, r.caption});
        menuBottom = listEnd(GhBindList(defs, x - 4, my, inner + 8, 400, ml, PG_MENU), my, card);   // (a box per action, ghbind.inc)
    }
    int rx = x, ry = y0, rl = 225;   // the hotkeys that are not in the headset menu
    ry = GhCardBegin(PG_CONTROLS, x - 14, ry, inner + 28, 0xE765, N_(L"Hotkeys, while the game has focus"), nullptr);   // (a card)
    ry += note(L"Click + Add (or an existing binding), then press any keyboard key (with Ctrl, Shift, or Alt) or button on your "
               L"wheel or gamepad. Click **X** to cancel or remove a binding.\n\nInputs used here are blocked from reaching the game "
               L"to prevent accidental in-game actions.", PG_CONTROLS, x, ry, inner, g_font) + 14;   // (GrayHorizon's words, 2026-12-11)
    size_t ctlCard = GhCardCount() - 1;
    std::vector<BindRowDef> ctlDefs;
    auto shown = [](int i) {
        if (!wcsncmp(kHot[i].key, L"menu", 4) && !g_mod->menu) return false;
        if (kHot[i].inMenu && g_mod->menu) return false;   // the menu has it
        if (kHot[i].pad) return false;   // the Drone / Gamepad tabs have it
        return true;
    };
    for (int i = 0; i < kHotN; i++) {
        if (!shown(i) || !wcsncmp(kHot[i].key, L"menu", 4)) continue;   // the menu's: above
        // (2026-12-10, GrayHorizon's mockups: a box per action with its pills, as many as it has - the seat pairs were two boxes
        // on one row)
        ctlDefs.push_back({i, kHot[i].label});
    }
    int ctlBottom = listEnd(GhBindList(ctlDefs, rx - 4, ry, inner + 8, 400, rl, PG_CONTROLS), ry, ctlCard);
    int padBottom = 0, droneBottom = 0;
    if (g_mod->wheelPad) {   // the Drone and Gamepad pages (FH6, 2026-12-10, ghwheelpad.inc in the mod; GrayHorizon's layout with the wheel pad session)
        auto rowsOf = [](const wchar_t* prefix) {
            std::vector<BindRowDef> d;
            for (int i = 0; i < kHotN; i++)
                if (kHot[i].pad && !wcsncmp(kHot[i].key, prefix, wcslen(prefix))) d.push_back({i, kHot[i].label});
            return d;
        };
        // Drone: the wheel in the drone, photo mode and Forzavista (2026-12-10, GrayHorizon: the switch at the top, his words under it,
        // the rows greyed out while it is off - DroneEnable)
        int py = GhCardBegin(PG_DRONE, x - 14, y0, inner + 28, wchar_t(1), N_(L"Use wheel to control drone, Forzavista, and photo mode"),
                             nullptr);
        for (int i = 0; i < kCheckN; i++)
            if (kChecks[i].pad)   // the switch, at the right end of the title's line
                Place(Mk(L"BUTTON", L"", BS_AUTOCHECKBOX | WS_TABSTOP, x + inner - 44, y0 + 13, 44, 20, ID_CHECK0 + i), PG_DRONE);
        py += note(L"Use your steering wheel to control movement. Accel/Brake move forward/reverse and steering controls rotation. Map "
                   L"additional controls below. Any button mapped in this tab will override any other setting while these modes "
                   L"are active.", PG_DRONE, x, py, inner, g_font) + 12;
        size_t droneCard = GhCardCount() - 1;
        HWND dl = GhBindList(rowsOf(L"mode_"), x - 4, py, inner + 8, 400, 225, PG_DRONE);
        GhBindPadOnly(dl);
        droneBottom = listEnd(dl, py, droneCard);
        // Gamepad: wheel / controller buttons that are always pad buttons
        py = GhCardBegin(PG_PAD, x - 14, y0, inner + 28, 0xE7FC, N_(L"Gamepad emulation"), nullptr);
        py += note(L"Buttons can be mapped to an emulated Xbox 360 controller, replacing their normal input with the chosen Xbox 360 "
                   L"button. While in drone or menu mode, mappings from the Drone or Menu tabs override these bindings.", PG_PAD, x, py,
                   inner, g_font) + 12;   // (GrayHorizon's words, 2026-12-10)
        size_t padCard = GhCardCount() - 1;
        HWND pl = GhBindList(rowsOf(L"pad_"), x - 4, py, inner + 8, 400, 165, PG_PAD);   // (short names: pills further left)
        GhBindPadOnly(pl);
        padBottom = listEnd(pl, py, padCard);
    }

    int doBottom = 0;
    if (g_mod == &kMods[0]) {   // Data Out (FH3): FH3 Data Out started with the game, and its own settings (FH3DataOut.ini)
        int dy = y0, dl = 150, dx = x + dl, dw = inner - dl;
        dy = GhCardBegin(PG_DATAOUT, x - 14, dy, inner + 28, 0xEC05, N_(L"FH3 Data Out: telemetry for motion rigs, bass shakers and dashboards"),
                         nullptr);   // (a card, 2026-12-10)
        dy += note(L"Forza Horizon 3 never got the Data Out option of the later games. FH3 Data Out (included) sends the same packet "
                   L"from outside the game, for SimHub, FlyPT Mover, DR Sim Manager and the like. Ticked, it starts minimized with FH3 "
                   L"when FH3 is started from here, and closes with it.", PG_DATAOUT, x, dy, inner, g_font) + 10;
        for (int i = 0; i < kCheckN; i++)
            if (!wcscmp(kChecks[i].key, L"dataout_start"))
                Place(Mk(L"BUTTON", kChecks[i].label, BS_AUTOCHECKBOX | WS_TABSTOP, x, dy, inner, 20, ID_CHECK0 + i), PG_DATAOUT);
        dy += 32;
        Place(Label(L"Program", x, dy + 3, dl), PG_DATAOUT);
        Place(Mk(L"STATIC", L"", SS_LEFT | SS_PATHELLIPSIS | SS_NOPREFIX, dx, dy + 3, dw, 18, ID_DO_PATH), PG_DATAOUT);
        dy += 34;
        for (int i = 0; i < 3; i++) {
            Place(Label(i ? L"" : L"Send to", x, dy + 3, dl), PG_DATAOUT);
            Place(Mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, dx, dy, 220, 22, ID_DO_DEST0 + i), PG_DATAOUT);
            dy += 28;
        }
        dy += note(L"Address:port, up to three. 127.0.0.1 is this PC: SimHub listens on 127.0.0.1:8888 unless set otherwise; use the "
                   L"port each program is set to for Forza Horizon. Leave a box empty for none.", PG_DATAOUT, x, dy, inner, g_small) + 10;
        Place(Label(L"Packets per second", x, dy + 3, dl), PG_DATAOUT);
        Place(Mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, dx, dy, 70, 22, ID_DO_RATE), PG_DATAOUT);
        Place(Mk(L"STATIC", L"(60 is the games' own rate)", SS_LEFT, dx + 80, dy + 3, dw - 80, 18, -1), PG_DATAOUT);
        dy += 34;
        Place(Mk(L"BUTTON", L"Feed OpenXR-MotionCompensation in VR (motion compensation inside FH3's sandbox)", BS_AUTOCHECKBOX | WS_TABSTOP,
                 x, dy, inner, 20, ID_DO_OXRMC), PG_DATAOUT);
        dy += 26;
        Place(Mk(L"BUTTON", L"Live readout in its window", BS_AUTOCHECKBOX | WS_TABSTOP, x, dy, inner, 20, ID_DO_SCREEN), PG_DATAOUT);
        dy += 26;
        Place(Mk(L"BUTTON", L"Precise packet timing (a 1 ms system timer)", BS_AUTOCHECKBOX | WS_TABSTOP, x, dy, inner, 20, ID_DO_PRECISE), PG_DATAOUT);
        dy += 32;
        dy += note(L"These are kept in FH3DataOut.ini beside FH3DataOut.exe: running FH3 Data Out on its own, you can edit that file "
                   L"instead. Changes apply the next time FH3 Data Out starts.", PG_DATAOUT, x, dy, inner, g_small);
        doBottom = GhCardEnd(dy);
    }

    // The Status page: the live panel, as tall as the tallest page - at least kLiveMinLines of status text. Under the
    // pages, the status line and one row of buttons (2026-12-05: the live panel sat beside the form with the status line
    // and two rows of buttons under it; before 2026-11-28 those were under the form).
    int bottom = g_mod->liveMenu ? 0 : picBottom;   // (live menu: the Picture page is built, never shown)
    if (optBottom > bottom) bottom = optBottom;
    if (ctlBottom > bottom) bottom = ctlBottom;
    if (menuBottom > bottom) bottom = menuBottom;
    if (doBottom > bottom) bottom = doBottom;
    if (padBottom > bottom) bottom = padBottom;
    if (droneBottom > bottom) bottom = droneBottom;
    if (toolsBottom > bottom) bottom = toolsBottom;
    const int liveTop = 46, statusH = 36;
    {
        HDC dc = GetDC(g_wnd);
        HGDIOBJ of = SelectObject(dc, g_mono);
        TEXTMETRICW tm{};
        GetTextMetricsW(dc, &tm);
        SelectObject(dc, of);
        ReleaseDC(g_wnd, dc);
        int lineH = tm.tmHeight ? MulDiv(tm.tmHeight, 96, g_dpi) + 1 : 16;
        int liveMinH = kKpiH + 4 + kGraphH + 6 + 36 + 580 + 4 + 4;   // (2026-12-11: the cards - about 17 rows in four - and the verdict line; was kLiveMinLines of text)
        (void)lineH;
        if (liveTop + liveMinH > bottom) bottom = liveTop + liveMinH;
    }
    // the lists reach down to the window's foot - after the Status page has set it (2026-12-11: set before it, the lists
    // stopped half way down the taller window)
    g_listsBottom = bottom;
    FitLists();
    g_liveWnd = Place(CreateWindowExW(0, L"fhvr_live", L"", WS_CHILD | WS_CLIPSIBLINGS, S(kPad + (kFormW - kPageW) / 2), S(liveTop), S(kPageW), S(bottom - liveTop),
                                      g_wnd, nullptr, g_inst, nullptr), PG_STATUS);
    // (a Copy Diagnostics button sat on the panel 2026-12-11 - gone the same day: Tools copies the status)
    {   // the performance summary, at the panel's top right beside the pairs/s and GPU figures (GrayHorizon 2026-12-17: where the
        // diagnostics button was; the Tools page keeps its own)
        const wchar_t* bt = N_(L"Open the performance summary");
        int bw = BtnW(bt, 150) + 30, px = kPad + (kFormW - kPageW) / 2;
        HWND sb = Place(Mk(L"BUTTON", bt, BS_PUSHBUTTON | WS_TABSTOP | WS_CLIPSIBLINGS, px + kPageW - 10 - bw, liveTop + (kKpiH - 30) / 2, bw, 30,
                           ID_OPENSTATS), PG_STATUS);
        SetWindowPos(sb, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        g_liveBtnRes = S(bw + 16);
    }
    // (a hint line sat here, explaining the control with the focus: it never followed the mouse, so players hovered and saw
    // nothing. The few settings that need a word have it beside them now - GrayHorizon, 2026-10-24)
    int statusY = bottom + 6;
    Mk(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, kPad, statusY, kFormW, statusH, ID_STATUS);   // two lines: it wraps
    int footY = statusY + statusH + 8;
    // (2026-12-10, GrayHorizon: no Save button - settings save themselves.) FH3 launcher folder / FH3's own folder: a row with
    // Start and Update. Not in the copy the mod starts inside FH3's sandbox - the game is running then, and the launcher
    // can't work from in there: there Update sits in the footer bar, as in FH4 / FH5 / FH6.
    // (later the same day, GrayHorizon: Start as in FH4 / FH5 / FH6 - the footer's green Launch button while the game isn't running;
    // Update at the bar's right end)
    ShowPage(PG_STATUS);
    int footH = GhFooterCreate(footY, kPad + kFormW + kPad, true);   // the footer bar (ghlook.inc)
    if (StartsHere()) GhFooterLaunch(ID_START, Tr(L"Launch Forza Horizon 3"));
    return footY + footH;
}

// The Picture page's rows for the choices made: the slider only for a size chosen with it, the size line unless the game's
// own setting is used, the render scale only with DLSS or FSR. Hidden rows take no room: the rows below close up. The trim
// stays in sight but greyed out outside canted mode, so it is plain that it belongs to that mode (the mods ignore it there).
void LayoutPicture()
{
    if (g_picRows.empty()) return;
    int res = Sel(ID_RES), aa = Sel(ID_AA), y = g_picY0;
    bool canted = Sel(ID_EYE) == 0;
    for (auto& r : g_picRows) {
        bool on = r.when == RW_ALWAYS || r.when == RW_CANTED || (r.when == RW_CHOSEN && res == 1) || (r.when == RW_SIZETXT && res != 2) ||
                  (r.when == RW_UPSCALER && (aa == 0 || aa == 3));
        for (auto& c : r.ctl) {
            RECT cr;
            GetWindowRect(c.first, &cr);
            MapWindowPoints(nullptr, g_wnd, reinterpret_cast<POINT*>(&cr), 2);
            SetWindowPos(c.first, nullptr, cr.left, S(y) + c.second, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
            ShowWindow(c.first, on && g_page == PG_PICTURE ? SW_SHOW : SW_HIDE);
            if (r.when == RW_CANTED) EnableWindow(c.first, canted);
        }
        if (on) y += r.h;
    }
    // (Windows copies a moved control's old pixels and leaves the place it left as it was: rows that moved or went away
    // stayed on screen as smeared copies until something else repainted them. Seen on GrayHorizon's screen, 2026-10-22.)
    if (g_page == PG_PICTURE) RedrawWindow(g_wnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

// The mod rewrites [suggest] every 30 s of driving: Automatic's size line follows it while the window is open.
bool Dirty();
// the headset the game last saw and its sizes ([full_sizes]), as Load found them: PollSuggest reloads when they change
std::wstring g_setupSeen;
std::wstring SetupKey()
{
    std::wstring hs = Get(L"settings", L"headset", L"");
    return hs + L"|" + Get(L"full_sizes", hs.c_str(), L"");
}
void PollSuggest()
{
    {   // the game set itself up for a headset (a setup start writes its sizes in VR), or another headset is connected:
        // the window shows it without being reopened - unless something is changed and not saved yet
        std::wstring setup = SetupKey();
        if (setup != g_setupSeen) {
            g_setupSeen = setup;
            if (!Dirty()) {
                Load();
                return;
            }
        }
    }
    const wchar_t* sug = SuggestSec();
    std::wstring now = Get(sug, L"size", L"") + L"|" + Get(sug, L"from", L"") + L"|" + Get(sug, L"headset", L"") +
                       L"|" + Get(sug, L"mode", L"") + L"|" + Get(L"tune", L"half", L"") + L"|" + Get(L"tune", L"step", L"") +
                       L"|" + Get(L"tune", L"max", L"") + L"|" + Get(L"tune", L"done", L"");
    if (now == g_sugSeen) return;
    bool finished = !g_sugSeen.empty() && TuneMine() && Get(L"tune", L"done", L"") == L"1" &&
                    g_sugSeen.size() >= 2 && g_sugSeen.substr(g_sugSeen.size() - 2) != L"|1";
    g_sugSeen = now;
    if (finished && !Dirty()) {   // the mod wrote the tuned size and scale as this headset's own: show them (Manual)
        Load();
        Status(L"Learning mode is done: the size and render scale it found are your settings now.");
        return;
    }
    ShowSize(false);
}

// the button: start (it explains first) or stop
void TuneClick()
{
    bool active = TuneActive(), due = !active && Sel(ID_RES) == 0 && !g_headset.empty() && g_fullW > 0;
    if (active || due) {
        // Stopped (or kept from starting), the headset needs a size of its own - with none, learning mode would start
        // (again) by itself at the next game start
        if (MessageBoxW(g_wnd, Tr(active ? L"Stop learning mode? The size it is on now will be under manual control: change it with "
                                           L"the slider."
                                         : L"Learning mode starts at the next game start. Skip it? The size shown will be under manual "
                                           L"control: change it with the slider."),
                        L"GrayHorizon Settings", MB_YESNO | MB_ICONQUESTION) != IDYES) return;
        int w = 0, h = 0;
        bool have = AutoSize(&w, &h);   // the drive's planned size and scale (before [tune] goes), or where it would start
        float sc = g_autoScale;
        if (active) {   // (when it was only due, [tune] keeps the last learning mode's results)
            WritePrivateProfileStringW(L"tune", nullptr, nullptr, g_ini.c_str());
            WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());
        }
        if (have && w > 0) {
            SetSel(ID_RES, 1);
            g_keepW = w, g_keepH = h;
            SetPct(PctOf(w, h));
            g_keepPct = Pct(), g_keepEye = Sel(ID_EYE), g_keepHalf = HalfOn() ? 1 : 0;
            if (sc > 0.f) g_scaleManual = int(sc * 100.f + 0.5f);
        }
        ShowSize(false);
        Save(true);
        Status(active ? L"Learning mode stopped: the size is now under manual control."
                      : L"Learning mode skipped: the size is now under manual control.");
        return;
    }
    if (MessageBoxW(g_wnd,
                    Tr(L"Automatic learning mode is an experimental feature. It makes an attempt to dial in your graphics settings for the best quality and "
                    L"performance. It is not perfect but will give you a good starting point. After it's done you can fine tune "
                    L"the settings.\n\n"
                    L"Half rate learns its own size and render scale, kept separate from full rate. Once full rate has been "
                    L"learned, half rate starts from it and often needs only 2 drives.\n\n"
                    L"A couple of important things:\n\n"
                    L"\x2022  Automatic learning does NOT change anti-aliasing. Ideally, use DLSS for Nvidia, and FSR for all other "
                    L"graphics cards. If you have a powerful GPU/CPU, you can try using TAA. Automatic learning will work with any "
                    L"setting.\n"
                    L"\x2022  This does not change any graphics quality settings in the game itself. If you are unhappy with the "
                    L"results, bump down some of the graphics quality settings and try automatic learning again.\n\n"
                    L"To use, drive 3 times for a minimum of 3 minutes each time. Ideally, drive in an area that puts more demands on "
                    L"the game, such as in a downtown area where many buildings and cars are present. You will be prompted when you "
                    L"can restart for the next drive. Each time your resolution and render scale (if using DLSS/FSR) will be changed "
                    L"for the next benchmark. On some occasions, a 4th, or even 5th drive may be needed to verify the results.\n\n"
                    L"Don't change the game's graphics quality settings until automatic learning is finished. When it is complete, "
                    L"your best size per eye, and render scale (if using DLSS/FSR) will be set for you. Afterwards, you can make "
                    L"manual adjustments to those if you would like.\n\nStart now?"),
                    L"GrayHorizon Settings", MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
        return;
    SetSel(ID_RES, 0);   // no size of the headset's own: learning mode plans each drive's size and scale
    ShowSize(true);
    if (!Save(false)) return;
    WritePrivateProfileStringW(L"tune", nullptr, nullptr, g_ini.c_str());
    WritePrivateProfileStringW(L"tune", L"step", L"1", g_ini.c_str());
    WritePrivateProfileStringW(L"tune", L"max", L"3", g_ini.c_str());
    WritePrivateProfileStringW(L"tune", L"headset", g_headset.c_str(), g_ini.c_str());
    WritePrivateProfileStringW(L"tune", L"mode", std::to_wstring(Sel(ID_EYE)).c_str(), g_ini.c_str());
    WritePrivateProfileStringW(L"tune", L"half", HalfOn() ? L"1" : L"0", g_ini.c_str());
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());
    ShowSize(false);
    Status(L"");   // (2026-11-22: the learning-mode banner beside the button says it; the same text here was doubled)
}

bool Dirty()
{
    if (DoDirty()) return true;
    std::vector<KV> now = Collect();
    if (now.size() != g_base.size()) return true;
    for (size_t i = 0; i < now.size(); i++)
        if (now[i].val != g_base[i].val || now[i].key != g_base[i].key || now[i].sec != g_base[i].sec) return true;
    return false;
}
// Settings save themselves (GrayHorizon, 2026-12-10: the Save button went). A change is saved a moment after it is made -
// a click or a choice at once, typing when it stops or the box is left (timer 6) - and anything left when the window
// closes. A value that can't be saved (a hotkey not understood) is said on the line at the bottom, with no box.
void AutoSaveNow()
{
    KillTimer(g_wnd, 6);
    if (g_rebuilding || !Dirty()) return;
    g_autoSaving = true;
    Save(false);
    g_autoSaving = false;
}
void AutoSaveSoon(int ms)
{
    if (!g_rebuilding && Dirty()) SetTimer(g_wnd, 6, ms, nullptr);
}

// The Start button (FH3 launcher folder): changes are saved first, so the game starts with what the window shows.
// The launcher puts up its own message if something stops it.
ULONGLONG g_startedMs;
void LauncherMissingBox()
{
    if (MessageBoxW(g_wnd, Tf(L"%s is missing from this folder, so Forza Horizon 3 can't start with the mod. Starting the game from "
                              L"the Windows Start menu runs it without the mod.\n\n"
                              L"Windows Security or another antivirus most likely removed it. That is a false alarm: the file is part "
                              L"of GrayHorizon.\n\n"
                              L"To get it back, open Windows Security > Virus & threat protection > Protection history, pick the entry "
                              L"for %s and choose Allow or Restore. Or allow it there and unzip GrayHorizon-FH3.zip into this folder "
                              L"again.\n\nOpen Windows Security now?", kFh3Launcher, kFh3Launcher).c_str(),
                    L"GrayHorizon Settings", MB_ICONWARNING | MB_YESNO) == IDYES)
        ShellExecuteW(g_wnd, L"open", L"windowsdefender://threat/", nullptr, nullptr, SW_SHOWNORMAL);
}
void StartGame()
{
    if (g_launcherMissing && GetFileAttributesW((g_dir + kFh3Launcher).c_str()) != INVALID_FILE_ATTRIBUTES)
        g_launcherMissing = false, g_launcher = true;   // put back while this window was open
    if (g_launcherMissing) {
        LauncherMissingBox();
        return;
    }
    if (Dirty() && !Save(false)) return;
    if (g_svrBusy) return;   // (the SteamVR folder fix is running)
    if (GameRunning()) {
        Status(L"Forza Horizon 3 is running already.");
        return;
    }
    BeforeFh3Start();
    if (g_launcher && !g_fh3Here) {   // Microsoft Store install: the launcher loads the mod into FH3
        std::wstring exe = g_dir + kFh3Launcher;
        STARTUPINFOW si{sizeof(si)};
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exe + L"\" --launch";
        if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, g_dir.c_str(), &si, &pi)) {
            Status(Tf(L"Couldn't start %s (Windows error %lu).", kFh3Launcher, GetLastError()).c_str());
            return;
        }
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else if (!ActivateFh3()) {   // the mod in FH3's own folder: Windows starts the game
        Status(L"Windows couldn't start Forza Horizon 3 - gh3start.log beside gh3vr.log has the details.");
        return;
    }
    g_startedMs = GetTickCount64();
    GhFooterLaunched();   // (greyed out 30 s; the footer hides it once the game runs)
    Status(L"Starting Forza Horizon 3 with GrayHorizon ...");
}
// every 2 s: the button only while the game isn't running (and not in the first 30 s after a start, while it comes up)
extern bool g_footLaunchHold;   // (ghlook.inc: the footer's Launch button held greyed out)
void StartPoll()
{
    g_footLaunchHold = g_svrBusy;   // (the button is the footer's now: it shows while the game isn't running, ghlook.inc)
}

// another headset chosen: its size, scale, foveated level and trim are shown
void PickHeadset()
{
    int i = Sel(ID_HS);
    if (i < 0 || i >= int(g_hsIds.size()) || g_hsIds[i] == g_headset) return;
    if (Dirty()) {
        int r = MessageBoxW(g_wnd, Tr(L"Save the changes first?"), L"GrayHorizon Settings", MB_YESNOCANCEL | MB_ICONQUESTION);
        if (r == IDCANCEL || (r == IDYES && !Save(false))) {
            for (size_t k = 0; k < g_hsIds.size(); k++)
                if (g_hsIds[k] == g_headset) SetSel(ID_HS, int(k));
            return;
        }
    }
    g_headset = g_hsIds[i];
    Load();
    Status(Tf(L"Showing the settings for %s.", g_headset.c_str()).c_str());
}

// ---- updates (ghupdate.cpp). When this window opens, GitHub's update list is read in the background
// ([settings] update_check=0: never; update_url: another address, for testing). The Update button appears when the
// list - signed by GrayHorizon - has a newer version for this game than the xinput1_3.dll in this folder. It
// installs while the game is closed; the ini and the panels file are never part of an update.
const UINT WM_GH_CHECKED = WM_APP + 21, WM_GH_SAY = WM_APP + 22, WM_GH_DONE = WM_APP + 23;
struct CheckResult { bool ok; gh::UpdInfo u; std::wstring err; };
struct InstallResult { bool ok, selfReplaced, denied; std::wstring err; };
gh::UpdInfo g_upd;             // this game's part of the list, once it had a newer version
std::wstring g_installed;      // the mod's version in this folder ("0": a build without one)
// (g_self: declared at the top)
HANDLE g_instanceMutex;
#include "../../FHVRSettings/ghreset.inc"   // Reset to defaults (Options page)
bool g_updBusy;

std::string Section() { return std::string("fh") + char(g_mod->ini[2]); }   // gh6vr.ini -> fh6
std::wstring UpdateUrl()
{
    std::wstring u = Get(L"settings", L"update_url", L"");
    return u.empty() ? std::wstring(gh::kUpdateUrl) : u;
}
// The mod's file name in this game folder: xinput1_3.dll (Steam), or xinput1_4.dll in a Game Pass install
// (the Game Pass games load XINPUT1_4).
std::wstring ProxyName()
{
    if (IsFh3()) return L"GFSDK_Aftermath_Lib_UWP.x64.dll";   // FH3 loads the mod in its Aftermath library's place
    bool has3 = GetFileAttributesW((g_dir + L"xinput1_3.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    bool has4 = GetFileAttributesW((g_dir + L"xinput1_4.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    return has4 && !has3 ? L"xinput1_4.dll" : L"xinput1_3.dll";
}
// The update list names the mod xinput1_3.dll: it goes in under the name this folder uses.
void MapTargets(gh::UpdInfo& u)
{
    std::wstring proxy = ProxyName();
    for (auto& f : u.files)
        if (!lstrcmpiW(f.target.c_str(), L"xinput1_3.dll")) f.target = proxy;
}
std::wstring InstalledVersion()
{
    std::wstring v = gh::FileVersion(g_dir + ProxyName());
    return v.empty() ? L"0" : v;
}
// for people: the builds before 2026-10-16 had no version number
std::wstring VerText(const std::wstring& v) { return v == L"0" ? Tr(L"an earlier build") : v; }
// <ini name>_update.log: every check and install, newest last (started afresh once it passes 64 KB)
void UpdLog(const std::wstring& line)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t ts[40];
    swprintf_s(ts, L"%04u-%02u-%02u %02u:%02u:%02u  ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring w = ts + line + L"\r\n";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), &s[0], n, nullptr, nullptr);
    std::wstring path = g_data + IniBase() + L"_update.log";
    WIN32_FILE_ATTRIBUTE_DATA fa;
    bool fresh = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa) && (fa.nFileSizeHigh || fa.nFileSizeLow > 65536);
    HANDLE f = CreateFileW(path.c_str(), fresh ? GENERIC_WRITE : FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, fresh ? CREATE_ALWAYS : OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD wr;
    WriteFile(f, s.data(), DWORD(s.size()), &wr, nullptr);
    CloseHandle(f);
}

DWORD WINAPI CheckThread(void*)
{
    auto* r = new CheckResult{};
    r->ok = gh::FetchList(UpdateUrl(), Section().c_str(), &r->u, &r->err);
    if (!PostMessageW(g_wnd, WM_GH_CHECKED, 0, LPARAM(r))) delete r;
    return 0;
}
// [settings] update_available=<version> for the in-headset menu's title (" - Update Available"); empty = removed.
// Written only when it changes. The mod also compares it with its own version (2026-11-18).
void SetUpdateFlag(const std::wstring& ver)
{
    wchar_t cur[32];
    GetPrivateProfileStringW(L"settings", L"update_available", L"", cur, 32, g_ini.c_str());
    if (ver == cur) return;
    WritePrivateProfileStringW(L"settings", L"update_available", ver.empty() ? nullptr : ver.c_str(), g_ini.c_str());
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());
}

void StartCheck()
{
    if (!GetInt(L"update_check", 1)) {
        SetUpdateFlag(L"");
        return;
    }
    if (HANDLE t = CreateThread(nullptr, 0, CheckThread, nullptr, 0, nullptr)) CloseHandle(t);
}
void OnChecked(CheckResult* r)
{
    g_installed = InstalledVersion();
    if (!r->ok) UpdLog(L"check: this is " + g_installed + L"; " + r->err);
    else if (gh::CompareVersions(r->u.version, g_installed) <= 0) {
        UpdLog(L"check: this is " + g_installed + L", the latest is " + r->u.version);
        SetUpdateFlag(L"");
    } else {
        g_upd = r->u;
        SetUpdateFlag(g_upd.version);
        MapTargets(g_upd);
        UpdLog(L"check: this is " + g_installed + L", " + g_upd.version + L" is available");
        SetDlgItemTextW(g_wnd, ID_UPDATE, Tf(L"Update to %s ...", g_upd.version.c_str()).c_str());
        ShowWindow(GetDlgItem(g_wnd, ID_UPDATE), SW_SHOWNOACTIVATE);
        Status(Tf(L"GrayHorizon %s is available (this is %s).", g_upd.version.c_str(), VerText(g_installed).c_str()).c_str());
    }
    delete r;
}

void Say(void*, const std::wstring& t) { PostMessageW(g_wnd, WM_GH_SAY, 0, LPARAM(new std::wstring(t))); }
// Set up ReShade (2026-11-28, FHVRSettings/ghrssetup.inc): for FH3 the DLL and the effects go in the game folder
// (ReShadePrepare copies the DLL to d3d12.dll and lists the effects for the sandbox), ReShade's ini is LocalState's
std::wstring RsFolder() { return g_dir.substr(0, g_dir.size() - 1); }
std::wstring RsConfigFolder() { return g_data + L"ReShade"; }
void RsAfterSetup()
{
    std::wstring rs = ReShadePrepare();
    if (!rs.empty()) Status(rs.c_str());
}
#include "../../FHVRSettings/ghrssetup.inc"
#include "../../FHVRSettings/ghlook.inc"   // the look: icons, buttons, tabs, footer bar (2026-12-10)
#include "../../FHVRSettings/ghbind.inc"   // the hotkeys as pills (2026-12-10)
#include "../../FHVRSettings/ghsupport.inc"   // the Support menu and the support package (2026-12-03)
// FH3: FH3 Data Out's settings beside FH3DataOut.exe (gh3start.log is in the data folder with the logs)
void SupportExtraFiles(std::vector<std::wstring>& files)
{
    if (g_mod == &kMods[0] && !g_doIni.empty() && GetFileAttributesW(g_doIni.c_str()) != INVALID_FILE_ATTRIBUTES) files.push_back(g_doIni);
}
int ReShadeCheck()
{
    for (int i = 0; i < kCheckN; i++) if (!wcscmp(kChecks[i].key, L"reshade")) return ID_CHECK0 + i;
    return 0;
}
DWORD WINAPI InstallThread(void*)
{
    auto* r = new InstallResult{};
    r->ok = gh::Install(g_dir, g_upd, g_self, &r->selfReplaced, &r->denied, &r->err, Say, nullptr);
    if (!PostMessageW(g_wnd, WM_GH_DONE, 0, LPARAM(r))) delete r;
    return 0;
}
// the same install by an elevated copy of this program (--apply-update): exit code 0 done, 3 done and this
// program replaced, 1 failed (it said why)
DWORD WINAPI ElevatedThread(void* proc)
{
    WaitForSingleObject(HANDLE(proc), INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(HANDLE(proc), &code);
    CloseHandle(HANDLE(proc));
    auto* r = new InstallResult{code == 0 || code == 3, code == 3, false, code == 1 ? L"" : L"the update was not installed"};
    if (code == 1) r->err = L"see " + IniBase() + L"_update.log";
    if (!PostMessageW(g_wnd, WM_GH_DONE, 1, LPARAM(r))) delete r;
    return 0;
}

void UpdateBusy(bool busy)
{
    g_updBusy = busy;
    EnableWindow(GetDlgItem(g_wnd, ID_UPDATE), !busy);
}

void OnUpdateButton()
{
    if (g_updBusy || g_upd.files.empty()) return;
    if (GameRunning()) {
        MessageBoxW(g_wnd, Tf(L"Close %s first: the game holds the mod's files while it runs.\n\nThe Update button stays here.", g_mod->game).c_str(),
                    Tr(L"GrayHorizon update"), MB_ICONINFORMATION);
        return;
    }
    std::wstring msg = Tf(L"GrayHorizon %s for %s is available (you have %s).", g_upd.version.c_str(), g_mod->game, VerText(g_installed).c_str());
    if (!g_upd.notes.empty()) msg += std::wstring(L"\n\n") + Tr(L"What's new:") + L"\n" + g_upd.notes;   // (the notes stay in English)
    msg += std::wstring(L"\n\n") + Tr(L"Install it now? Your settings and HUD layout stay as they are.");
    if (MessageBoxW(g_wnd, msg.c_str(), Tr(L"GrayHorizon update"), MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    UpdateBusy(true);
    if (HANDLE t = CreateThread(nullptr, 0, InstallThread, nullptr, 0, nullptr)) CloseHandle(t);
    else UpdateBusy(false);
}

// this program was replaced: the new one starts, this one closes
void Restart()
{
    if (Dirty() && MessageBoxW(g_wnd, Tr(L"Save the changes first?"), L"GrayHorizon Settings", MB_YESNO | MB_ICONQUESTION) == IDYES) Save(false);
    if (g_instanceMutex) CloseHandle(g_instanceMutex), g_instanceMutex = nullptr;
    ShellExecuteW(nullptr, L"open", g_self.c_str(), nullptr, g_dir.c_str(), SW_SHOWNORMAL);
    DestroyWindow(g_wnd);
}

void OnInstalled(InstallResult* r, bool elevated)
{
    UpdateBusy(false);
    if (r->ok) {
        if (!elevated) UpdLog(L"installed " + g_upd.version + L" (was " + g_installed + L")");
        g_installed = InstalledVersion();
        ShowWindow(GetDlgItem(g_wnd, ID_UPDATE), SW_HIDE);
        Status(Tf(L"GrayHorizon %s is installed. Start %s to use it.", g_upd.version.c_str(), g_mod->game).c_str());
        if (r->selfReplaced) {
            MessageBoxW(g_wnd, Tf(L"GrayHorizon %s is installed.\n\nGrayHorizon Settings was updated too: it restarts now.", g_upd.version.c_str()).c_str(),
                        Tr(L"GrayHorizon update"), MB_ICONINFORMATION);
            Restart();
        }
    } else if (r->denied && !elevated) {
        UpdLog(L"install: " + r->err);
        std::wstring q = Tf(L"Windows did not allow changes in the game folder:\n%s\n\nInstall with administrator rights?", g_dir.c_str());
        if (MessageBoxW(g_wnd, q.c_str(), Tr(L"GrayHorizon update"), MB_YESNO | MB_ICONQUESTION) == IDYES) {
            SHELLEXECUTEINFOW se{sizeof(se)};
            se.fMask = SEE_MASK_NOCLOSEPROCESS;
            se.hwnd = g_wnd;
            se.lpVerb = L"runas";
            se.lpFile = g_self.c_str();
            std::wstring args = L"--apply-update --ini \"" + g_ini + L"\"";
            se.lpParameters = args.c_str();
            se.lpDirectory = g_dir.c_str();
            se.nShow = SW_HIDE;
            if (ShellExecuteExW(&se) && se.hProcess) {
                UpdateBusy(true);
                Status(L"Installing with administrator rights ...");
                if (HANDLE t = CreateThread(nullptr, 0, ElevatedThread, se.hProcess, 0, nullptr)) CloseHandle(t);
            }
        }
    } else {
        if (!elevated) UpdLog(L"install: " + r->err);
        Status(L"The update was not installed.");
        if (!elevated) MessageBoxW(g_wnd, Tf(L"The update was not installed:\n\n%s", r->err.c_str()).c_str(), Tr(L"GrayHorizon update"), MB_ICONWARNING);
    }
    delete r;
}

// --apply-update: the install without a window (used elevated by the button above; also a test switch)
int ApplyUpdateHeadless(bool quiet)
{
    gh::UpdInfo u;
    std::wstring err, inst = InstalledVersion();
    bool selfReplaced = false, denied = false, ok = gh::FetchList(UpdateUrl(), Section().c_str(), &u, &err);
    if (ok && gh::CompareVersions(u.version, inst) <= 0) {
        UpdLog(L"apply: this is " + inst + L", the latest is " + u.version + L" - nothing to do");
        return 0;
    }
    if (ok) MapTargets(u);
    if (ok) ok = gh::Install(g_dir, u, g_self, &selfReplaced, &denied, &err, [](void*, const std::wstring&) {}, nullptr);
    UpdLog(ok ? L"installed " + u.version + L" (was " + inst + L")" : L"apply: " + err);
    if (!ok && !quiet) MessageBoxW(nullptr, Tf(L"The update was not installed:\n\n%s", err.c_str()).c_str(), Tr(L"GrayHorizon update"), MB_ICONWARNING);
    return ok ? (selfReplaced ? 3 : 0) : 1;
}

// Esc for the mod (FH3, 2026-12-05): the mod runs inside FH3's sandbox, whose SendInput reaches nothing, so its pause
// for a live resize never opened. This program runs outside it (started from the desktop, or beside the launcher) and
// may press keys for the game: the mod posts kEscMsg (wParam kEscMagic, lParam 1 = down, 0 = up) and the key goes in
// from here, tagged as the mod's own (its keyboard hook lets it through). The message is let in from the sandbox below
// (ChangeWindowMessageFilterEx).
const UINT kEscMsg = RegisterWindowMessageW(L"GrayHorizon_PressEsc");
constexpr WPARAM kEscMagic = 0x47484553;   // 'GHES'
void PressEscForGame(bool down)
{
    auto key = [](std::vector<INPUT>& in, WORD vk, WORD scan, bool ext, bool up) {
        INPUT i{};
        i.type = INPUT_KEYBOARD;
        i.ki.wVk = vk;
        i.ki.wScan = scan;
        i.ki.dwFlags = (ext ? KEYEVENTF_EXTENDEDKEY : 0) | (up ? KEYEVENTF_KEYUP : 0);
        i.ki.dwExtraInfo = 0x46483456;   // the mod's kInjectTag
        in.push_back(i);
    };
    std::vector<INPUT> in;
    if (down) {   // the modifiers up first (the game must not see Ctrl+Shift+Esc), as the mod's own PrEsc
        key(in, VK_LCONTROL, 0x1D, false, true);
        key(in, VK_RCONTROL, 0x1D, true, true);
        key(in, VK_LSHIFT, 0x2A, false, true);
        key(in, VK_RSHIFT, 0x36, false, true);
        key(in, VK_LMENU, 0x38, false, true);
        key(in, VK_RMENU, 0x38, true, true);
    }
    key(in, VK_ESCAPE, 0x01, false, !down);
    SendInput(UINT(in.size()), in.data(), sizeof(INPUT));
}
LRESULT CALLBACK WndProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    if (m == kEscMsg && kEscMsg) {
        if (wp == kEscMagic) PressEscForGame(lp != 0);
        return 0;
    }
    if (g_rebuilding && (m == WM_COMMAND || m == WM_HSCROLL || m == WM_NOTIFY)) return DefWindowProcW(w, m, wp, lp);   // (refilling after a resize)
    switch (m) {
    case WM_APP + 7:   // OpenSandboxed could not open the file
        Status(L"Windows would not open it from here (the game's sandbox). The files are in the folder FH3 keeps them in: "
               L"%LOCALAPPDATA%\\Packages\\Microsoft.OpusPG_8wekyb3d8bbwe\\LocalState");
        return 0;
    case WM_MEASUREITEM: {   // g_classic: owner-drawn drop-downs
        auto* mi = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
        if (mi->CtlType == ODT_COMBOBOX) mi->itemHeight = UINT(S(20));
        return TRUE;
    }
    case WM_DRAWITEM:
        DrawOwned(reinterpret_cast<const DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_TIMER:
        if (wp == 1) PollSuggest(), StartPoll();
        else if (wp == 2) LivePoll(), GhFooterTick();
        else if (wp == 6) AutoSaveNow();
        else if (wp == 5) LearnPoll();
        else if (wp == 3) {
            KillTimer(w, 3);
            SetWindowLongPtrW(w, GWL_EXSTYLE, GetWindowLongPtrW(w, GWL_EXSTYLE) & ~LONG_PTR(WS_EX_NOACTIVATE));
            if (g_fgAtStart && g_fgAtStart != w && GetForegroundWindow() == w) SetForegroundWindow(g_fgAtStart);
        }
        else if (wp == 4) {   // an updated copy of this program started: the old one has stopped by now
            // not while an update runs: CleanOld takes gh-update.tmp with it (an install started in the first 10 s
            // failed with Windows error 3, 2026-10-28) - the timer comes back
            if (g_updBusy) return 0;
            KillTimer(w, 4);
            gh::CleanOld(g_dir);
        }
        return 0;
    case WM_GH_CHECKED:
        OnChecked(reinterpret_cast<CheckResult*>(lp));
        return 0;
    case WM_GH_SAY: {
        auto* t = reinterpret_cast<std::wstring*>(lp);
        Status(t->c_str());
        delete t;
        return 0;
    }
    case WM_GH_RSSAY: {
        auto* t = reinterpret_cast<std::wstring*>(lp);
        Status(t->c_str());
        delete t;
        return 0;
    }
    case WM_GH_RSDONE:
        OnReShadeSetupDone(reinterpret_cast<RsSetupResult*>(lp), ID_RSSETUP, ReShadeCheck());
        return 0;
    case WM_GH_DONE:
        OnInstalled(reinterpret_cast<InstallResult*>(lp), wp != 0);
        return 0;
    case WM_APP + 30:   // the language changed and saved: open again in it
        Restart();
        return 0;
    case WM_HSCROLL:   // the size slider moved (mouse or keys)
        if (lp && GetDlgCtrlID(HWND(lp)) == ID_SIZE) {
            // dragged to within 3% of Full: exactly the headset's own size (the keys still step 1% at a time)
            int code = LOWORD(wp), pc = Pct();
            if ((code == TB_THUMBTRACK || code == TB_THUMBPOSITION) && pc != 100 && abs(pc - 100) <= 3) SetPct(100);
            if (Sel(ID_RES) != 1) {   // the slider moved: a size of your own from now on (no learning mode for it at the next start)
                if (Sel(ID_RES) == 0 && g_autoScale > 0.f) g_scaleManual = int(g_autoScale * 100.f + 0.5f);   // the scale stays put
                SetSel(ID_RES, 1);
                g_keepW = g_keepH = 0;
            }
            ShowSize(false);
            AutoSaveSoon(400);
        } else if (lp && GetDlgCtrlID(HWND(lp)) == ID_SCALE && IsWindowEnabled(HWND(lp))) {   // the render scale
            int code = LOWORD(wp), p = ScalePos(), was = g_scaleManual;
            if (code == TB_PAGEUP || code == TB_PAGEDOWN) {   // the next stop toward the click
                bool up = p > was;
                p = up ? kScaleHi : kScaleLo;
                for (int i = 0; i < kStopN; i++) {
                    int q = up ? kStops[i].pct : kStops[kStopN - 1 - i].pct;
                    if (up ? q > was : q < was) { p = q; break; }
                }
            } else if (code == TB_THUMBTRACK || code == TB_THUMBPOSITION) {
                p = ScaleSnap(p);
            }
            if (code == TB_THUMBTRACK) {   // while dragging: show where it lands, move it at the end
                std::wstring t = std::to_wstring(p) + L"%";
                std::wstring n = ScaleName(p);
                if (!n.empty()) t += L", " + n;
                SetDlgItemTextW(g_wnd, ID_SCALETXT, t.c_str());
                return 0;
            }
            if (code != TB_ENDTRACK) {
                g_scaleManual = p;
                if (Sel(ID_RES) == 0) {   // a size of your own from now on, where learning mode would have started
                    SetSel(ID_RES, 1);
                    ShowSize(true);
                } else {
                    ShowSize(false);   // the size line's "renders at" and the slider itself (ShowAutoScale)
                }
            }
        }
        return 0;
    case WM_NOTIFY: {
        auto* nh = reinterpret_cast<NMHDR*>(lp);
        if (nh->idFrom == ID_TABS && nh->code == TCN_SELCHANGE) {
            int i = int(TabCtrl_GetCurSel(nh->hwndFrom));
            if (i >= 0 && i < int(g_tabPage.size())) ShowPage(g_tabPage[i]);
        }
        if (nh->code == NM_CUSTOMDRAW) {
            wchar_t cls[16];
            GetClassNameW(nh->hwndFrom, cls, 16);
            DWORD bt = DWORD(GetWindowLongW(nh->hwndFrom, GWL_STYLE)) & BS_TYPEMASK;
            if (!lstrcmpiW(cls, L"BUTTON") && (bt == BS_PUSHBUTTON || bt == BS_DEFPUSHBUTTON))   // (ghlook.inc: icon, rounded; Save blue with changes)
                return GhButtonDraw(reinterpret_cast<NMCUSTOMDRAW*>(lp), nh->idFrom == ID_UPDATE);
            if (!lstrcmpiW(cls, L"BUTTON") && bt == BS_AUTOCHECKBOX) {   // the settings' boxes as on / off switches (ghlook.inc, 2026-12-10)
                int cid = int(nh->idFrom);
                bool sw = (cid >= ID_CHECK0 && cid < ID_CHECK0 + kCheckN) || (cid >= ID_DO_OXRMC && cid <= ID_DO_PRECISE);
                return sw ? GhSwitchDraw(reinterpret_cast<NMCUSTOMDRAW*>(lp)) : CheckDraw(reinterpret_cast<NMCUSTOMDRAW*>(lp));
            }
        }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (code == EN_SETFOCUS || code == CBN_SETFOCUS || code == BN_SETFOCUS) return 0;
        if (id == ID_HS && code == CBN_SELCHANGE) PickHeadset();
        else if (id == ID_RES && code == CBN_SELCHANGE) ShowSize(true);
        else if (id == ID_EYE && code == CBN_SELCHANGE) EyeChanged();
        else if (id == HalfCheck() && code == BN_CLICKED) HalfChanged();
        else if (id == ID_AA && code == CBN_SELCHANGE) ShowScale(), ShowSize(false);
        else if ((id == ID_TRIMT || id == ID_TRIMB || id == ID_TRIMI || id == ID_TRIMO) && code == EN_CHANGE) ShowSize(false);
        else if (id == ID_TUNE) TuneClick();
        else if (id == ID_RESET) ResetDefaults();
        else if (id == ID_RESTORE) RestoreBackup();
        else if (id == ID_OPENINI) Open(g_mod->ini);
        else if (id == ID_OPENLOG) Open(g_mod->log);
        else if (id == ID_OPENSTATS) Open(g_mod->stats);
        else if (SupportToolCommand(id)) {}
        else if (id == ID_UPDATE) OnUpdateButton();
        else if (id >= ID_CHECK0 && id < ID_CHECK0 + kCheckN && kChecks[id - ID_CHECK0].pad && code == BN_CLICKED) DroneEnable();
        else if (id == ID_RSSETUP) OnReShadeSetup(ID_RSSETUP, ReShadeCheck());
        else if (id == ID_START) StartGame();
        else if (id >= ID_CHECK0 && id < ID_CHECK0 + kCheckN && code == BN_CLICKED && !wcscmp(kChecks[id - ID_CHECK0].key, L"dataout_start") &&
                 IsDlgButtonChecked(w, id) == BST_CHECKED && DataOutPath().empty()) {
            CheckDlgButton(w, id, BST_UNCHECKED);
            Status(L"FH3 Data Out: FH3DataOut.exe isn't beside GrayHorizon Settings - it comes with the GrayHorizon FH3 download.");
        }
        else if (id == IDCANCEL) SendMessageW(w, WM_CLOSE, 0, 0);
        if (id >= ID_HOT0 && id < ID_HOT0 + kHotN && code == EN_CHANGE) GhBindsRefresh();   // (the pills show the box)
        if (IsWindow(w) && !g_rebuilding) {   // a change: saved by itself (above)
            if (code == EN_KILLFOCUS) AutoSaveNow();             // (the box left: now)
            else if (code == EN_CHANGE) AutoSaveSoon(1500);      // (typing: when it stops)
            else if (code == BN_CLICKED || code == CBN_SELCHANGE) AutoSaveSoon(150);
        }
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;   // (WM_PAINT does it all)
    case WM_LBUTTONDOWN:   // a click beside the controls: a pill waiting for a key stops waiting
        GhBindCancel();
        return 0;
    case WM_PAINT: {   // the window: its colour and the cards of the page shown (ghlook.inc)
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        FillRect(dc, &ps.rcPaint, g_bgBrush);
        GhCardsPaint(dc);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        int id = GetDlgCtrlID(HWND(lp));
        HDC dc = HDC(wp);
        wchar_t cls[16];
        GetClassNameW(HWND(lp), cls, 16);
        if (!lstrcmpiW(cls, L"EDIT")) {   // (a read-only or disabled edit box)
            SetTextColor(dc, kDimFg);
            SetBkColor(dc, kField);
            return LRESULT(g_fieldBrush);
        }
        SetBkMode(dc, TRANSPARENT);
        // the trim lead-in is the one bright line; the other notes stay a little dimmer than labels
        SetTextColor(dc, id == ID_TRIMLEAD ? kTrimLead : id == ID_NOTE ? kNoteFg : kFg);
        return LRESULT(GhBackBrush(HWND(lp)));   // (on a card: its colour)
    }
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX: {
        HDC dc = HDC(wp);
        SetTextColor(dc, kFg);
        SetBkColor(dc, kField);
        return LRESULT(g_fieldBrush);
    }
    case WM_CLOSE: {
        if (g_updBusy && MessageBoxW(w, Tr(L"An update is being installed. Close anyway? (Nothing in the game folder changes until the download is complete.)"),
                                     L"GrayHorizon Settings", MB_YESNO | MB_ICONQUESTION) != IDYES)
            return 0;
        if (Dirty()) {
            AutoSaveNow();   // (what was still waiting to save itself)
            if (Dirty() && MessageBoxW(w, Tr(L"Some changes could not be saved (the line at the bottom says why). Close anyway?"),
                                       L"GrayHorizon Settings", MB_YESNO | MB_ICONWARNING) != IDYES)
                return 0;
        }
        DestroyWindow(w);
        return 0;
    }
    case WM_SIZING:
        OnSizing(wp, reinterpret_cast<RECT*>(lp));
        return TRUE;
    case WM_EXITSIZEMOVE:
        if (g_dragDpi && g_dragDpi != g_dpi) RebuildAt(g_dragDpi);
        g_dragDpi = 0;
        return 0;
    case WM_DESTROY:
        PlaceSave();
        ScaleSave();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}


// ---- the window's size: the layout is in points at g_dpi. On a small screen at a big scale (1440p at 200%, 1080p at
// 150%) the whole window did not fit and the buttons were off the bottom (2026-11-28): then everything is built again
// at a lower g_dpi, text and all, until it fits the monitor's work area.
int g_sysDpi = 96;
SIZE g_fitTest;   // --fit-test WxH: a pretend work area, for trying this on a big screen
void MakeFonts()
{
    for (HFONT* f : {&g_font, &g_bold, &g_small, &g_mono, &g_kpi})
        if (*f) DeleteObject(*f), *f = nullptr;
    NONCLIENTMETRICSW ncm{sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    if (const wchar_t* face = GhLangFontFace(nullptr)) wcscpy_s(ncm.lfMessageFont.lfFaceName, face);   // (Chinese: its own font)
    ncm.lfMessageFont.lfHeight = MulDiv(ncm.lfMessageFont.lfHeight, g_dpi, g_sysDpi);   // (the system's font is at the system's scale)
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    LOGFONTW lf = ncm.lfMessageFont;
    lf.lfWeight = FW_SEMIBOLD;
    g_bold = CreateFontIndirectW(&lf);
    lf = ncm.lfMessageFont;
    lf.lfHeight = lf.lfHeight * 9 / 10;
    g_small = CreateFontIndirectW(&lf);
    g_mono = CreateFontW(-S(13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                         FIXED_PITCH | FF_MODERN, L"Consolas");
    g_kpi = CreateFontW(-S(26), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                        DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}
BOOL CALLBACK KillChild(HWND c, LPARAM) { DestroyWindow(c); return TRUE; }
void BuildToFit(DWORD style, HMONITOR mon)
{
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int availW = mi.rcWork.right - mi.rcWork.left, availH = mi.rcWork.bottom - mi.rcWork.top;
    if (g_fitTest.cx > 0) availW = g_fitTest.cx, availH = g_fitTest.cy;
    for (int pass = 0; pass < 4; pass++) {
        int h = g_layoutH = Build();
        RECT r{0, 0, S(kPad + kFormW + kPad), S(h)};
        AdjustWindowRect(&r, style, FALSE);
        int ww = r.right - r.left, wh = r.bottom - r.top;
        SetWindowPos(g_wnd, nullptr, 0, 0, ww, wh, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);   // (without NOACTIVATE this took the focus, still hidden)
        if ((ww <= availW && wh <= availH) || g_dpi <= 72) return;
        // the client area shrinks with g_dpi, the title bar and frame do not
        int frameW = ww - S(kPad + kFormW + kPad), frameH = wh - S(h);
        int dw = MulDiv(availW - frameW, g_dpi, S(kPad + kFormW + kPad)), dh = MulDiv(availH - frameH, g_dpi, S(h));
        int nd = (std::min)(dw, dh) - 1;
        if (nd >= g_dpi) nd = g_dpi - 4;   // (text metrics moved the height a little: a step more)
        if (nd < 72) nd = 72;              // (three quarters of 100%: smaller than that is not readable)
        EnumChildWindows(g_wnd, KillChild, 0);
        g_tabPage.clear(), g_placed.clear(), g_picRows.clear();
        g_liveWnd = nullptr;
        g_dpi = nd;
        MakeFonts();
    }
}
// a place saved from a bigger window (or another monitor) may leave the bottom off the screen: moved back onto it
void KeepOnScreen()
{
    RECT r;
    GetWindowRect(g_wnd, &r);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
    int x = r.left, y = r.top;
    if (r.right > mi.rcWork.right) x -= r.right - mi.rcWork.right;
    if (r.bottom > mi.rcWork.bottom) y -= r.bottom - mi.rcWork.bottom;
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y < mi.rcWork.top) y = mi.rcWork.top;
    if (x != r.left || y != r.top) SetWindowPos(g_wnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

// ---- resizing (2026-11-28, GrayHorizon: "just simply adjusts the DPI"): the window keeps its shape while it is dragged, and
// when the drag ends everything is built again at the scale that fills it. A rebuild makes new controls, so what each one
// holds (text, choice, check, slider, shown/greyed) is copied over by control id - unsaved changes stay.
const int kLayoutW = kPad + kFormW + kPad;
struct CtlState {
    int id;
    std::wstring cls, text;
    bool vis, en;
    LRESULT check;
    std::vector<std::wstring> items;
    LRESULT sel, lo, hi, pos;
};
bool NoId(int id) { return id == 0 || id == -1 || id == 0xFFFF; }   // labels: Build writes them the same again
BOOL CALLBACK GrabChild(HWND c, LPARAM lp)
{
    if (GetParent(c) != g_wnd) return TRUE;   // (a combo box's own edit and list)
    int id = GetDlgCtrlID(c);
    if (NoId(id)) return TRUE;
    CtlState st{};
    st.id = id;
    wchar_t cls[64];
    GetClassNameW(c, cls, 64);
    st.cls = cls;
    int n = GetWindowTextLengthW(c);
    std::vector<wchar_t> tb(n + 1);
    GetWindowTextW(c, tb.data(), n + 1);
    st.text = tb.data();
    st.vis = IsWindowVisible(c) != FALSE;
    st.en = IsWindowEnabled(c) != FALSE;
    if (!lstrcmpiW(cls, L"ComboBox")) {
        LRESULT k = SendMessageW(c, CB_GETCOUNT, 0, 0);
        for (LRESULT i = 0; i < k; i++) {
            LRESULT len = SendMessageW(c, CB_GETLBTEXTLEN, i, 0);
            std::vector<wchar_t> b((len > 0 ? len : 0) + 1);
            SendMessageW(c, CB_GETLBTEXT, i, LPARAM(b.data()));
            st.items.push_back(b.data());
        }
        st.sel = SendMessageW(c, CB_GETCURSEL, 0, 0);
    } else if (!lstrcmpiW(cls, L"Button")) {
        st.check = SendMessageW(c, BM_GETCHECK, 0, 0);
    } else if (!lstrcmpiW(cls, TRACKBAR_CLASSW)) {
        st.lo = SendMessageW(c, TBM_GETRANGEMIN, 0, 0), st.hi = SendMessageW(c, TBM_GETRANGEMAX, 0, 0), st.pos = SendMessageW(c, TBM_GETPOS, 0, 0);
    }
    reinterpret_cast<std::vector<CtlState>*>(lp)->push_back(std::move(st));
    return TRUE;
}
BOOL CALLBACK ListChild(HWND c, LPARAM lp)
{
    if (GetParent(c) == g_wnd) reinterpret_cast<std::vector<HWND>*>(lp)->push_back(c);
    return TRUE;
}
void RebuildAt(int dpi)
{
    std::vector<CtlState> had;
    EnumChildWindows(g_wnd, GrabChild, LPARAM(&had));
    int page = g_page;
    g_rebuilding = true;
    SendMessageW(g_wnd, WM_SETREDRAW, FALSE, 0);
    EnumChildWindows(g_wnd, KillChild, 0);
    g_tabPage.clear(), g_placed.clear(), g_picRows.clear();
    g_liveWnd = nullptr;
    g_dpi = dpi;
    MakeFonts();
    g_layoutH = Build();
    std::vector<HWND> now;
    EnumChildWindows(g_wnd, ListChild, LPARAM(&now));
    std::map<int, int> seen;   // the n-th control with an id gets what the n-th one with that id had
    std::vector<std::pair<HWND, const CtlState*>> pairs;
    for (HWND c : now) {
        int id = GetDlgCtrlID(c);
        if (NoId(id)) continue;
        int k = seen[id]++, m = 0;
        for (auto& st : had)
            if (st.id == id && m++ == k) {
                pairs.push_back({c, &st});
                break;
            }
    }
    for (auto& pr : pairs) {
        HWND c = pr.first;
        const CtlState& st = *pr.second;
        wchar_t cls[64];
        GetClassNameW(c, cls, 64);
        if (st.cls != cls) continue;
        if (!lstrcmpiW(cls, L"ComboBox")) {
            SendMessageW(c, CB_RESETCONTENT, 0, 0);
            for (auto& t : st.items) SendMessageW(c, CB_ADDSTRING, 0, LPARAM(t.c_str()));
            SendMessageW(c, CB_SETCURSEL, st.sel, 0);
        } else if (!lstrcmpiW(cls, TRACKBAR_CLASSW)) {
            SendMessageW(c, TBM_SETRANGE, FALSE, MAKELPARAM(st.lo, st.hi));
            SendMessageW(c, TBM_SETPOS, TRUE, st.pos);
        } else {
            SetWindowTextW(c, st.text.c_str());
            if (!lstrcmpiW(cls, L"Button")) SendMessageW(c, BM_SETCHECK, st.check, 0);
        }
    }
    ShowPage(page);
    for (auto& pr : pairs) {
        bool placed = false;
        for (auto& p : g_placed)
            if (p.w == pr.first) placed = true;
        if (!placed) ShowWindow(pr.first, pr.second->vis ? SW_SHOWNA : SW_HIDE);   // (the page's own are ShowPage's)
        EnableWindow(pr.first, pr.second->en);
    }
    g_rebuilding = false;
    RECT r{0, 0, S(kLayoutW), S(g_layoutH)};
    AdjustWindowRect(&r, DWORD(GetWindowLongPtrW(g_wnd, GWL_STYLE)), FALSE);
    SetWindowPos(g_wnd, nullptr, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    SendMessageW(g_wnd, WM_SETREDRAW, TRUE, 0);
    RedrawWindow(g_wnd, nullptr, nullptr, RDW_ERASE | RDW_FRAME | RDW_INVALIDATE | RDW_ALLCHILDREN);
    SetFocus(g_wnd);
}
// the biggest scale the window may be dragged to: the system's own, or less when that would not fit the monitor
int MaxDpi()
{
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT fr{0, 0, 0, 0};
    AdjustWindowRect(&fr, DWORD(GetWindowLongPtrW(g_wnd, GWL_STYLE)), FALSE);
    int fw = fr.right - fr.left, fh = fr.bottom - fr.top;
    int d = (std::min)(MulDiv(mi.rcWork.right - mi.rcWork.left - fw, 96, kLayoutW), MulDiv(mi.rcWork.bottom - mi.rcWork.top - fh, 96, g_layoutH));
    return (std::max)(72, (std::min)(g_sysDpi, d));
}
void OnSizing(WPARAM edge, RECT* r)
{
    RECT fr{0, 0, 0, 0};
    AdjustWindowRect(&fr, DWORD(GetWindowLongPtrW(g_wnd, GWL_STYLE)), FALSE);
    int fw = fr.right - fr.left, fh = fr.bottom - fr.top;
    int dw = MulDiv(r->right - r->left - fw, 96, kLayoutW), dh = MulDiv(r->bottom - r->top - fh, 96, g_layoutH);
    int d = edge == WMSZ_LEFT || edge == WMSZ_RIGHT ? dw : edge == WMSZ_TOP || edge == WMSZ_BOTTOM ? dh : (std::min)(dw, dh);
    d = (std::max)(72, (std::min)(MaxDpi(), d));
    g_dragDpi = d;
    int nw = MulDiv(kLayoutW, d, 96) + fw, nh = MulDiv(g_layoutH, d, 96) + fh;
    if (edge == WMSZ_LEFT || edge == WMSZ_TOPLEFT || edge == WMSZ_BOTTOMLEFT) r->left = r->right - nw;
    else r->right = r->left + nw;
    if (edge == WMSZ_TOP || edge == WMSZ_TOPLEFT || edge == WMSZ_TOPRIGHT) r->top = r->bottom - nh;
    else r->bottom = r->top + nh;
}
// the scale chosen by dragging, per game, beside the window's place (percent of the system's)
void ScaleSave()
{
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\GrayHorizon", 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    DWORD pct = DWORD(MulDiv(g_dpi, 100, g_sysDpi));
    RegSetValueExW(k, (IniBase() + L" scale").c_str(), 0, REG_DWORD, reinterpret_cast<const BYTE*>(&pct), sizeof(pct));
    RegCloseKey(k);
}
int ScaleLoad()
{
    DWORD pct = 100, sz = sizeof(pct);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\GrayHorizon", (IniBase() + L" scale").c_str(), RRF_RT_REG_DWORD, nullptr, &pct, &sz) != ERROR_SUCCESS)
        return 100;
    return pct < 30 || pct > 100 ? 100 : int(pct);
}

}   // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    // System DLLs from System32 only: this program sits in the game folder, where a game may keep its own
    // winmm.dll / version.dll / dxgi.dll for a loader of its own - one of those ended up in here and put up its
    // own error box (FH5 folder, 2026-10-07). The static imports are covered by /DEPENDENTLOADFLAG:0x800.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    g_inst = inst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);   // (FH3 start: activation manager, shortcut, file dialog)
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES | ICC_TAB_CLASSES | ICC_BAR_CLASSES};   // (bar: the size slider)
    InitCommonControlsEx(&icc);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    bool saveTest = false, setTest = false, applyUpdate = false, checkUpdate = false, quiet = false;
    std::wstring given, resetBits, grantSvr;
    bool checkSvr = false;
    for (int i = 1; i < argc; i++) {
        if (!lstrcmpW(argv[i], L"--ini") && i + 1 < argc) given = argv[++i];
        else if (!lstrcmpW(argv[i], L"--reset-test") && i + 1 < argc) resetBits = argv[++i];
        else if (!lstrcmpW(argv[i], L"--save-test")) saveTest = true;
        else if (!lstrcmpW(argv[i], L"--set-test")) setTest = true;
        else if (!lstrcmpW(argv[i], L"--live")) g_liveMode = true;
        else if (!lstrcmpW(argv[i], L"--fit-test") && i + 1 < argc) swscanf_s(argv[++i], L"%dx%d", &g_fitTest.cx, &g_fitTest.cy);
        else if (!lstrcmpW(argv[i], L"--apply-update")) applyUpdate = true;
        else if (!lstrcmpW(argv[i], L"--check-update")) checkUpdate = true;   // test: the check only, into the update log
        else if (!lstrcmpW(argv[i], L"--quiet")) quiet = true;
        else if (!lstrcmpW(argv[i], L"--start")) g_autoStart = true;
        else if (!lstrcmpW(argv[i], L"--grant-steamvr") && i + 1 < argc) grantSvr = argv[++i];   // FH3, elevated: SteamVR access (#27)
        else if (!lstrcmpW(argv[i], L"--check-steamvr")) checkSvr = true;   // test: the check only, into gh3start.log   // FH3: start the game straight away (desktop shortcut, launcher)
    }
    {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        g_self = self;
    }
    // g_dir: the game folder (this program sits in it) - the mod's files, updates. g_data: where the ini, logs and
    // stats are - the same folder, or Documents\GrayHorizon\FHn in a Game Pass install (ghdata.h, as the mod does).
    g_dir = g_self;
    g_dir.erase(g_dir.find_last_of(L'\\') + 1);
    GhLangInit(nullptr);   // Windows' display language until the ini is known (below)
    if (!given.empty()) {
        size_t sl = given.find_last_of(L"\\/");
        std::wstring name = sl == std::wstring::npos ? given : given.substr(sl + 1);
        for (auto& m : kMods)
            if (!lstrcmpiW(name.c_str(), m.ini)) g_mod = &m;
        wchar_t full[MAX_PATH];
        GetFullPathNameW(given.c_str(), MAX_PATH, full, nullptr);   // the ini API wants a full path
        g_ini = full;
        g_data = g_ini.substr(0, g_ini.find_last_of(L'\\') + 1);
    } else {
        for (auto& m : kMods)
            if (!g_mod && GetFileAttributesW((g_dir + m.ini).c_str()) != INVALID_FILE_ATTRIBUTES) g_mod = &m;
        // FH3: no ini beside it (that is in LocalState) - the launcher beside it (Microsoft Store install), or the game
        // itself with the mod in place, tells
        // (the launcher's folder has the shipped gh3vr.ini too, so the loop above may have found FH3 already)
        g_launcher = (!g_mod || g_mod == &kMods[0]) && GetFileAttributesW((g_dir + kFh3Launcher).c_str()) != INVALID_FILE_ATTRIBUTES;
        if (g_launcher) g_mod = &kMods[0];
        g_fh3Here = (!g_mod || g_mod == &kMods[0]) && GetFileAttributesW((g_dir + kMods[0].exe).c_str()) != INVALID_FILE_ATTRIBUTES &&
                    GetFileAttributesW((g_dir + L"gfsdk_orig.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!g_mod && g_fh3Here) g_mod = &kMods[0];
        // still the launcher's folder without the launcher: the shipped gh3vr.ini and the mod DLL sit beside this program
        g_launcherMissing = !g_launcher && !g_fh3Here && g_mod == &kMods[0] &&
                            GetFileAttributesW((g_dir + L"GFSDK_Aftermath_Lib_UWP.x64.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
        if (g_mod) {
            wchar_t game[4] = {L'F', L'H', g_mod->ini[2], 0}, prefix[8];
            wcsncpy_s(prefix, g_mod->ini, 5);
            g_data = std::wstring(GhDataDir(nullptr, game, prefix)) + L"\\";
            g_ini = g_data + g_mod->ini;
        }
    }
    if (!g_mod) {
        MessageBoxW(nullptr,
                    Tr(L"No settings file of the VR mod was found next to this program.\n\n"
                       L"Put it in the game's folder, beside xinput1_3.dll and gh4vr.ini, gh5vr.ini or gh6vr.ini\n"
                       L"(Forza Horizon 3: beside forza_x64_release_final.exe with the mod installed, or beside GrayHorizon FH3.exe)."),
                    L"GrayHorizon Settings", MB_ICONINFORMATION);
        return 1;
    }
    GhLangInit(g_ini.c_str());   // [settings] language= (no line: Windows' display language)
    if (g_mod == &kMods[0] && given.empty() && !g_liveMode && !InSandbox()) RemoveOldLink();
    if (applyUpdate) return ApplyUpdateHeadless(quiet);
    if (!grantSvr.empty()) return GrantSteamVrHeadless(grantSvr);
    if (checkSvr) {   // exit code: 0 every SteamVR folder ok, 2 one isn't, 1 none found
        auto dirs = SteamVrFolders();
        int code = dirs.empty() ? 1 : 0;
        for (auto& d : dirs) {
            int r = SteamVrReadable(d);
            StartLog(L"check-steamvr: %ls - %ls", d.c_str(), r == 1 ? L"ok" : r == 0 ? L"Store apps CAN'T read it" : L"permissions unreadable");
            if (r != 1) code = 2;
        }
        if (dirs.empty()) StartLog(L"check-steamvr: no SteamVR folder found");
        return code;
    }
    if (checkUpdate) {
        CheckResult r{};
        r.ok = gh::FetchList(UpdateUrl(), Section().c_str(), &r.u, &r.err);
        std::wstring inst = InstalledVersion();
        bool newer = r.ok && gh::CompareVersions(r.u.version, inst) > 0;
        UpdLog(L"check-update: this is " + inst + L"; " + (r.ok ? L"the list has " + r.u.version + (newer ? L" - newer" : L" - not newer") : r.err));
        return !r.ok ? 1 : newer ? 10 : 0;
    }
    if (!resetBits.empty()) return ResetTest(resetBits.c_str());
    gh::CleanOld(g_dir);   // leftovers of an earlier update
    std::wstring title = Tf(L"GrayHorizon VR for %s", g_mod->game);   // (2026-12-10, GrayHorizon: the name is enough)
    if (given.empty()) {
        // one window per game: the mod starts this program with the game (--live)
        g_instanceMutex = CreateMutexW(nullptr, FALSE, (L"FHVR_settings_" + IniBase()).c_str());
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            if (g_liveMode) return 0;   // the mod's own start: a window is open already
            HWND other = FindWindowW(L"fhvr_settings", title.c_str());
            if (other && !IsHungAppWindow(other)) {
                ShowWindow(other, IsIconic(other) ? SW_RESTORE : SW_SHOW);
                SetForegroundWindow(other);
                // FH3 1.4 report (2026-11-17): with this window still open from the last start, the desktop shortcut /
                // launcher (--start) only brought it forward - often behind SteamVR - and the game never started.
                // The open window gets the start instead (StartGame: not while the game runs already).
                if (g_autoStart) PostMessageW(other, WM_COMMAND, ID_START, 0);
                return 0;
            }
            // (2026-11-25, a Game Pass tester: nothing came up while the game ran) no window of the open copy can be
            // shown - not found, or not responding: this copy opens its own
        }
    }
    HDC sdc = GetDC(nullptr);
    g_dpi = g_sysDpi = GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(nullptr, sdc);
    g_dpi = (std::max)(72, MulDiv(g_sysDpi, ScaleLoad(), 100));   // (dragged smaller last time: that size again)
    MakeFonts();
    WNDCLASSW lc{};
    lc.lpfnWndProc = LiveProc;
    lc.hInstance = inst;
    lc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    lc.lpszClassName = L"fhvr_live";
    RegisterClassW(&lc);

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));   // res/grayhorizon.ico
    g_bgBrush = CreateSolidBrush(kBg);
    g_fieldBrush = CreateSolidBrush(kField);
    // In the sandbox Windows still reports the app as themed, but loads the old controls (comctl32 5.82: the manifest's
    // version 6 is not given there, 2026-10-28), which never take a visual style - the controls' version decides.
    int ccMajor = 0;
    if (HMODULE cc = GetModuleHandleW(L"comctl32.dll"))
        if (auto ver = reinterpret_cast<DLLGETVERSIONPROC>(GetProcAddress(cc, "DllGetVersion"))) {
            DLLVERSIONINFO vi{sizeof(vi)};
            if (SUCCEEDED(ver(&vi))) ccMajor = int(vi.dwMajorVersion);
        }
    g_classic = !IsAppThemed() || ccMajor < 6 || GetEnvironmentVariableW(L"GH_SETTINGS_CLASSIC", nullptr, 0) > 0;   // (see DrawOwned; the variable: to try it)
    wc.hbrBackground = g_bgBrush;
    wc.lpszClassName = L"fhvr_settings";
    RegisterClassW(&wc);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME | WS_CLIPCHILDREN;   // (CLIPCHILDREN: the cards)   // (THICKFRAME: drag to scale, 2026-11-28)
    g_wnd = CreateWindowExW(WS_EX_CONTROLPARENT, wc.lpszClassName, title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, 100, 100, nullptr, nullptr, inst,
                            nullptr);
    if (kEscMsg) ChangeWindowMessageFilterEx(g_wnd, kEscMsg, MSGFLT_ALLOW, nullptr);   // (the mod's Esc, from FH3's sandbox)
    BOOL dark = TRUE;   // the dark title bar (DWMWA_USE_IMMERSIVE_DARK_MODE, Windows 10 20H1 and later)
    DwmSetWindowAttribute(g_wnd, 20, &dark, sizeof(dark));
    GhCaptionColour(g_wnd);   // (ghlook.inc)
    POINT at;
    bool placed = PlaceLoad(&at);
    BuildToFit(style, placed ? MonitorFromPoint(at, MONITOR_DEFAULTTONEAREST) : MonitorFromWindow(g_wnd, MONITOR_DEFAULTTOPRIMARY));
    Load();
    g_installed = InstalledVersion();
    StatusKeep((std::wstring() +   // (no "GrayHorizon x.y.z." first: the footer shows the version - GrayHorizon 2026-12-13)
            Tr(GameRunning() ? L"The game is running: changes apply the next time it starts." : L"Changes apply the next time the game starts.") +
            (!g_mod->liveMenu && Sel(ID_RES) != 2 && !g_fullW ? (StartsHere() ? Tr(L"  Start the game once with the Start button: it sets itself up for this headset.")
                                                          : Tr(L"  Run the game once: it sets itself up for this headset.")) : L"")).c_str());
    if (g_launcherMissing) StatusKeep(Tf(L"%s is missing from this folder - press Start for help.", kFh3Launcher).c_str());
    if (saveTest || setTest) {
        if (setTest) {
            SetSel(ID_EYE, 0);
            SetSel(ID_AA, 0);
            g_scaleManual = 50;
            ShowSize(Sel(ID_RES) == 0);
            CheckDlgButton(g_wnd, ID_CHECK0 + 1, BST_CHECKED);
            SetDlgItemTextW(g_wnd, ID_HOT0 + 18, L"Ctrl+Shift+F5, Alt+F16");
        }
        return Save(true) ? 0 : 2;
    }
    if (placed) SetWindowPos(g_wnd, nullptr, at.x, at.y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    KeepOnScreen();
    // (GrowToFit made the window up to 160 px taller for the status text; with the Details heading gone and a
    // shorter graph it fits as it is - GrayHorizon wanted a smaller window, 2026-10-24)
    if (g_liveMode) {
        // started with the game: on top like the mod's old status window (status_topmost=0 turns that off),
        // and never taking the focus from the game
        if (GetInt(L"status_topmost", 1)) SetWindowPos(g_wnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        // A new program's first window comes to the front whatever it asks for (seen in testing): for its first
        // two seconds the window cannot be activated at all, and the focus goes back if it arrived anyway.
        g_fgAtStart = GetForegroundWindow();
        SetWindowLongPtrW(g_wnd, GWL_EXSTYLE, GetWindowLongPtrW(g_wnd, GWL_EXSTYLE) | WS_EX_NOACTIVATE);
        ShowWindow(g_wnd, SW_SHOWNOACTIVATE);
        SetTimer(g_wnd, 3, 2000, nullptr);
    } else {
        ShowWindow(g_wnd, show);
    }
    SetTimer(g_wnd, 1, 2000, nullptr);   // PollSuggest
    SetTimer(g_wnd, 2, 500, nullptr);    // LivePoll
    SetTimer(g_wnd, 4, 10000, nullptr);  // CleanOld once more
    SetTimer(g_wnd, 5, 30, nullptr);     // LearnPoll: joystick buttons into the hotkey boxes
    LivePoll();
    StartCheck();
    if ((g_launcher || g_fh3Here) && !InSandbox() && !g_liveMode) {   // FH3 starts from here
        if (g_autoStart) PostMessageW(g_wnd, WM_COMMAND, ID_START, 0);
        else OfferShortcut();
    } else if (g_launcherMissing && g_autoStart && !InSandbox() && !g_liveMode)   // the desktop shortcut: explain at once
        PostMessageW(g_wnd, WM_COMMAND, ID_START, 0);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_wnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
