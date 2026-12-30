// ghjoy.inc - joystick / wheel / button-box buttons as hotkeys. Shared by the four mods (a copy in each mod
// folder, like ghwarp.inc); camhook includes it ahead of LoadHotkeys, with GH_JOY_FOCUSED() defined as its
// "the game has focus" test. Source of truth: FHVRSettings\ghjoy.inc.
//
// A [hotkeys] entry "<device>:B<n>" is button n (1-128, as Windows' game controller panel counts them), and
// "<device>:HatUp / HatRight / HatDown / HatLeft" the first hat. They mix with keys: stable_camera = F12, BU0836X:B5.
// <device> is the controller's name as Windows gives it, or any part of it, in any case. GrayHorizon Settings
// writes these by itself when a button is pressed while a hotkey box has the focus.
//
// Read with DirectInput, background + non-exclusive + buffered, so a quick tap is not lost between two polls. Only
// the devices a binding names are opened (a wheel stays untouched unless one of its buttons is bound), and with no
// joystick binding at all there is no thread.
//
// Hiding the buttons from the game ([settings] joy_block, default 0 for now - off since 2026-10-20 until it is ready;
// joy_block=1 turns it on and nothing is hooked without it): FH4/5/6 read controllers through Windows.Gaming.
// Input's RawGameController. Its GetCurrentReading slot in the (shared, per class) vtable is pointed at JoyWgiRead,
// which calls the real one and then clears the bound buttons / hat directions of that controller (matched by USB
// vendor + product id, which DirectInput's guidProduct carries too). DirectInput itself is not touched, so the mod
// still sees them. Xbox pads the game reads as Windows.Gaming.Input Gamepads (a second vtable, hooked the same way:
// JoyPadRead), and it asks XInput too (only at start in FH6), which is our own proxy's export: there
// xinput_proxy.cpp hands each reading to JoyXiFilter / JoyXiKeyHidden (camhook exports them).

#ifndef DIRECTINPUT_VERSION
#define DIRECTINPUT_VERSION 0x0800
#endif
#include <dinput.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.gaming.input.h>
#include <intrin.h>   // _ReturnAddress
#include <psapi.h>    // K32EnumProcessModules (joy_diag)
#pragma comment(lib, "dinput8.lib")
#pragma comment(lib, "dxguid.lib")
#pragma comment(lib, "runtimeobject.lib")

bool HotFire(int act);
bool HotStep(int a, bool check);

constexpr int kJoyHat = 128;   // btn 128..131: the first hat up / right / down / left
constexpr int kJoyBtns = 132;
struct JoyBind { std::string dev; int btn; };   // dev in lower case
std::vector<JoyBind> g_joy[HK_COUNT];

std::string JoyLower(std::string s)
{
    for (auto& c : s) c = char(tolower((unsigned char)c));
    return s;
}

// "BU0836X Interface:B5" -> binding; false if not one
bool ParseJoy(const std::string& s, JoyBind* b)
{
    static const char* kHat[4] = {"HatUp", "HatRight", "HatDown", "HatLeft"};
    size_t colon = s.rfind(':');
    if (colon == std::string::npos) return false;
    std::string dev = s.substr(0, colon), what = s.substr(colon + 1);
    while (!dev.empty() && isspace((unsigned char)dev.back())) dev.pop_back();
    while (!what.empty() && isspace((unsigned char)what.front())) what.erase(what.begin());
    if (dev.empty() || what.empty()) return false;
    b->btn = -1;
    int n = 0;
    if ((what[0] == 'B' || what[0] == 'b') && sscanf_s(what.c_str() + 1, "%d", &n) == 1 && n >= 1 && n <= 128 &&
        std::to_string(n) == what.substr(1))
        b->btn = n - 1;
    for (int i = 0; i < 4; i++)
        if (!_stricmp(what.c_str(), kHat[i])) b->btn = kJoyHat + i;
    if (b->btn < 0) return false;
    b->dev = JoyLower(dev);
    return true;
}

// Only the buttons and the first hat: axis movement (a wheel turning) never fills the event buffer.
struct JoyData { DWORD pov; BYTE btn[128]; };
constexpr DWORD kDiOptional = 0x80000000;   // DIDFT_OPTIONAL, which only the driver header dinputd.h has
DIOBJECTDATAFORMAT g_joyObjs[129];
DIDATAFORMAT g_joyFormat;
void JoyMakeFormat()
{
    g_joyObjs[0] = {&GUID_POV, offsetof(JoyData, pov), DIDFT_POV | DIDFT_ANYINSTANCE | kDiOptional, 0};
    for (int i = 0; i < 128; i++)
        g_joyObjs[1 + i] = {nullptr, DWORD(offsetof(JoyData, btn) + i), DIDFT_BUTTON | DIDFT_ANYINSTANCE | kDiOptional, 0};
    g_joyFormat = {sizeof(DIDATAFORMAT), sizeof(DIOBJECTDATAFORMAT), DIDF_ABSAXIS, sizeof(JoyData), 129, g_joyObjs};
}

// ---- hiding bound buttons from the game
namespace wgi = ABI::Windows::Gaming::Input;
// The menu (ghmenu.inc), when the mod has one: camhook defines these before including this file.
#ifndef GH_MENU_HIDE
#define GH_MENU_HIDE(a) 0        // 1: the menu button, always hidden; 2: a menu control, hidden while the menu is open
#endif
#ifndef GH_MENU_OPEN
#define GH_MENU_OPEN() false
#endif
#ifndef GH_MENU_USED
#define GH_MENU_USED() false    // the menu has been opened (its hiding hooks go in from then on)
#endif
#ifndef GH_JOY_REPEAT_MS
#define GH_JOY_REPEAT_MS 33      // a held step button's repeat (FH3: the keyboard's pace, key_repeat_ms)
#endif
#ifndef GH_MENU_NAV
#define GH_MENU_NAV(a) false     // a control that only does something while the menu is open
#endif

// The wheel as a pad (ghwheelpad3.inc, FH3's own): camhook defines these before including this file.
#ifndef GH_JOY_HELD
#define GH_JOY_HELD(a, down)     // a controller button of action a went down / up (held-state actions: pad_a ...)
#endif
#ifndef GH_PAD_ACTIVE
#define GH_PAD_ACTIVE() false    // the wheel pad's drone / photo mode is up (its controls act, hidden from the game)
#endif
#ifndef GH_PAD_MODE_ACT
#define GH_PAD_MODE_ACT(a) false // a wheel pad control (only does something while GH_PAD_ACTIVE)
#endif
#ifndef GH_PAD_HOOK
#define GH_PAD_HOOK() false      // the wheel pad needs the RacingWheel hook even with nothing bound
#endif
#ifndef GH_PAD_WHEEL
#define GH_PAD_WHEEL(self, r)    // the game's RacingWheel reading, after the hiding: the wheel pad's freeze
#endif
#ifndef GH_PAD_OWN
#define GH_PAD_OWN() false       // the wheel pad's own thread is reading (passes untouched)
#endif
struct JoyBlock { USHORT vid, pid; int btn; bool openOnly; bool padMode; };   // openOnly: hidden only at times - while the
                                                                              // menu is open, or (padMode) the wheel pad's modes
JoyBlock g_blocks[64];            // only ever appended to: the game's input thread reads it without a lock
volatile LONG g_blockN;
bool g_joyBlockOn;                // [settings] joy_block (default 0 for now)

// The hooks that hide buttons from the game go in only when something needs them: joy_block (or the menu button,
// always hidden) at once; the menu's controls once the menu has been opened. A player who never opens it runs as before.
bool JoyHooksWanted();

// How a binding of action a is hidden from the game: 0 not at all, 1 always, 2 while the menu is open (and, after it
// closes, until the button is let go - so the press that closed it never reaches the game).
int JoyHideMode(int a)
{
    int m = GH_MENU_HIDE(a);
    return m ? m : g_joyBlockOn ? 1 : 0;
}

// The menu as the game's readings see it: open, and for kJoyMenuGraceMs after it closed. The mod's own hotkey thread
// can close the menu (menu_enter on Recenter, menu_back) before the game reads the press that did it; that press then
// had no latch and reached the game (FH6, 2026-10-21: the wheel's B2 on Recenter started the house intro). In the
// window a held menu control latches as usual and stays hidden until it is let go.
constexpr ULONGLONG kJoyMenuGraceMs = 300;
volatile LONG g_joyMenuWasOpen;
volatile ULONGLONG g_joyMenuClosedAt;
bool JoyMenuOpenForGame()
{
    ULONGLONG now = GetTickCount64();
    if (GH_MENU_OPEN()) {
        g_joyMenuWasOpen = 1;
        return true;
    }
    if (InterlockedExchange(&g_joyMenuWasOpen, 0)) g_joyMenuClosedAt = now;
    return g_joyMenuClosedAt && now - g_joyMenuClosedAt < kJoyMenuGraceMs;
}
using WgiReadFn = HRESULT(STDMETHODCALLTYPE*)(wgi::IRawGameController*, UINT32, boolean*, UINT32, wgi::GameControllerSwitchPosition*,
                                              UINT32, DOUBLE*, UINT64*);
WgiReadFn g_wgiOrig;              // trampoline: the real RawGameController GetCurrentReading
volatile LONG g_wgiCalls, g_wgiLogs, g_joyLogs;
bool JoyRedirect(BYTE* p, void* to, void** orig, const char* what);   // below, with the xinput1_4 hooks
struct WgiSeen { USHORT vid, pid; bool down[128]; bool latch[kJoyBtns]; };
WgiSeen g_wgiSeen[8];             // per controller: what the game's reading had down (the log), and the menu latches
volatile LONG g_xiMask;           // XInput button bits to clear always (bound buttons of XInput pads); only grows
volatile LONG g_xiOpenMask;       // XInput button bits to clear while the menu is open (its controls); only grows
volatile LONG g_xiCalls, g_xiLogs;
WORD g_xiSeen[4];                 // for the log: the hidden bits each XInput user had down last time
WORD g_xiLatch[4];                // menu controls still held since the menu was open: hidden until let go

// The XInput bits to clear from a reading whose buttons are btns, and the latch for the next one
WORD JoyXiHide(WORD btns, WORD* latch)
{
    WORD openBits = WORD(g_xiOpenMask);
    WORD fromMenu = openBits & (JoyMenuOpenForGame() ? 0xFFFF : *latch);
    *latch = btns & fromMenu;
    return WORD(g_xiMask) | fromMenu;
}

// hat direction bits (1 up, 2 right, 4 down, 8 left) <-> GameControllerSwitchPosition (0 centre, 1 up, 2 up-right ... 8 up-left)
const BYTE kPosToBits[9] = {0, 1, 3, 2, 6, 4, 12, 8, 9};
const BYTE kBitsToPos[16] = {0, 1, 3, 2, 5, 0, 4, 0, 7, 8, 0, 0, 6, 0, 0, 0};

// The log: each module (up to 4) that makes a call, once
void JoyCallerLog(const char* what, void* ret, HMODULE* seen)
{
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m);
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (seen[i] == m) return;
        if (!seen[i] && slot < 0) slot = i;
    }
    if (slot < 0 || InterlockedCompareExchangePointer((void**)&seen[slot], m, nullptr)) return;
    wchar_t mod[MAX_PATH] = L"?";
    if (m) GetModuleFileNameW(m, mod, MAX_PATH);
    const wchar_t* base = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
    Log("joystick: %s called by %ls (+0x%llX)", what, base, (unsigned long long)((BYTE*)ret - (BYTE*)m));
}
HMODULE g_wgiCallers[4];

HRESULT STDMETHODCALLTYPE JoyWgiRead(wgi::IRawGameController* self, UINT32 nb, boolean* b, UINT32 ns, wgi::GameControllerSwitchPosition* s,
                                     UINT32 na, DOUBLE* a, UINT64* ts)
{
    JoyCallerLog("RawGameController reading", _ReturnAddress(), g_wgiCallers);
    HRESULT hr = g_wgiOrig(self, nb, b, ns, s, na, a, ts);
    InterlockedIncrement(&g_wgiCalls);
    LONG n = g_blockN;
    UINT16 vid = 0, pid = 0;
    if (FAILED(hr) || !n || FAILED(self->get_HardwareVendorId(&vid)) || FAILED(self->get_HardwareProductId(&pid))) return hr;
    bool any = false;
    for (LONG i = 0; i < n && !any; i++) any = g_blocks[i].vid == vid && g_blocks[i].pid == pid;
    if (!any) return hr;
    WgiSeen* seen = nullptr;   // this controller's log state and menu latches
    for (auto& w : g_wgiSeen)
        if (!seen && ((w.vid == vid && w.pid == pid) || (!w.vid && !w.pid))) seen = &w;
    if (seen) seen->vid = vid, seen->pid = pid;
    bool open = JoyMenuOpenForGame();
    BYTE hatNow = s && ns && UINT32(s[0]) < 9 ? kPosToBits[s[0]] : 0;
    // what to clear: always-hidden buttons, and menu controls while the menu is open or still held since it was
    bool hide[kJoyBtns] = {};
    bool latchNext[kJoyBtns] = {};
    for (LONG i = 0; i < n; i++) {
        const JoyBlock& k = g_blocks[i];
        if (k.vid != vid || k.pid != pid || k.btn < 0 || k.btn >= kJoyBtns) continue;
        bool down = k.btn < kJoyHat ? b && UINT32(k.btn) < nb && b[k.btn] : (hatNow & (1 << (k.btn - kJoyHat))) != 0;
        if (!k.openOnly) {
            hide[k.btn] = true;
        } else if (open || (seen && seen->latch[k.btn])) {
            hide[k.btn] = true;
            latchNext[k.btn] = down;
        }
    }
    if (seen) memcpy(seen->latch, latchNext, sizeof(latchNext));
    // the log: which buttons the game's reading had go down (to compare with the "joystick: ... B<n> pressed" lines)
    if (b && seen && g_wgiLogs < 40)
        for (UINT32 i = 0; i < nb && i < 128; i++) {
            if (b[i] && !seen->down[i] && InterlockedIncrement(&g_wgiLogs) <= 40)
                Log("joystick: the game's reading of %04X:%04X has B%u down%s", vid, pid, i + 1, hide[i] ? " - hidden from the game" : "");
            seen->down[i] = b[i] != 0;
        }
    BYTE hatOff = 0;
    for (int btn = 0; btn < kJoyBtns; btn++) {
        if (!hide[btn]) continue;
        if (btn < kJoyHat) {
            if (b && UINT32(btn) < nb) b[btn] = false;
        } else {
            hatOff |= BYTE(1 << (btn - kJoyHat));
        }
    }
    if (hatOff && s && ns && UINT32(s[0]) < 9) s[0] = wgi::GameControllerSwitchPosition(kBitsToPos[kPosToBits[s[0]] & ~hatOff]);
    return hr;
}

// GetCurrentReading's place in IRawGameController's vtable: IInspectable's 6, then get_AxisCount, get_ButtonCount,
// get_ForceFeedbackMotors, get_HardwareProductId, get_HardwareVendorId, get_SwitchCount, GetButtonLabel (windows.gaming.input.h)
constexpr int kWgiReadSlot = 13;

// Sends RawGameController's GetCurrentReading itself (the code in Windows.Gaming.Input.dll, not a vtable slot) to
// JoyWgiRead: the Steam overlay hands the game objects with its own copy of the vtable, which a slot patch never
// reaches. false: no controller attached yet to find the function through.
bool JoyBlockInstall()
{
    HSTRING cls = nullptr;
    const wchar_t* name = RuntimeClass_Windows_Gaming_Input_RawGameController;
    WindowsCreateString(name, UINT32(wcslen(name)), &cls);
    wgi::IRawGameControllerStatics* st = nullptr;
    HRESULT hr = RoGetActivationFactory(cls, __uuidof(wgi::IRawGameControllerStatics), reinterpret_cast<void**>(&st));
    WindowsDeleteString(cls);
    if (FAILED(hr)) {
        Log("joystick: Windows.Gaming.Input not available (0x%08lX) - the game will still see the hotkey buttons", hr);
        return true;   // nothing to retry
    }
    ABI::Windows::Foundation::Collections::IVectorView<wgi::RawGameController*>* list = nullptr;
    unsigned count = 0;
    bool found = false;
    if (SUCCEEDED(st->get_RawGameControllers(&list)) && list) {
        list->get_Size(&count);
        for (unsigned i = 0; i < count; i++) {
            wgi::IRawGameController* c = nullptr;
            if (FAILED(list->GetAt(i, &c)) || !c) continue;
            found = true;
            BYTE* fn = static_cast<BYTE*>((*reinterpret_cast<void***>(c))[kWgiReadSlot]);
            HMODULE m = nullptr;
            wchar_t mod[MAX_PATH] = L"?";
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)fn, &m);
            if (m) GetModuleFileNameW(m, mod, MAX_PATH);
            const wchar_t* base = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
            if (!g_wgiOrig && !_wcsicmp(base, L"Windows.Gaming.Input.dll")) {
                if (JoyRedirect(fn, (void*)&JoyWgiRead, (void**)&g_wgiOrig, "RawGameController reading"))
                    Log("joystick: controller readings hooked (RawGameController GetCurrentReading %p) - bound buttons hidden from the game", fn);
            } else if (!g_wgiOrig) {
                Log("joystick: controller reading not hooked - it is in %ls, not Windows.Gaming.Input.dll", base);
            }
            c->Release();
        }
        list->Release();
    }
    st->Release();
    return found;
}

// XInput's button bit for DirectInput's numbering of an Xbox pad: B1-B4 A B X Y, B5 B6 the bumpers, B7 Back,
// B8 Start, B9 B10 the stick clicks; the hat is the d-pad. 0: XInput has no such button.
WORD JoyXInputBit(int btn)
{
    static const WORD kBtn[10] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080};
    static const WORD kHat[4] = {0x0001, 0x0008, 0x0002, 0x0004};   // up right down left
    if (btn >= kJoyHat) return kHat[btn - kJoyHat];
    return btn < 10 ? kBtn[btn] : 0;
}

// xinput_proxy.cpp, on each XInputGetState(Ex) the game makes that succeeded: clear the bound buttons. Every XInput
// pad is filtered (XInput does not say which DirectInput device a user index is).
void JoyXiFilter(DWORD user, void* state)
{
    InterlockedIncrement(&g_xiCalls);
    if (!(g_xiMask | g_xiOpenMask) || !state) return;
    WORD* buttons = reinterpret_cast<WORD*>(static_cast<BYTE*>(state) + 4);   // XINPUT_STATE: dwPacketNumber, then wButtons
    static WORD otherLatch;   // a user index past 4 (cannot happen with XInput's 4 pads)
    WORD mask = JoyXiHide(*buttons, user < 4 ? &g_xiLatch[user] : &otherLatch);
    WORD hit = *buttons & mask;
    if (user < 4) {
        WORD rise = hit & ~g_xiSeen[user];
        g_xiSeen[user] = hit;
        for (int i = 0; i < 16 && rise; i++)
            if ((rise & (1 << i)) && InterlockedIncrement(&g_xiLogs) <= 40)
                Log("joystick: the game's XInput reading of pad %lu has button 0x%04X down - hidden from the game", user + 1, 1 << i);
    }
    *buttons &= WORD(~mask);
}

// The same buttons as Windows.Gaming.Input's GamepadButtons
UINT32 JoyPadBits(WORD xi)
{
    static const WORD kXi[14] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080,
                                 0x0001, 0x0002, 0x0004, 0x0008};
    static const UINT32 kPad[14] = {0x4, 0x8, 0x10, 0x20, 0x400, 0x800, 0x2, 0x1, 0x1000, 0x2000, 0x40, 0x80, 0x100, 0x200};
    UINT32 r = 0;
    for (int i = 0; i < 14; i++)
        if (xi & kXi[i]) r |= kPad[i];
    return r;
}

using PadReadFn = HRESULT(STDMETHODCALLTYPE*)(wgi::IGamepad*, wgi::GamepadReading*);
PadReadFn g_padOrig;              // the real IGamepad::GetCurrentReading
volatile LONG g_padCalls, g_padLogs;
UINT32 g_padSeen;                 // for the log: the hidden buttons down last time (any pad)
constexpr int kPadReadSlot = 8;   // IInspectable's 6, get_Vibration, put_Vibration, GetCurrentReading

HMODULE g_padCallers[4];
HRESULT STDMETHODCALLTYPE JoyPadRead(wgi::IGamepad* self, wgi::GamepadReading* r)
{
    JoyCallerLog("Gamepad reading", _ReturnAddress(), g_padCallers);
    HRESULT hr = g_padOrig(self, r);
    InterlockedIncrement(&g_padCalls);
    if (FAILED(hr) || !r || !(g_xiMask | g_xiOpenMask)) return hr;
    // the menu latch, per pad (a Gamepad's buttons in XInput bits, as JoyXiHide takes them)
    static struct { void* self; WORD latch; } latches[8];
    WORD* latch = &latches[7].latch;
    for (auto& l : latches)
        if (l.self == self || !l.self) {
            l.self = self;
            latch = &l.latch;
            break;
        }
    WORD xi = 0;
    for (int i = 0; i < 16; i++)
        if (JoyPadBits(WORD(1 << i)) & UINT32(r->Buttons)) xi |= WORD(1 << i);
    UINT32 mask = JoyPadBits(JoyXiHide(xi, latch));
    if (!mask) return hr;
    UINT32 hit = UINT32(r->Buttons) & mask, rise = hit & ~g_padSeen;
    g_padSeen = hit;
    for (int i = 0; i < 32 && rise; i++)
        if ((rise & (1u << i)) && InterlockedIncrement(&g_padLogs) <= 40)
            Log("joystick: the game's Gamepad reading has button 0x%04X down - hidden from the game", 1u << i);
    r->Buttons = wgi::GamepadButtons(UINT32(r->Buttons) & ~mask);
    return hr;
}

// Sends Gamepad's GetCurrentReading itself (its code, as with RawGameController) to JoyPadRead. false: no pad attached yet.
bool JoyPadInstall()
{
    HSTRING cls = nullptr;
    const wchar_t* name = RuntimeClass_Windows_Gaming_Input_Gamepad;
    WindowsCreateString(name, UINT32(wcslen(name)), &cls);
    wgi::IGamepadStatics* st = nullptr;
    HRESULT hr = RoGetActivationFactory(cls, __uuidof(wgi::IGamepadStatics), reinterpret_cast<void**>(&st));
    WindowsDeleteString(cls);
    if (FAILED(hr)) return true;   // nothing to retry; the RawGameController side has logged it
    ABI::Windows::Foundation::Collections::IVectorView<wgi::Gamepad*>* list = nullptr;
    unsigned count = 0;
    bool found = false;
    if (SUCCEEDED(st->get_Gamepads(&list)) && list) {
        list->get_Size(&count);
        for (unsigned i = 0; i < count; i++) {
            wgi::IGamepad* p = nullptr;
            if (FAILED(list->GetAt(i, &p)) || !p) continue;
            found = true;
            BYTE* fn = static_cast<BYTE*>((*reinterpret_cast<void***>(p))[kPadReadSlot]);
            HMODULE m = nullptr;
            wchar_t mod[MAX_PATH] = L"?";
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)fn, &m);
            if (m) GetModuleFileNameW(m, mod, MAX_PATH);
            const wchar_t* base = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
            if (g_padOrig) {
            } else if (_wcsicmp(base, L"Windows.Gaming.Input.dll")) {
                Log("joystick: Gamepad reading not hooked - it is in %ls, not Windows.Gaming.Input.dll", base);
            } else if (JoyRedirect(fn, (void*)&JoyPadRead, (void**)&g_padOrig, "Gamepad reading")) {
                Log("joystick: Gamepad readings hooked (GetCurrentReading %p) - bound pad buttons hidden from the game", fn);
            }
            p->Release();
        }
        list->Release();
    }
    st->Release();
    return found;
}

// ---- DirectInput: FH4 reads its wheel this way (its exe imports DINPUT8; FH5 / FH6 use Windows.Gaming.Input). The
// devices' GetDeviceState / GetDeviceData code in dinput8.dll (the same for the A and W interfaces) is sent to ours,
// which clears the hidden buttons and hat directions from the game's own reads, wherever the game's data format puts
// them (DiFormat reads it from the game's SetDataFormat; else the standard DIJOYSTATE / DIJOYSTATE2 layout). Our own
// reads (the joystick thread) pass untouched.
using DiStateFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, void*);
using DiDataFn = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, DIDEVICEOBJECTDATA*, DWORD*, DWORD);
using DiFormatFn = HRESULT(STDMETHODCALLTYPE*)(void*, LPCDIDATAFORMAT);
DiStateFn g_diStateOrig;
DiDataFn g_diDataOrig;
DiFormatFn g_diFormatOrig;
DWORD g_joyThreadId;                  // JoyThread: its DirectInput reads are ours
volatile LONG g_diCalls;
// Per device the game uses: its USB ids, and where its buttons and first POV land in the game's data (from the game's
// own SetDataFormat - FH4 uses a layout of its own - or the standard DIJOYSTATE / DIJOYSTATE2 one when the format
// was set before our hook). logged: a hidden button's press is in the log, once per press.
constexpr DWORD kDiNone = 0xFFFFFFFF;
struct DiDev {
    void* self;
    USHORT vid, pid;
    bool layout;              // btnOfs / povOfs are known
    DWORD btnOfs[128], povOfs;
    LONG told;
    bool logged[128];
};
DiDev g_diDevs[32];

DiDev* DiDevFor(void* self)
{
    for (auto& e : g_diDevs)
        if (e.self == self) return &e;
    for (auto& e : g_diDevs) {
        if (e.self || InterlockedCompareExchangePointer(&e.self, self, nullptr)) continue;
        // its USB ids: guidProduct, as in JoyOpen (the A and W structs differ in size: try W, then A)
        GUID prod{};
        DIDEVICEINSTANCEW w{};
        w.dwSize = sizeof(w);
        DIDEVICEINSTANCEA a{};
        a.dwSize = sizeof(a);
        if (SUCCEEDED(static_cast<IDirectInputDevice8W*>(self)->GetDeviceInfo(&w))) prod = w.guidProduct;
        else if (SUCCEEDED(static_cast<IDirectInputDevice8A*>(self)->GetDeviceInfo(&a))) prod = a.guidProduct;
        static const BYTE kPidVid[8] = {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'};
        if (!memcmp(prod.Data4, kPidVid, 8)) e.vid = LOWORD(prod.Data1), e.pid = HIWORD(prod.Data1);
        return &e;
    }
    return nullptr;
}

// The standard layouts: buttons from byte 48, the first POV at 32
bool DiStandardLayout(DiDev* dev, DWORD size)
{
    if (size == 52) {   // FH4's own format (from its SetDataFormat, 2026-12-17: 37 objects - 4 axes, 32 buttons from byte 16,
        // the POV at 48): known without the SetDataFormat hook, which the Steam overlay's wrapped devices do not allow
        for (int i = 0; i < 128; i++) dev->btnOfs[i] = i < 32 ? DWORD(16 + i) : kDiNone;
        dev->povOfs = 48;
        dev->layout = true;
        return true;
    }
    if (size != sizeof(DIJOYSTATE) && size != sizeof(DIJOYSTATE2)) return false;
    int nb = size == sizeof(DIJOYSTATE) ? 32 : 128;
    for (int i = 0; i < 128; i++) dev->btnOfs[i] = i < nb ? DWORD(48 + i) : kDiNone;
    dev->povOfs = 32;
    dev->layout = true;
    return true;
}

// hat direction bits (1 up, 2 right, 4 down, 8 left) <-> a POV value (hundredths of a degree; 0xFFFF in the low word = centred)
BYTE DiPovBits(DWORD pov)
{
    if (LOWORD(pov) == 0xFFFF) return 0;
    BYTE bits = 0;
    for (int d = 0; d < 4; d++) {   // a diagonal presses both neighbours, as in JoyPoll
        int diff = abs(int(pov % 36000) - d * 9000);
        if (diff > 18000) diff = 36000 - diff;
        if (diff < 6750) bits |= BYTE(1 << d);
    }
    return bits;
}
DWORD DiBitsPov(BYTE bits)
{
    static const DWORD kPov[16] = {0xFFFFFFFF, 0, 9000, 4500, 18000, 0xFFFFFFFF, 13500, 0xFFFFFFFF,
                                   27000, 31500, 0xFFFFFFFF, 0xFFFFFFFF, 22500, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF};
    return kPov[bits & 15];
}

// One press or release of button / hat direction btn: hide it? A hidden press stays hidden through its release (the
// latch), so the game never sees half of one, and a polled state that repeats the press keeps it hidden.
bool DiHideEvent(USHORT vid, USHORT pid, int btn, bool pressed)
{
    WgiSeen* seen = nullptr;
    for (auto& w : g_wgiSeen)
        if (!seen && ((w.vid == vid && w.pid == pid) || (!w.vid && !w.pid))) seen = &w;
    if (!seen || btn < 0 || btn >= kJoyBtns) return false;
    seen->vid = vid, seen->pid = pid;
    if (!pressed) {
        bool was = seen->latch[btn];
        seen->latch[btn] = false;
        return was;
    }
    bool hide = seen->latch[btn];
    LONG n = g_blockN;
    for (LONG i = 0; i < n && !hide; i++) {
        const JoyBlock& k = g_blocks[i];
        if (k.vid == vid && k.pid == pid && k.btn == btn) hide = !k.openOnly || JoyMenuOpenForGame();
    }
    seen->latch[btn] = hide;
    return hide;
}

// something of this controller is hidden from the game at all (else its reads pass with no more work)
bool DiAnyBlock(USHORT vid, USHORT pid)
{
    LONG n = g_blockN;
    for (LONG i = 0; i < n; i++)
        if (g_blocks[i].vid == vid && g_blocks[i].pid == pid) return true;
    return false;
}

// A device of the game's that something is hidden from, with its layout known (the first time: the log says how it
// is read, or why it cannot be filtered)
DiDev* DiGameDev(void* self, DWORD stateSize, const char* how)
{
    DiDev* dev = DiDevFor(self);
    if (!dev || (!dev->vid && !dev->pid) || !DiAnyBlock(dev->vid, dev->pid)) return nullptr;
    if (!dev->layout && stateSize) DiStandardLayout(dev, stateSize);
    if (!InterlockedExchange(&dev->told, 1)) {
        if (dev->layout)
            Log("joystick: the game reads %04X:%04X through DirectInput (%s) - bound buttons hidden there", dev->vid, dev->pid, how);
        else
            Log("joystick: the game reads %04X:%04X through DirectInput (%s) in a layout set before our hook - not filtered",
                dev->vid, dev->pid, how);
    }
    return dev->layout ? dev : nullptr;
}

HRESULT STDMETHODCALLTYPE DiState(void* self, DWORD cb, void* data)
{
    HRESULT hr = g_diStateOrig(self, cb, data);
    if (FAILED(hr) || !data || !g_blockN || GetCurrentThreadId() == g_joyThreadId) return hr;
    DiDev* dev = DiGameDev(self, cb, "its state");
    if (!dev) return hr;
    InterlockedIncrement(&g_diCalls);
    BYTE* d = static_cast<BYTE*>(data);
    // the same decision as a buffered press each time: what is down now and hidden, and the latch for when it is let go
    for (int i = 0; i < 128; i++) {
        DWORD o = dev->btnOfs[i];
        if (o == kDiNone || o >= cb) continue;
        bool down = (d[o] & 0x80) != 0, hidden = DiHideEvent(dev->vid, dev->pid, i, down);
        if (down && hidden && !dev->logged[i] && InterlockedIncrement(&g_wgiLogs) <= 40)
            Log("joystick: the game's DirectInput reading of %04X:%04X has B%d down - hidden from the game", dev->vid, dev->pid, i + 1);
        dev->logged[i] = down && hidden;
        if (hidden) d[o] = 0;
    }
    if (dev->povOfs != kDiNone && dev->povOfs + 4 <= cb) {
        DWORD* pov = reinterpret_cast<DWORD*>(d + dev->povOfs);
        BYTE hat = DiPovBits(*pov), hatOff = 0;
        for (int k = 0; k < 4; k++)
            if (DiHideEvent(dev->vid, dev->pid, kJoyHat + k, (hat & (1 << k)) != 0)) hatOff |= BYTE(1 << k);
        if (hat & hatOff) *pov = DiBitsPov(BYTE(hat & ~hatOff));
    }
    return hr;
}

HRESULT STDMETHODCALLTYPE DiData(void* self, DWORD cbObj, DIDEVICEOBJECTDATA* rgdod, DWORD* inOut, DWORD flags)
{
    HRESULT hr = g_diDataOrig(self, cbObj, rgdod, inOut, flags);
    if (FAILED(hr) || !rgdod || !inOut || !*inOut || (flags & DIGDD_PEEK) || !g_blockN || GetCurrentThreadId() == g_joyThreadId ||
        cbObj < 2 * sizeof(DWORD))
        return hr;
    DiDev* dev = DiGameDev(self, 0, "buffered");
    if (!dev) return hr;
    InterlockedIncrement(&g_diCalls);
    BYTE* base = reinterpret_cast<BYTE*>(rgdod);
    DWORD kept = 0;
    for (DWORD e = 0; e < *inOut; e++) {   // every event is dwOfs, dwData first, whatever its size
        DIDEVICEOBJECTDATA* ev = reinterpret_cast<DIDEVICEOBJECTDATA*>(base + size_t(e) * cbObj);
        bool drop = false;
        if (ev->dwOfs == dev->povOfs) {   // the first POV: hidden directions taken out of it
            BYTE hat = DiPovBits(ev->dwData), hatOff = 0;
            for (int k = 0; k < 4; k++)
                if (DiHideEvent(dev->vid, dev->pid, kJoyHat + k, (hat & (1 << k)) != 0)) hatOff |= BYTE(1 << k);
            if (hat & hatOff) ev->dwData = DiBitsPov(BYTE(hat & ~hatOff));
        } else {
            for (int i = 0; i < 128; i++)
                if (dev->btnOfs[i] == ev->dwOfs) {
                    drop = DiHideEvent(dev->vid, dev->pid, i, (ev->dwData & 0x80) != 0);
                    break;
                }
        }
        if (drop) continue;
        if (kept != e) memmove(base + size_t(kept) * cbObj, ev, cbObj);
        kept++;
    }
    *inOut = kept;
    return hr;
}

// The game's data format for a device: where button n (DirectInput's instance n, our B<n+1>) and the first POV land.
// Objects asking for "any instance" take the next one in order, as DirectInput hands them out.
HRESULT STDMETHODCALLTYPE DiFormat(void* self, LPCDIDATAFORMAT f)
{
    HRESULT hr = g_diFormatOrig(self, f);
    if (FAILED(hr) || !f || !f->rgodf || GetCurrentThreadId() == g_joyThreadId) return hr;
    DiDev* dev = DiDevFor(self);
    if (!dev) return hr;
    DWORD btnOfs[128], povOfs = kDiNone;
    for (auto& o : btnOfs) o = kDiNone;
    int next = 0, buttons = 0;
    for (DWORD i = 0; i < f->dwNumObjs; i++) {
        const DIOBJECTDATAFORMAT& o = f->rgodf[i];
        bool any = (o.dwType & DIDFT_INSTANCEMASK) == DIDFT_ANYINSTANCE;
        if (o.dwType & DIDFT_BUTTON) {
            int n = any ? next++ : int(DIDFT_GETINSTANCE(o.dwType));
            if (!any && n >= next) next = n + 1;
            if (n >= 0 && n < 128) btnOfs[n] = o.dwOfs, buttons++;
        } else if ((o.dwType & DIDFT_POV) && povOfs == kDiNone) {
            povOfs = o.dwOfs;
        }
    }
    memcpy(dev->btnOfs, btnOfs, sizeof(btnOfs));
    dev->povOfs = povOfs;
    dev->layout = true;
    if (dev->vid || dev->pid)
        Log("joystick: the game's DirectInput format for %04X:%04X: %lu bytes, %lu objects, %d buttons (B1 at byte %ld), POV at %ld",
            dev->vid, dev->pid, f->dwDataSize, f->dwNumObjs, buttons, btnOfs[0] == kDiNone ? -1L : long(btnOfs[0]),
            povOfs == kDiNone ? -1L : long(povOfs));
    return hr;
}

// the game's exe imports dll (by name, any case)
bool JoyExeImports(const char* dll)
{
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++)
        if (!_stricmp(reinterpret_cast<char*>(base + imp->Name), dll)) return true;
    return false;
}

// JoyThread, once at the start: the DirectInput read functions to ours, in a game that uses DirectInput
void JoyDiInstall(IDirectInput8W* di)
{
    if (!di || !JoyExeImports("DINPUT8.dll")) return;
    IDirectInputDevice8W* kb = nullptr;   // any device shows the functions (one implementation for every kind)
    if (FAILED(di->CreateDevice(GUID_SysKeyboard, &kb, nullptr)) || !kb) return;
    void** vt = *reinterpret_cast<void***>(kb);
    // (2026-12-17, GrayHorizon's FH4 with the Steam overlay: GameOverlayRenderer64 wraps DirectInput - every object, a
    // DirectInput object from dinput8's class factory too - and the keyboard device's functions were its forwarding
    // stubs: SetDataFormat could not be redirected, the game's wheel reads never came through ours, and its presses
    // reached the game with the menu open. The real device functions, which every wrapper ends in, are found in
    // dinput8.dll's own device vtable: the one table of 30-40 pointers, all into its code, in its data (.data on Windows 11)
    // (checked in the running game: one such table, its SetDataFormat / GetDeviceState / GetDeviceData untouched).)
    HMODULE di8 = GetModuleHandleW(L"dinput8.dll");
    auto inDi8 = [&](void* f) {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)f, &m);
        return m && m == di8;
    };
    if (di8 && !(inDi8(vt[9]) && inDi8(vt[10]) && inDi8(vt[11]))) {
        HMODULE wm = nullptr;
        wchar_t wn[MAX_PATH] = L"?";
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)vt[11], &wm);
        if (wm) GetModuleFileNameW(wm, wn, MAX_PATH);
        const wchar_t* wb = wcsrchr(wn, L'\\') ? wcsrchr(wn, L'\\') + 1 : wn;
        BYTE* base = reinterpret_cast<BYTE*>(di8);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
        WORD nsec = nt->FileHeader.NumberOfSections;
        auto inCode = [&](ULONG_PTR v) {
            for (WORD i = 0; i < nsec; i++)
                if ((sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) && v >= ULONG_PTR(base) + sec[i].VirtualAddress &&
                    v < ULONG_PTR(base) + sec[i].VirtualAddress + sec[i].Misc.VirtualSize)
                    return true;
            return false;
        };
        void** found = nullptr;
        void** cand[8] = {};
        int tables = 0;
        for (WORD i = 0; i < nsec; i++) {
            const IMAGE_SECTION_HEADER& h = sec[i];
            if ((h.Characteristics & IMAGE_SCN_MEM_EXECUTE) || !(h.Characteristics & IMAGE_SCN_MEM_READ)) continue;   // (.data too: Windows 11's dinput8 keeps it there)
            auto* q = reinterpret_cast<ULONG_PTR*>(base + h.VirtualAddress);
            size_t n = h.Misc.VirtualSize / sizeof(ULONG_PTR);
            for (size_t k = 0; k < n;) {
                size_t run = 0;
                while (k + run < n && run < 64 && inCode(q[k + run])) run++;
                if (run >= 30 && run <= 40 && tables < 8) cand[tables++] = reinterpret_cast<void**>(q + k);
                k += run ? run : 1;
            }
        }
        // the device's: the A and W vtables, two tables sharing their SetDataFormat / GetDeviceState / GetDeviceData
        // (Windows 11's dinput8: the device's A and W vtables, in .data)
        int pairs = 0;
        for (int i = 0; i < tables; i++)
            for (int j = i + 1; j < tables; j++)
                if (cand[i][9] == cand[j][9] && cand[i][10] == cand[j][10] && cand[i][11] == cand[j][11] &&
                    cand[i][9] != cand[i][10] && cand[i][10] != cand[i][11] && cand[i][9] != cand[i][11] && (!found || found[9] != cand[i][9]))
                    found = cand[i], pairs++;
        // (one table alone: the other one's entries replaced by another hook - 2026-12-17, ReShade had put its own
        // GetDeviceState / GetDeviceData into the W vtable, so only the A one was a whole run of dinput8 code; the two
        // share these three functions, and a hook on them runs behind ReShade's)
        if (!pairs && tables == 1) {
            void** t = cand[0];
            if (t[9] != t[10] && t[10] != t[11] && t[9] != t[11]) found = t, pairs = 1;
        }
        if (pairs == 1) {
            vt = found;
            Log("joystick: DirectInput devices come wrapped by %ls - dinput8.dll's own device functions hooked (its vtable at "
                "+0x%llX)", wb, (unsigned long long)(reinterpret_cast<BYTE*>(found) - base));
        } else {
            Log("joystick: DirectInput devices come wrapped by %ls, and dinput8.dll's device vtable was not found (%d "
                "tables, %d A/W pairs) - the wrapper's functions hooked", wb, tables, pairs);
        }
    }
    int n = JoyRedirect(static_cast<BYTE*>(vt[11]), (void*)&DiFormat, (void**)&g_diFormatOrig, "DirectInput SetDataFormat") +
            JoyRedirect(static_cast<BYTE*>(vt[9]), (void*)&DiState, (void**)&g_diStateOrig, "DirectInput GetDeviceState") +
            JoyRedirect(static_cast<BYTE*>(vt[10]), (void*)&DiData, (void**)&g_diDataOrig, "DirectInput GetDeviceData");
    kb->Release();
    Log("joystick: the game uses DirectInput - its device reads go through ours (%d of 3)", n);
}

// The system xinput1_4.dll, which something in the game loads by itself (FH6 Steam asks our xinput1_3 proxy only at
// start; the system xinput1_3 is only a shim over xinput1_4). Its GetState / GetStateEx / GetKeystroke are pointed at
// ours, which call the real code through a trampoline and clear the bound buttons. Not on Game Pass, where the game's
// xinput1_4 is our proxy already.
using XiStateFn = DWORD(WINAPI*)(DWORD, void*);
using XiKeyFn = DWORD(WINAPI*)(DWORD, DWORD, void*);
XiStateFn g_xi14State, g_xi14StateEx;   // trampolines: the real functions
XiKeyFn g_xi14Key;
volatile LONG g_xi14Calls;
HMODULE g_xi14Callers[4];               // for the log: the modules seen calling
bool JoyXiKeyHidden(WORD vk);

void JoyXi14Caller(void* ret)   // the log: each module that reads xinput1_4, once
{
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)ret, &m);
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        if (g_xi14Callers[i] == m) return;
        if (!g_xi14Callers[i] && slot < 0) slot = i;
    }
    if (slot < 0 || InterlockedCompareExchangePointer((void**)&g_xi14Callers[slot], m, nullptr)) return;
    wchar_t mod[MAX_PATH] = L"?";
    if (m) GetModuleFileNameW(m, mod, MAX_PATH);
    const wchar_t* base = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
    Log("joystick: xinput1_4 is read by %ls (+0x%llX)", base, (unsigned long long)((BYTE*)ret - (BYTE*)m));
}

DWORD WINAPI JoyXi14State(DWORD i, void* s)
{
    JoyXi14Caller(_ReturnAddress());
    InterlockedIncrement(&g_xi14Calls);
    DWORD r = g_xi14State(i, s);
    if (r == ERROR_SUCCESS) JoyXiFilter(i, s);
    return r;
}

DWORD WINAPI JoyXi14StateEx(DWORD i, void* s)
{
    JoyXi14Caller(_ReturnAddress());
    InterlockedIncrement(&g_xi14Calls);
    DWORD r = g_xi14StateEx(i, s);
    if (r == ERROR_SUCCESS) JoyXiFilter(i, s);
    return r;
}

DWORD WINAPI JoyXi14Key(DWORD i, DWORD res, void* k)
{
    for (int n = 0; n < 32; n++) {
        DWORD r = g_xi14Key(i, res, k);
        if (r != ERROR_SUCCESS || !k || !JoyXiKeyHidden(*static_cast<WORD*>(k))) return r;
    }
    return ERROR_EMPTY;
}

// Length of a function-entry instruction the trampoline may copy (none of these is rip-relative); 0: not one of them.
int JoyInsnLen(const BYTE* c)
{
    if (c[0] >= 0x50 && c[0] <= 0x57) return 1;                                                 // push reg
    if ((c[0] == 0x40 || c[0] == 0x41) && c[1] >= 0x50 && c[1] <= 0x57) return 2;               // push r8-r15
    if ((c[0] == 0x48 || c[0] == 0x4C) && c[1] == 0x89 && (c[2] & 0xC7) == 0x44 && c[3] == 0x24) return 5;   // mov [rsp+d8], reg
    if ((c[0] == 0x48 || c[0] == 0x4C) && c[1] == 0x89 && (c[2] & 0xC0) == 0x40 && (c[2] & 7) != 4) return 4;   // mov [reg+d8], reg
    if (c[0] == 0x48 && c[1] == 0x83 && c[2] == 0xEC) return 4;                                  // sub rsp, imm8
    if ((c[0] & 0xF8) == 0x48 && (c[1] == 0x8B || c[1] == 0x89) && (c[2] & 0xC0) == 0xC0) return 3;   // mov reg, reg
    if ((c[0] & 0xF8) == 0x48 && (c[1] == 0x8B || c[1] == 0x89) && (c[2] & 0xC0) == 0 && (c[2] & 7) != 4 && (c[2] & 7) != 5)
        return 3;   // mov reg, [reg] (no SIB, not rip-relative)
    return 0;
}

// 14 bytes of code within a jump's reach (+-2 GB) of `by` (not named "near": windows.h defines that to nothing):
// "jmp [rip+0]" to `to`
BYTE* JoyStubNear(BYTE* by, void* to)
{
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity, base = uintptr_t(by) & ~(gran - 1);
    for (uintptr_t d = gran; d < 0x70000000; d += gran)
        for (int side = 0; side < 2; side++) {
            uintptr_t at = side ? base + d : base - d;
            if (!side && d > base) continue;
            BYTE* s = static_cast<BYTE*>(VirtualAlloc((void*)at, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
            if (!s) continue;
            s[0] = 0xFF;
            s[1] = 0x25;
            memset(s + 2, 0, 4);
            memcpy(s + 6, &to, 8);
            FlushInstructionCache(GetCurrentProcess(), s, 14);
            return s;
        }
    return nullptr;
}

// Another hook got there first (the Steam overlay hooks xinput1_4 with "jmp rel32"): only its target changes, to a stub
// that jumps to ours, and ours calls its hook - which still calls the real code. One atomic 8-byte write, and the bytes
// after the jump stay as they were, so if it ever puts its 5 original bytes back the function is whole again.
bool JoyRedirectHooked(BYTE* p, void* to, void** orig, const char* what)
{
    BYTE* target = p + 5 + *reinterpret_cast<INT32*>(p + 1);
    BYTE* stub = JoyStubNear(p, to);
    INT64 rel = stub ? INT64(stub - (p + 5)) : 0;
    if (!stub || rel != INT64(INT32(rel))) {
        Log("joystick: %s not redirected (no memory near it)", what);
        return false;
    }
    BYTE* who = target;   // for the log: hooks usually land on a stub that jumps on to their module
    if (who[0] == 0xFF && who[1] == 0x25) who = *reinterpret_cast<BYTE**>(who + 6 + *reinterpret_cast<INT32*>(who + 2));
    else if (who[0] == 0xE9) who = who + 5 + *reinterpret_cast<INT32*>(who + 1);
    HMODULE m = nullptr;
    wchar_t mod[MAX_PATH] = L"?";
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)who, &m);
    if (m) GetModuleFileNameW(m, mod, MAX_PATH);
    const wchar_t* base = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
    *orig = target;
    DWORD old;
    if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    BYTE nb[8];
    memcpy(nb, p, 8);
    INT32 r32 = INT32(rel);
    memcpy(nb + 1, &r32, 4);
    LONG64 v;
    memcpy(&v, nb, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(p), v);
    VirtualProtect(p, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 8);
    Log("joystick: %s was already hooked by %ls - ours now runs in front of it", what, base);
    return true;
}

// Sends a system DLL function to ours, and *orig to a trampoline running its real code: the address goes in the padding
// just before it, then one atomic 8-byte write turns its start into "jmp [that address]", so a call already inside never
// sees half a patch.
bool JoyRedirect(BYTE* p, void* to, void** orig, const char* what)
{
    if (!p) return false;
    if (p[0] == 0xE9 && !(uintptr_t(p) & 7)) return JoyRedirectHooked(p, to, orig, what);
    bool room = !(uintptr_t(p) & 7);
    for (int i = 1; i <= 8 && room; i++) room = p[-i] == 0xCC || p[-i] == 0x90;
    int n = 0;
    while (n < 8) {
        int len = JoyInsnLen(p + n);
        if (!len) break;
        n += len;
    }
    if (!room || n < 8) {
        Log("joystick: %s not redirected (%s, starts %02X %02X %02X %02X)", what,
            room ? "an entry this mod does not know - another hook?" : "no room", p[0], p[1], p[2], p[3]);
        return false;
    }
    BYTE* t = static_cast<BYTE*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return false;
    memcpy(t, p, n);   // the whole instructions the patch covers, then jmp [rip+0] back to the rest
    t[n] = 0xFF;
    t[n + 1] = 0x25;
    memset(t + n + 2, 0, 4);
    BYTE* back = p + n;
    memcpy(t + n + 6, &back, 8);
    FlushInstructionCache(GetCurrentProcess(), t, 64);
    *orig = t;
    DWORD old;
    if (!VirtualProtect(p - 8, 16, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<void**>(p - 8) = to;
    BYTE nb[8];
    memcpy(nb, p, 8);
    nb[0] = 0xFF;   // jmp qword ptr [rip - 14]: rip is p + 6, the address at p - 8
    nb[1] = 0x25;
    INT32 disp = -14;
    memcpy(nb + 2, &disp, 4);
    LONG64 v;
    memcpy(&v, nb, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(p), v);
    VirtualProtect(p - 8, 16, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p - 8, 16);
    return true;
}

// true: done (redirected, or nothing to do); false: xinput1_4 is not loaded yet
bool JoyXi14Install()
{
    HMODULE me = nullptr;
    wchar_t self[MAX_PATH] = L"", path[MAX_PATH];
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&JoyXi14Install, &me);
    GetModuleFileNameW(me, self, MAX_PATH);
    const wchar_t* base = wcsrchr(self, L'\\') ? wcsrchr(self, L'\\') + 1 : self;
    if (!_wcsicmp(base, L"xinput1_4.dll")) return true;   // Game Pass: the game's xinput1_4 is us
    GetSystemDirectoryW(path, MAX_PATH);
    lstrcatW(path, L"\\xinput1_4.dll");
    HMODULE x14 = GetModuleHandleW(path);
    if (!x14) return false;
    int n = JoyRedirect((BYTE*)GetProcAddress(x14, "XInputGetState"), (void*)&JoyXi14State, (void**)&g_xi14State, "xinput1_4 GetState") +
            JoyRedirect((BYTE*)GetProcAddress(x14, MAKEINTRESOURCEA(100)), (void*)&JoyXi14StateEx, (void**)&g_xi14StateEx, "xinput1_4 GetStateEx") +
            JoyRedirect((BYTE*)GetProcAddress(x14, "XInputGetKeystroke"), (void*)&JoyXi14Key, (void**)&g_xi14Key, "xinput1_4 GetKeystroke");
    Log("joystick: the game's xinput1_4 reads redirected (%d of 3) - bound pad buttons hidden there too", n);
    return true;
}

// xinput_proxy.cpp: XInputGetKeystroke's VK_PAD_* is a bound button
bool JoyXiKeyHidden(WORD vk)
{
    static const WORD kVk[14][2] = {{0x5800, 0x1000}, {0x5801, 0x2000}, {0x5802, 0x4000}, {0x5803, 0x8000}, {0x5804, 0x0200},
                                    {0x5805, 0x0100}, {0x5810, 0x0001}, {0x5811, 0x0002}, {0x5812, 0x0004}, {0x5813, 0x0008},
                                    {0x5814, 0x0010}, {0x5815, 0x0020}, {0x5816, 0x0040}, {0x5817, 0x0080}};
    WORD mask = WORD(g_xiMask) | (JoyMenuOpenForGame() ? WORD(g_xiOpenMask) : 0);
    for (auto& k : kVk)
        if (k[0] == vk) return (mask & k[1]) != 0;
    return false;
}

struct JoyDev {
    IDirectInputDevice8W* d;
    GUID inst;
    USHORT vid, pid;             // USB ids, 0 when DirectInput does not give them
    std::string name, low;       // UTF-8; low = lower case
    bool xinput;                 // an Xbox-style pad (XInput reads it too)
#ifdef GH_JOY_WGI
    wgi::IRawGameController* rc;    // read through Windows.Gaming.Input instead (d is null): JoyOpenWgi
    wgi::IGamepad* pad;             // an Xbox pad: its Gamepad
    IUnknown* id;                   // the controller's identity, to tell when it is gone
    std::vector<boolean> btns;      // reading buffers, sized as the controller reports
    std::vector<wgi::GameControllerSwitchPosition> sws;
    std::vector<DOUBLE> axes;
#endif
    bool down[kJoyBtns];
    ULONGLONG repeat[kJoyBtns];  // a held step button (seat, sharpening) steps again at this time; 0 = not
    int heldAct[kJoyBtns];       // action + 1 this button's press was held for (GH_JOY_HELD); 0 = none
};
IDirectInput8W* g_di;
std::vector<JoyDev> g_joyDevs;
HWND g_joyWnd;

// A binding's device is any controller whose name contains it - or, for the name "XInput", any Xbox-style pad
// (whatever Windows calls it: "Controller (XBOX 360 For Windows)", "Xbox Wireless Controller" ...).
bool JoyIsXInputName(const JoyBind& b) { return b.dev == "xinput"; }
// A controller's name (lower case) matches a binding's device name: contains it - or, where Windows.Gaming.Input names
// the controllers (FH3), contains each of its words: DirectInput's "FANATEC Wheel" is "Fanatec ClubSport Wheel V2.5" there.
bool JoyNameMatch(const std::string& low, const std::string& dev)
{
    if (low.find(dev) != std::string::npos) return true;
#ifdef GH_JOY_WGI
    size_t i = 0;
    bool any = false;
    while (i < dev.size()) {
        size_t e = dev.find(' ', i);
        if (e == std::string::npos) e = dev.size();
        if (e > i) {
            if (low.find(dev.substr(i, e - i)) == std::string::npos) return false;
            any = true;
        }
        i = e + 1;
    }
    return any;
#else
    return false;
#endif
}
bool JoyDevMatch(const JoyDev& j, const JoyBind& b)
{
    return JoyIsXInputName(b) ? j.xinput : JoyNameMatch(j.low, b.dev);
}

// The action a controller button does. While the menu is open its controls come first; otherwise the other hotkeys.
int JoyAction(const JoyDev& j, int btn)
{
    int nav = -1, pad = -1, other = -1;
    for (int a = 0; a < HK_COUNT; a++)
        for (auto& b : g_joy[a])
            if (b.btn == btn && JoyDevMatch(j, b)) {
                if (GH_MENU_NAV(a)) {
                    if (nav < 0) nav = a;
                } else if (GH_PAD_MODE_ACT(a)) {
                    if (pad < 0) pad = a;
                } else if (other < 0) {
                    other = a;
                }
            }
    if (nav >= 0 && GH_MENU_OPEN()) return nav;
    if (pad >= 0 && GH_PAD_ACTIVE()) return pad;   // the wheel pad's controls while its modes are up
    if (other >= 0) return other;
    return nav >= 0 ? nav : pad;
}

// a device some binding names by name is not open (the "XInput" bindings are looked for apart: JoyThread)
bool JoyMissing()
{
    for (int a = 0; a < HK_COUNT; a++)
        for (auto& b : g_joy[a]) {
            if (JoyIsXInputName(b)) continue;
            bool have = false;
            for (auto& j : g_joyDevs) have = have || JoyDevMatch(j, b);
            if (!have) return true;
        }
    return false;
}

bool JoyAnyXInputName()
{
    for (int a = 0; a < HK_COUNT; a++)
        for (auto& b : g_joy[a])
            if (JoyIsXInputName(b)) return true;
    return false;
}

bool JoyHaveXInputPad()
{
    for (auto& j : g_joyDevs)
        if (j.xinput) return true;
    return false;
}

BOOL CALLBACK JoyEnum(LPCDIDEVICEINSTANCEW di, LPVOID ctx)
{
    static_cast<std::vector<DIDEVICEINSTANCEW>*>(ctx)->push_back(*di);
    return DIENUM_CONTINUE;
}

void JoyHideAdd(const JoyDev& j);

// Opens the attached controllers a binding names that are not open yet.
void JoyOpen(bool first)
{
    std::vector<DIDEVICEINSTANCEW> list;
    g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, JoyEnum, &list, DIEDFL_ATTACHEDONLY);
    for (auto& i : list) {
        bool open = false;
        for (auto& j : g_joyDevs) open = open || IsEqualGUID(j.inst, i.guidInstance);
        if (open) continue;
        char n[MAX_PATH * 3];
        WideCharToMultiByte(CP_UTF8, 0, i.tszProductName, -1, n, sizeof(n), nullptr, nullptr);
        JoyDev j = {};
        j.inst = i.guidInstance;
        j.name = n;
        j.low = JoyLower(n);
        bool byName = false;   // a binding names it; or "XInput" bindings exist and it may be such a pad (seen once open)
        for (int a = 0; a < HK_COUNT && !byName; a++)
            for (auto& b : g_joy[a]) byName = byName || (!JoyIsXInputName(b) && j.low.find(b.dev) != std::string::npos);
        bool maybe = byName || JoyAnyXInputName();
        if (!maybe) {
            if (first) Log("joystick: '%s' attached", n);
            continue;
        }
        DIPROPDWORD buf = {{sizeof(DIPROPDWORD), sizeof(DIPROPHEADER), 0, DIPH_DEVICE}, 128};
        if (FAILED(g_di->CreateDevice(i.guidInstance, &j.d, nullptr))) continue;
        // an XInput pad: its device path has "IG_" (how Microsoft tells them apart from other HID controllers)
        DIPROPGUIDANDPATH gp = {{sizeof(DIPROPGUIDANDPATH), sizeof(DIPROPHEADER), 0, DIPH_DEVICE}};
        j.xinput = SUCCEEDED(j.d->GetProperty(DIPROP_GUIDANDPATH, &gp.diph)) && (wcsstr(gp.wszPath, L"IG_") || wcsstr(gp.wszPath, L"ig_"));
        bool wanted = byName || (j.xinput && JoyAnyXInputName());
        if (first) Log("joystick: '%s' attached%s", n, wanted ? " - has hotkeys" : "");
        if (!wanted) {
            j.d->Release();
            continue;
        }
        HRESULT hr;
        if (FAILED(hr = j.d->SetDataFormat(&g_joyFormat)) ||
            FAILED(hr = j.d->SetCooperativeLevel(g_joyWnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE)) ||
            FAILED(hr = j.d->SetProperty(DIPROP_BUFFERSIZE, &buf.diph))) {
            Log("joystick: '%s' could not be set up (0x%08lX)", n, hr);
            j.d->Release();
            continue;
        }
        j.d->Acquire();
        // a HID device's guidProduct is {PID|VID-0000-0000-0000-"PIDVID"}: the ids the game's RawGameController reports
        static const BYTE kPidVid[8] = {0, 0, 'P', 'I', 'D', 'V', 'I', 'D'};
        if (!memcmp(i.guidProduct.Data4, kPidVid, 8)) {
            j.vid = LOWORD(i.guidProduct.Data1);
            j.pid = HIWORD(i.guidProduct.Data1);
        }
        g_joyDevs.push_back(j);
        Log("joystick: '%s' opened for hotkeys (USB %04X:%04X%s)", n, j.vid, j.pid, j.xinput ? ", XInput pad" : "");
        JoyHideAdd(j);
    }
}

// What of an opened controller to hide from the game: per binding, always (joy_block, the menu button) or while the
// menu is open.
void JoyHideAdd(const JoyDev& j)
{
    const char* n = j.name.c_str();
    {
        WORD alwaysBits = 0, openBits = 0;
        bool anyHide = false;
        for (int a = 0; a < HK_COUNT; a++)
            for (auto& b : g_joy[a])
                if (JoyDevMatch(j, b) && JoyHideMode(a)) {
                    anyHide = true;
                    if (JoyHideMode(a) == 1) alwaysBits |= JoyXInputBit(b.btn);
                    else if (JoyHideMode(a) == 2) openBits |= JoyXInputBit(b.btn);   // (3, the wheel pad's: not on pads)
                }
        if (!anyHide) return;
        if (j.xinput) {
            InterlockedOr(&g_xiMask, alwaysBits);
            InterlockedOr(&g_xiOpenMask, openBits);
        }
        if (!j.vid && !j.pid) {
            Log("joystick: '%s' has no USB ids - the game will still see its hotkey buttons", n);
            return;
        }
        for (int a = 0; a < HK_COUNT; a++)
            for (auto& b : g_joy[a]) {
                int mode = JoyHideMode(a);
                if (!mode || !JoyDevMatch(j, b)) continue;
                bool have = false;
                for (LONG k = 0; k < g_blockN; k++)
                    have = have || (g_blocks[k].vid == j.vid && g_blocks[k].pid == j.pid && g_blocks[k].btn == b.btn &&
                                    g_blocks[k].openOnly == (mode >= 2) && g_blocks[k].padMode == (mode == 3));
                if (have || g_blockN >= 64) continue;
                g_blocks[g_blockN] = {j.vid, j.pid, b.btn, mode >= 2, mode == 3};
                InterlockedIncrement(&g_blockN);   // the entry first, then the count the game's thread reads
            }
    }
}

std::string JoyBtnName(int btn)
{
    static const char* kHat[4] = {"HatUp", "HatRight", "HatDown", "HatLeft"};
    return btn >= kJoyHat ? kHat[btn - kJoyHat] : "B" + std::to_string(btn + 1);
}

void JoyEdge(JoyDev& j, int btn, bool down, ULONGLONG now)
{
    if (down == j.down[btn]) return;
    j.down[btn] = down;
    j.repeat[btn] = 0;
    if (!down) {   // the held-state action its press went to lets go (whatever the button does now)
        if (j.heldAct[btn]) GH_JOY_HELD(j.heldAct[btn] - 1, false);
        j.heldAct[btn] = 0;
        return;
    }
    int act = JoyAction(j, btn);
    if (act >= 0) {
        j.heldAct[btn] = act + 1;
        GH_JOY_HELD(act, true);
    }
    bool focused = act >= 0 && GH_JOY_FOCUSED();
#ifdef GH_JOY_WGI
    if (!focused && InterlockedIncrement(&g_joyLogs) <= 40)
        Log("joystick: '%s' %s pressed - %s", j.name.c_str(), JoyBtnName(btn).c_str(),
            act < 0 ? "no hotkey on it" : "FH3 is not the focus, ignored");
#endif
    if (!focused) return;
    if (InterlockedIncrement(&g_joyLogs) <= 40)
        Log("joystick: '%s' %s pressed -> %ls", j.name.c_str(), JoyBtnName(btn).c_str(), kHotDefs[act].key);
    HotFire(act);
    if (HotStep(act, true)) j.repeat[btn] = now + 500;   // held: steps again, like a key's auto-repeat
}

// false: the device is gone (unplugged)
bool JoyPoll(JoyDev& j, ULONGLONG now)
{
    DIDEVICEOBJECTDATA ev[128];
    DWORD n = 128;
    HRESULT hr = j.d->GetDeviceData(sizeof(DIDEVICEOBJECTDATA), ev, &n, 0);
    if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) {
        hr = j.d->Acquire();
        if (hr == DIERR_UNPLUGGED) return false;
        return true;
    }
    if (hr == DIERR_UNPLUGGED) return false;
    if (FAILED(hr)) return true;
    for (DWORD e = 0; e < n; e++) {
        DWORD ofs = ev[e].dwOfs;
        if (ofs >= offsetof(JoyData, btn) && ofs < offsetof(JoyData, btn) + 128) {
            JoyEdge(j, int(ofs - offsetof(JoyData, btn)), (ev[e].dwData & 0x80) != 0, now);
        } else if (ofs == offsetof(JoyData, pov)) {
            DWORD pov = ev[e].dwData;
            bool centred = LOWORD(pov) == 0xFFFF;
            for (int d = 0; d < 4; d++) {   // diagonals press both neighbours
                int diff = abs(int(pov % 36000) - d * 9000);
                if (diff > 18000) diff = 36000 - diff;
                JoyEdge(j, kJoyHat + d, !centred && diff < 6750, now);
            }
        }
    }
    for (int b = 0; b < kJoyBtns; b++)
        if (j.repeat[b] && now >= j.repeat[b]) {
            int act = JoyAction(j, b);
            if (act >= 0 && GH_JOY_FOCUSED()) HotStep(act, false);
            j.repeat[b] = now + GH_JOY_REPEAT_MS;
        }
    return true;
}

#ifdef GH_JOY_WGI
// ---- FH3 (a UWP app): DirectInput finds no controllers inside the AppContainer, so the bound controllers are read the
// way the game reads them, through Windows.Gaming.Input: RawGameController for wheels / button boxes (button n is the
// reading's button n-1, as DirectInput counts them; the first switch is the hat) and Gamepad for Xbox pads (the
// "XInput" bindings, DirectInput's numbering: JoyXInputBit). Read through the real GetCurrentReading (g_wgiOrig /
// g_padOrig once the hiding hooks are in), so a button hidden from the game still reaches the mod.
void* JoyFactory(const wchar_t* name, REFIID iid)
{
    HSTRING cls = nullptr;
    void* f = nullptr;
    WindowsCreateString(name, UINT32(wcslen(name)), &cls);
    HRESULT hr = RoGetActivationFactory(cls, iid, &f);
    WindowsDeleteString(cls);
    if (FAILED(hr)) Log("joystick: %ls not available (0x%08lX)", name, hr);
    return SUCCEEDED(hr) ? f : nullptr;
}

std::string JoyHstr(HSTRING h)
{
    UINT32 n = 0;
    const wchar_t* w = WindowsGetStringRawBuffer(h, &n);
    char u[MAX_PATH * 3] = "";
    if (w && n) WideCharToMultiByte(CP_UTF8, 0, w, int(n), u, sizeof(u) - 1, nullptr, nullptr);
    return u;
}

// The attached controllers: opens those a binding names that are not open yet, and drops the ones gone.
void JoyOpenWgi(bool first)
{
    static auto rs = static_cast<wgi::IRawGameControllerStatics*>(
        JoyFactory(RuntimeClass_Windows_Gaming_Input_RawGameController, __uuidof(wgi::IRawGameControllerStatics)));
    static auto gs2 = static_cast<wgi::IGamepadStatics2*>(
        JoyFactory(RuntimeClass_Windows_Gaming_Input_Gamepad, __uuidof(wgi::IGamepadStatics2)));
    if (!rs) return;
    ABI::Windows::Foundation::Collections::IVectorView<wgi::RawGameController*>* list = nullptr;
    if (FAILED(rs->get_RawGameControllers(&list)) || !list) return;
    unsigned count = 0;
    list->get_Size(&count);
    std::vector<IUnknown*> now;   // identities of the attached ones (WGI keeps one object per controller)
    static std::vector<IUnknown*> told;   // logged once each (weak: only compared)
    if (first) Log("joystick: Windows.Gaming.Input lists %u controller(s)", count);
    for (unsigned i = 0; i < count; i++) {
        wgi::IRawGameController* c = nullptr;
        IUnknown* id = nullptr;
        if (FAILED(list->GetAt(i, &c)) || !c) continue;
        c->QueryInterface(IID_PPV_ARGS(&id));
        now.push_back(id);
        bool open = false;
        for (auto& j : g_joyDevs) open = open || j.id == id;
        if (open) {
            c->Release();
            continue;
        }
        std::string n;
        wgi::IRawGameController2* c2 = nullptr;
        if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c2))) && c2) {
            HSTRING h = nullptr;
            if (SUCCEEDED(c2->get_DisplayName(&h)) && h) n = JoyHstr(h), WindowsDeleteString(h);
            c2->Release();
        }
        wgi::IGamepad* pad = nullptr;   // an Xbox pad: read as a Gamepad
        wgi::IGameController* gc = nullptr;
        if (gs2 && SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&gc))) && gc) {
            gs2->FromGameController(gc, &pad);
            gc->Release();
        }
        if (n.empty()) n = pad ? "Xbox controller" : "game controller";
        JoyDev j = {};
        j.name = n;
        j.low = JoyLower(n);
        j.xinput = pad != nullptr;
        c->get_HardwareVendorId(&j.vid);
        c->get_HardwareProductId(&j.pid);
        bool byName = false;
        for (int a = 0; a < HK_COUNT && !byName; a++)
            for (auto& b : g_joy[a]) byName = byName || (!JoyIsXInputName(b) && JoyNameMatch(j.low, b.dev));
        bool wanted = byName || (j.xinput && JoyAnyXInputName());
        if (std::find(told.begin(), told.end(), id) == told.end()) {
            told.push_back(id);
            Log("joystick: '%s' attached (USB %04X:%04X%s)%s", n.c_str(), j.vid, j.pid, j.xinput ? ", Xbox pad" : "",
                wanted ? " - has hotkeys" : "");
        }
        if (!wanted) {
            if (pad) pad->Release();
            c->Release();
            continue;
        }
        INT32 nb = 0, ns = 0, na = 0;
        c->get_ButtonCount(&nb);
        c->get_SwitchCount(&ns);
        c->get_AxisCount(&na);
        j.rc = c;   // keeps the reference
        j.pad = pad;
        j.id = id;
        id->AddRef();
        j.btns.resize(size_t(nb > 0 ? nb : 0));
        j.sws.resize(size_t(ns > 0 ? ns : 0));
        j.axes.resize(size_t(na > 0 ? na : 0));
        g_joyDevs.push_back(j);
        Log("joystick: '%s' opened for hotkeys through Windows.Gaming.Input (%d buttons, %d hats%s)", n.c_str(), nb, ns,
            pad ? ", read as an Xbox pad" : "");
        JoyHideAdd(g_joyDevs.back());
    }
    list->Release();
    for (size_t i = 0; i < g_joyDevs.size();) {
        JoyDev& j = g_joyDevs[i];
        if (std::find(now.begin(), now.end(), j.id) != now.end()) {
            i++;
            continue;
        }
        Log("joystick: '%s' unplugged", j.name.c_str());
        if (j.pad) j.pad->Release();
        j.rc->Release();
        j.id->Release();
        g_joyDevs.erase(g_joyDevs.begin() + i);
    }
    for (auto* id : now)
        if (id) id->Release();
}

void JoyPollWgi(JoyDev& j, ULONGLONG now)
{
    if (j.pad) {
        wgi::GamepadReading r = {};
        if (SUCCEEDED(g_padOrig ? g_padOrig(j.pad, &r) : j.pad->GetCurrentReading(&r)))
            for (int b = 0; b < kJoyBtns; b++)
                if (WORD xi = JoyXInputBit(b)) JoyEdge(j, b, (UINT32(r.Buttons) & JoyPadBits(xi)) != 0, now);
    } else {
        UINT64 ts = 0;
        boolean* b = j.btns.empty() ? nullptr : j.btns.data();
        wgi::GameControllerSwitchPosition* s = j.sws.empty() ? nullptr : j.sws.data();
        DOUBLE* a = j.axes.empty() ? nullptr : j.axes.data();
        UINT32 nb = UINT32(j.btns.size()), ns = UINT32(j.sws.size()), na = UINT32(j.axes.size());
        HRESULT hr = g_wgiOrig ? g_wgiOrig(j.rc, nb, b, ns, s, na, a, &ts) : j.rc->GetCurrentReading(nb, b, ns, s, na, a, &ts);
        if (SUCCEEDED(hr)) {
            for (UINT32 i = 0; i < nb && i < 128; i++) JoyEdge(j, int(i), b[i] != 0, now);
            BYTE hat = ns && UINT32(s[0]) < 9 ? kPosToBits[s[0]] : 0;
            for (int d = 0; d < 4; d++) JoyEdge(j, kJoyHat + d, (hat & (1 << d)) != 0, now);
        }
    }
    for (int b = 0; b < kJoyBtns; b++)
        if (j.repeat[b] && now >= j.repeat[b]) {
            int act = JoyAction(j, b);
            if (act >= 0 && GH_JOY_FOCUSED()) HotStep(act, false);
            j.repeat[b] = now + GH_JOY_REPEAT_MS;
        }
}
#endif

#ifdef GH_JOY_WGI
// ---- FH3 reads its wheel as a Windows.Gaming.Input RacingWheel (2026-10-28: RacingWheel only, 0 RawGameController
// reads), whose buttons are flags the device's mapping makes of the raw ones (Button1-16, the paddles, the gears, the
// d-pad from the hat) - not the numbers the hotkeys use. So each game reading is put beside a raw reading of the same
// wheel taken at the same moment, and for every raw button the flags it can be are narrowed down: a flag down while the
// button is down stays a candidate, one down while it is up is not its. A bound button that is down then has its flags
// cleared (the first press may clear a few more held at the same moment, until the next reading tells them apart); the hat's directions are the
// d-pad flags directly.
using WheelReadFn = HRESULT(STDMETHODCALLTYPE*)(wgi::IRacingWheel*, wgi::RacingWheelReading*);
WheelReadFn g_wheelOrig;          // trampoline: the real IRacingWheel::GetCurrentReading
volatile LONG g_wheelCalls, g_wheelLogs;
constexpr int kWheelReadSlot = 13;   // IInspectable's 6, 6 getters, GetButtonLabel, GetCurrentReading
struct WheelSeen {
    wgi::IRacingWheel* w;            // the game's object (compared only)
    wgi::IRawGameController* rc;     // the same wheel, raw; null: not one we can read
    USHORT vid, pid;
    std::vector<boolean> b;
    std::vector<wgi::GameControllerSwitchPosition> s;
    std::vector<DOUBLE> a;
    UINT32 cand[128];                // per raw button: the flags it can still be
    bool known[128];                 // cand has been set (all flags at first)
    bool latch[kJoyBtns];
    UINT32 hidLast;                  // for the log
};
WheelSeen g_wheels[4];
HMODULE g_wheelCallers[4];

WheelSeen* WheelFor(wgi::IRacingWheel* self)
{
    for (auto& w : g_wheels)
        if (w.w == self) return &w;
    WheelSeen* ws = nullptr;
    for (auto& w : g_wheels)
        if (!ws && !w.w) ws = &w;
    if (!ws) return nullptr;
    ws->w = self;
    static auto rs = static_cast<wgi::IRawGameControllerStatics*>(
        JoyFactory(RuntimeClass_Windows_Gaming_Input_RawGameController, __uuidof(wgi::IRawGameControllerStatics)));
    wgi::IGameController* gc = nullptr;
    if (rs && SUCCEEDED(self->QueryInterface(IID_PPV_ARGS(&gc))) && gc) {
        rs->FromGameController(gc, &ws->rc);
        gc->Release();
    }
    if (ws->rc) {
        INT32 nb = 0, ns = 0, na = 0;
        ws->rc->get_HardwareVendorId(&ws->vid);
        ws->rc->get_HardwareProductId(&ws->pid);
        ws->rc->get_ButtonCount(&nb);
        ws->rc->get_SwitchCount(&ns);
        ws->rc->get_AxisCount(&na);
        ws->b.resize(size_t(nb > 0 ? nb : 0));
        ws->s.resize(size_t(ns > 0 ? ns : 0));
        ws->a.resize(size_t(na > 0 ? na : 0));
    }
    Log("joystick: the game reads a racing wheel (USB %04X:%04X, %zu buttons)%s", ws->vid, ws->pid, ws->b.size(),
        ws->rc ? "" : " - no raw reading of it, its hotkey buttons are not hidden");
    return ws;
}

HRESULT JoyWheelHide(wgi::IRacingWheel* self, wgi::RacingWheelReading* r)
{
    HRESULT hr = g_wheelOrig(self, r);
    InterlockedIncrement(&g_wheelCalls);
    LONG n = g_blockN;
    if (FAILED(hr) || !r || !n) return hr;
    WheelSeen* ws = WheelFor(self);
    if (!ws || !ws->rc) return hr;
    bool any = false;
    for (LONG i = 0; i < n && !any; i++) any = g_blocks[i].vid == ws->vid && g_blocks[i].pid == ws->pid;
    if (!any) return hr;
    UINT64 ts = 0;
    UINT32 nb = UINT32(ws->b.size()), ns = UINT32(ws->s.size()), na = UINT32(ws->a.size());
    boolean* b = nb ? ws->b.data() : nullptr;
    wgi::GameControllerSwitchPosition* sw = ns ? ws->s.data() : nullptr;
    DOUBLE* ax = na ? ws->a.data() : nullptr;
    if (FAILED(g_wgiOrig ? g_wgiOrig(ws->rc, nb, b, ns, sw, na, ax, &ts) : ws->rc->GetCurrentReading(nb, b, ns, sw, na, ax, &ts)))
        return hr;
    const UINT32 kDpad = 0x4 | 0x8 | 0x10 | 0x20;
    UINT32 flags = UINT32(r->Buttons), learn = flags & ~kDpad;
    for (UINT32 k = 0; k < nb && k < 128; k++) {
        if (!ws->known[k]) ws->cand[k] = ~0u, ws->known[k] = true;
        ws->cand[k] &= b[k] ? learn : ~learn;
    }
    bool open = JoyMenuOpenForGame();
    BYTE hatNow = ns && UINT32(sw[0]) < 9 ? kPosToBits[sw[0]] : 0;
    bool hide[kJoyBtns] = {};
    bool latchNext[kJoyBtns] = {};
    for (LONG i = 0; i < n; i++) {
        const JoyBlock& k = g_blocks[i];
        if (k.vid != ws->vid || k.pid != ws->pid || k.btn < 0 || k.btn >= kJoyBtns) continue;
        bool down = k.btn < kJoyHat ? b && UINT32(k.btn) < nb && b[k.btn] : (hatNow & (1 << (k.btn - kJoyHat))) != 0;
        if (!k.openOnly) {
            hide[k.btn] = true;
        } else if ((k.padMode ? GH_PAD_ACTIVE() : open) || ws->latch[k.btn]) {
            hide[k.btn] = true;
            latchNext[k.btn] = down;
        }
    }
    memcpy(ws->latch, latchNext, sizeof(latchNext));
    static const UINT32 kHatFlag[4] = {0x4, 0x20, 0x8, 0x10};   // up right down left: DPadUp / Right / Down / Left
    UINT32 off = 0;
    for (int btn = 0; btn < kJoyBtns; btn++) {
        if (!hide[btn]) continue;
        if (btn >= kJoyHat) off |= kHatFlag[btn - kJoyHat];
        else if (UINT32(btn) < nb && b[btn]) off |= ws->cand[btn] & flags;
    }
    off &= flags;
    if (off && off != ws->hidLast && InterlockedIncrement(&g_wheelLogs) <= 40)
        Log("joystick: the game's racing wheel reading has flags 0x%X down - hidden from the game", off);
    ws->hidLast = off;
    r->Buttons = wgi::RacingWheelButtons(flags & ~off);
    return hr;
}

HRESULT STDMETHODCALLTYPE JoyWheelRead(wgi::IRacingWheel* self, wgi::RacingWheelReading* r)
{
    if (GH_PAD_OWN()) return g_wheelOrig(self, r);
    JoyCallerLog("RacingWheel reading", _ReturnAddress(), g_wheelCallers);
    HRESULT hr = JoyWheelHide(self, r);
    if (SUCCEEDED(hr) && r) GH_PAD_WHEEL(self, r);
    return hr;
}

// Sends RacingWheel's GetCurrentReading itself to JoyWheelRead, as with the Gamepad. false: no wheel attached yet.
bool JoyWheelInstall()
{
    static auto st = static_cast<wgi::IRacingWheelStatics*>(
        JoyFactory(RuntimeClass_Windows_Gaming_Input_RacingWheel, __uuidof(wgi::IRacingWheelStatics)));
    if (!st) return true;
    ABI::Windows::Foundation::Collections::IVectorView<wgi::RacingWheel*>* list = nullptr;
    unsigned count = 0;
    bool found = false;
    if (SUCCEEDED(st->get_RacingWheels(&list)) && list) {
        list->get_Size(&count);
        for (unsigned i = 0; i < count && !found; i++) {
            wgi::IRacingWheel* w = nullptr;
            if (FAILED(list->GetAt(i, &w)) || !w) continue;
            found = true;
            BYTE* fn = static_cast<BYTE*>((*reinterpret_cast<void***>(w))[kWheelReadSlot]);
            HMODULE m = nullptr;
            wchar_t mod[MAX_PATH] = L"?";
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)fn, &m);
            if (m) GetModuleFileNameW(m, mod, MAX_PATH);
            const wchar_t* base = wcsrchr(mod, L'\\') ? wcsrchr(mod, L'\\') + 1 : mod;
            if (_wcsicmp(base, L"Windows.Gaming.Input.dll"))
                Log("joystick: RacingWheel reading not hooked - it is in %ls, not Windows.Gaming.Input.dll", base);
            else if (JoyRedirect(fn, (void*)&JoyWheelRead, (void**)&g_wheelOrig, "RacingWheel reading"))
                Log("joystick: RacingWheel readings hooked (GetCurrentReading %p) - bound wheel buttons hidden from the game", fn);
            w->Release();
        }
        list->Release();
    }
    return found;
}
#endif

// an import of the exe pointed at `to` (the old target returned; null: not imported) - camhook's Bink hook
void* JoyIatHook(const char* dll, const char* name, void* to)
{
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), dll) || !imp->OriginalFirstThunk) continue;
        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            if (strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData)->Name, name)) continue;
            void* old = reinterpret_cast<void*>(addrs->u1.Function);
            DWORD prot;
            if (!VirtualProtect(&addrs->u1.Function, sizeof(void*), PAGE_READWRITE, &prot)) return nullptr;
            InterlockedExchangePointer(reinterpret_cast<void**>(&addrs->u1.Function), to);
            VirtualProtect(&addrs->u1.Function, sizeof(void*), prot, &prot);
            return old;
        }
    }
    return nullptr;
}

// ---- where do the game's XInput calls go? FH6 Steam asked our proxy twice at start and then never again, while still
// reading its pads: the Steam overlay may re-point the exe's XINPUT1_3 imports (by ordinal) or patch our exports once it
// loads. JoyXiWatch logs where each one leads, a few times; with joy_block on it also puts ours back in front.
std::string JoyWhere(void* p)   // "gameoverlayrenderer64.dll+0x1234" ("jmp ->" when it starts with a jump)
{
    if (!p) return "(none)";
    BYTE* b = static_cast<BYTE*>(p);
    std::string pre;
    if (b[0] == 0xE9) {
        b = b + 5 + *reinterpret_cast<INT32*>(b + 1);
        pre = "jmp -> ";
    } else if (b[0] == 0xFF && b[1] == 0x25) {
        b = *reinterpret_cast<BYTE**>(b + 6 + *reinterpret_cast<INT32*>(b + 2));
        pre = "jmp -> ";
    }
    if (!pre.empty() && (b[0] == 0xFF && b[1] == 0x25))   // a stub: one more hop
        b = *reinterpret_cast<BYTE**>(b + 6 + *reinterpret_cast<INT32*>(b + 2));
    HMODULE m = nullptr;
    wchar_t mod[MAX_PATH] = L"(no module)";
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)b, &m);
    if (m) GetModuleFileNameW(m, mod, MAX_PATH);
    char u[MAX_PATH * 3], out[MAX_PATH * 3 + 48];
    WideCharToMultiByte(CP_UTF8, 0, mod, -1, u, sizeof(u), nullptr, nullptr);
    sprintf_s(out, "%s%s+0x%llX", pre.c_str(), u, (unsigned long long)(b - (BYTE*)m));
    return out;
}

// The exe's import slot for dll!ordinal (nullptr: not imported that way)
void** JoyIatSlotOrd(const char* dll, WORD ord)
{
    BYTE* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++) {
        if (_stricmp(reinterpret_cast<char*>(base + imp->Name), dll) || !imp->OriginalFirstThunk) continue;
        auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
        auto addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++)
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal) && IMAGE_ORDINAL(names->u1.Ordinal) == ord)
                return reinterpret_cast<void**>(&addrs->u1.Function);
    }
    return nullptr;
}

XiStateFn g_chainState, g_chainStateEx;   // what the game's import led to before ours went back in front
DWORD WINAPI JoyChainState(DWORD i, void* s)
{
    DWORD r = g_chainState(i, s);
    if (r == ERROR_SUCCESS) JoyXiFilter(i, s);
    return r;
}
DWORD WINAPI JoyChainStateEx(DWORD i, void* s)
{
    DWORD r = g_chainStateEx(i, s);
    if (r == ERROR_SUCCESS) JoyXiFilter(i, s);
    return r;
}

XiStateFn g_chainOurs;   // our own GetState export was patched with a jump: where that jump went
DWORD WINAPI JoyChainOurs(DWORD i, void* s)
{
    DWORD r = g_chainOurs(i, s);
    if (r == ERROR_SUCCESS) JoyXiFilter(i, s);
    return r;
}

void JoyXiWatch(int secs)
{
    HMODULE me = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&JoyXiWatch, &me);
    void* ours = GetProcAddress(me, "XInputGetState");
    void* oursEx = GetProcAddress(me, MAKEINTRESOURCEA(100));
    wchar_t self[MAX_PATH] = L"";
    GetModuleFileNameW(me, self, MAX_PATH);
    const wchar_t* base = wcsrchr(self, L'\\') ? wcsrchr(self, L'\\') + 1 : self;
    char dll[64];
    WideCharToMultiByte(CP_ACP, 0, base, -1, dll, sizeof(dll), nullptr, nullptr);   // XINPUT1_3.dll, or xinput1_4.dll on Game Pass
    void** slot = JoyIatSlotOrd(dll, 2);
    void** slotEx = JoyIatSlotOrd(dll, 100);
    void* now = slot ? *slot : nullptr;
    void* nowEx = slotEx ? *slotEx : nullptr;
    Log("joystick: XInput at %d s - the game's import of GetState leads to %s (%s), GetStateEx %s; our GetState starts %s", secs,
        JoyWhere(now).c_str(), !slot ? "not imported by ordinal" : now == ours ? "ours" : now == (void*)&JoyChainState ? "ours, in front again" : "NOT ours",
        slotEx ? JoyWhere(nowEx).c_str() : "not imported", JoyWhere(ours).c_str());
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    lstrcatW(path, L"\\xinput1_3.dll");
    if (HMODULE s13 = GetModuleHandleW(path))
        Log("joystick: XInput at %d s - the system xinput1_3 GetState starts %s", secs, JoyWhere(GetProcAddress(s13, "XInputGetState")).c_str());
    // joy_block: something else in the import slot -> ours in front of it, calling it
    if (!(g_xiMask | g_xiOpenMask) || !JoyHooksWanted()) return;
    DWORD old;
    if (slot && now != ours && now != (void*)&JoyChainState && VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        g_chainState = reinterpret_cast<XiStateFn>(now);
        InterlockedExchangePointer(slot, (void*)&JoyChainState);
        VirtualProtect(slot, sizeof(void*), old, &old);
        Log("joystick: the game's GetState import was re-pointed - ours is in front of it again");
    }
    if (slotEx && nowEx != oursEx && nowEx != (void*)&JoyChainStateEx && VirtualProtect(slotEx, sizeof(void*), PAGE_READWRITE, &old)) {
        g_chainStateEx = reinterpret_cast<XiStateFn>(nowEx);
        InterlockedExchangePointer(slotEx, (void*)&JoyChainStateEx);
        VirtualProtect(slotEx, sizeof(void*), old, &old);
        Log("joystick: the game's GetStateEx import was re-pointed - ours is in front of it again");
    }
    if (!g_chainOurs && ours && static_cast<BYTE*>(ours)[0] == 0xE9 &&
        JoyRedirect(static_cast<BYTE*>(ours), (void*)&JoyChainOurs, (void**)&g_chainOurs, "our XInputGetState export"))
        Log("joystick: our GetState export had been patched - ours is in front of that again");
}

bool JoyHooksWanted()
{
    if (g_xiMask) return true;
    for (LONG i = 0; i < g_blockN; i++)
        if (!g_blocks[i].openOnly) return true;
    return GH_MENU_USED() && (g_xiOpenMask || g_blockN);
}

DWORD WINAPI JoyThread(LPVOID)
{
    g_joyThreadId = GetCurrentThreadId();   // the DirectInput hooks pass this thread's reads untouched
    // DirectInput wants a top-level window of this process; a hidden one of our own, which this thread
    // pumps so a broadcast message never waits on it.
    g_joyWnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
#ifdef GH_JOY_WGI
    RoInitialize(RO_INIT_MULTITHREADED);
    JoyOpenWgi(true);
    ULONGLONG lastWgi = GetTickCount64();
    if (false)
#endif
    if (!g_joyWnd ||
        FAILED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr))) {
        Log("joystick: DirectInput not available - joystick hotkeys off");
        return 0;
    }
#ifndef GH_JOY_WGI
    JoyMakeFormat();
    JoyOpen(true);
    JoyDiInstall(g_di);
#endif   // a game that reads controllers through DirectInput (FH4): before it opens its devices
    RoInitialize(RO_INIT_MULTITHREADED);   // for Windows.Gaming.Input
    ULONGLONG lastEnum = GetTickCount64(), lastHook = 0, started = lastEnum, lastPad = 0, lastXi14 = 0;
    bool told = false, hookDone = false, padDone = false, xi14Done = false, countsTold = false;
    for (;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 8, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        ULONGLONG now = GetTickCount64();
#ifdef GH_JOY_WGI
        for (auto& j : g_joyDevs) JoyPollWgi(j, now);
        if (now - lastWgi >= 3000) {   // plugged in / unplugged (the list is kept by Windows: cheap to ask)
            lastWgi = now;
            JoyOpenWgi(false);
            if (!told && JoyMissing()) {
                Log("joystick: a controller a hotkey names is not attached - looking for it every 3 s");
                told = true;
            }
        }
        if (false)
#endif
        for (size_t i = 0; i < g_joyDevs.size();) {
            if (JoyPoll(g_joyDevs[i], now)) {
                i++;
                continue;
            }
            Log("joystick: '%s' unplugged", g_joyDevs[i].name.c_str());
            g_joyDevs[i].d->Unacquire();
            g_joyDevs[i].d->Release();
            g_joyDevs.erase(g_joyDevs.begin() + i);
        }
        // a named controller not (yet) attached: look again every 10 s (finding the devices is slow)
        if (!g_di) {
        } else if (now - lastEnum >= 10000 && (JoyMissing() || (JoyAnyXInputName() && !JoyHaveXInputPad()))) {
            lastEnum = now;
            if (!told && JoyMissing()) {
                Log("joystick: a controller a hotkey names is not attached - looking for it every 10 s");
                told = true;
            }
            JoyOpen(false);
        }
        // hide the bound buttons from the game; Windows fills the controller list a moment after the first ask
        if (g_blockN && JoyHooksWanted() && !hookDone && now - lastHook >= 2000) {
            lastHook = now;
            hookDone = JoyBlockInstall();
        }
#ifdef GH_JOY_WGI
        static bool wheelDone;
        static ULONGLONG lastWheel;
        if (((g_blockN && JoyHooksWanted()) || GH_PAD_HOOK()) && !wheelDone && now - lastWheel >= 2000) {
            lastWheel = now;
            wheelDone = JoyWheelInstall();
        }
#endif
        if ((g_xiMask | g_xiOpenMask) && JoyHooksWanted() && !padDone && now - lastPad >= 2000) {
            lastPad = now;
            padDone = JoyPadInstall();
        }
        if ((g_xiMask | g_xiOpenMask) && JoyHooksWanted() && !xi14Done && now - lastXi14 >= 2000) {
            lastXi14 = now;
            xi14Done = JoyXi14Install();
        }
        static bool menuSeen;   // the menu's first opening: its hooks go in now, and in front of Steam's (JoyXiWatch)
        if (GH_MENU_USED() && !menuSeen) {
            menuSeen = true;
            JoyXiWatch(int((now - started) / 1000));
        }
        static const int kWatchAt[6] = {1, 15, 30, 60, 120, 300};
        static int watchNext;
        if (watchNext < 6 && now - started >= ULONGLONG(kWatchAt[watchNext]) * 1000) JoyXiWatch(kWatchAt[watchNext++]);
        // the counts once the game is surely running (its input starts well after launch: 0 at 20 s even when it works)
        if (g_blockN && !countsTold && now - started >= 180000) {
            countsTold = true;
            Log("joystick: reads by the game in its first 3 minutes: RawGameController %ld, Gamepad %ld, XInput %ld, xinput1_4 %ld",
                g_wgiCalls, g_padCalls, g_xiCalls, g_xi14Calls);
#ifdef GH_JOY_WGI
            Log("joystick: ... RacingWheel %ld", g_wheelCalls);
#endif
            // FH6 on Steam gets its pads through the Steam overlay's own controller layer (even with Steam Input
            // disabled): it never asks Windows, so nothing here can hide a pad button. Game Pass is not affected.
            if ((g_xiMask | g_xiOpenMask) && !g_padCalls && g_xiCalls + g_xi14Calls < 10 && GetModuleHandleW(L"steamclient64.dll"))
                Log("joystick: the game is not reading its pads from Windows - on Steam they reach it through Steam's own "
                    "controller layer, which the mod cannot filter, so the game sees the pad hotkey buttons too");
        }
    }
}

// After LoadHotkeys: the thread, once, if any hotkey is a joystick button.
void JoyStart(const wchar_t* ini)
{
    static bool started;
    g_joyBlockOn = GetPrivateProfileIntW(L"settings", L"joy_block", 0, ini) != 0;   // off for now (2026-10-20): not ready
    bool any = GH_PAD_HOOK();   // the wheel pad (no binding needed)
    for (int a = 0; a < HK_COUNT; a++) any = any || !g_joy[a].empty();
    if (!any || started) return;
    started = true;
    Log("config: joystick hotkey buttons %s (joy_block=%d)", g_joyBlockOn ? "hidden from the game" : "seen by the game too - not hidden",
        g_joyBlockOn ? 1 : 0);
    CloseHandle(CreateThread(nullptr, 0, JoyThread, nullptr, 0, nullptr));
}
