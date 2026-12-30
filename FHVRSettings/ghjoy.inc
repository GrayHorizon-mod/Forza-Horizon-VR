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

#define DIRECTINPUT_VERSION 0x0800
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
#ifndef GH_MENU_NAV
#define GH_MENU_NAV(a) false     // a control that only does something while the menu is open
#endif

struct JoyBlock { USHORT vid, pid; int btn; bool openOnly; };   // openOnly: a menu control, hidden while the menu is open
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
    if (SUCCEEDED(hr) && SUCCEEDED(self->get_HardwareVendorId(&vid)) && SUCCEEDED(self->get_HardwareProductId(&pid))) {
        // (2026-11-22) each controller the game reads, once - FH5 Game Pass lost the wheel with the mod on
        static volatile LONG seenIds[16];
        LONG id = (LONG(vid) << 16) | pid;
        bool known = false;
        for (auto& k : seenIds) {
            if (k == id) { known = true; break; }
            if (!k && !InterlockedCompareExchange(&k, id, 0)) break;
        }
        if (!known) Log("joystick: the game reads controller %04X:%04X (%u buttons, %u axes)", vid, pid, nb, na);
    }
    if (FAILED(hr) || !n || !vid) return hr;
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
    bool down[kJoyBtns];
    ULONGLONG repeat[kJoyBtns];  // a held step button (seat, sharpening) steps again at this time; 0 = not
};
IDirectInput8W* g_di;
std::vector<JoyDev> g_joyDevs;
HWND g_joyWnd;

// A binding's device is any controller whose name contains it - or, for the name "XInput", any Xbox-style pad
// (whatever Windows calls it: "Controller (XBOX 360 For Windows)", "Xbox Wireless Controller" ...).
bool JoyIsXInputName(const JoyBind& b) { return b.dev == "xinput"; }
bool JoyDevMatch(const JoyDev& j, const JoyBind& b)
{
    return JoyIsXInputName(b) ? j.xinput : j.low.find(b.dev) != std::string::npos;
}

// The action a controller button does. While the menu is open its controls come first; otherwise the other hotkeys.
int JoyAction(const JoyDev& j, int btn)
{
    int nav = -1, other = -1;
    for (int a = 0; a < HK_COUNT; a++)
        for (auto& b : g_joy[a])
            if (b.btn == btn && JoyDevMatch(j, b)) {
                if (GH_MENU_NAV(a)) {
                    if (nav < 0) nav = a;
                } else if (other < 0) {
                    other = a;
                }
            }
    if (nav >= 0 && (GH_MENU_OPEN() || other < 0)) return nav;
    return other;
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
        // what of it to hide from the game: per binding, always (joy_block, the menu button) or while the menu is open
        WORD alwaysBits = 0, openBits = 0;
        bool anyHide = false;
        for (int a = 0; a < HK_COUNT; a++)
            for (auto& b : g_joy[a])
                if (JoyDevMatch(j, b) && JoyHideMode(a)) {
                    anyHide = true;
                    if (JoyHideMode(a) == 1) alwaysBits |= JoyXInputBit(b.btn);
                    else openBits |= JoyXInputBit(b.btn);
                }
        if (!anyHide) continue;
        if (j.xinput) {
            InterlockedOr(&g_xiMask, alwaysBits);
            InterlockedOr(&g_xiOpenMask, openBits);
        }
        if (!j.vid && !j.pid) {
            Log("joystick: '%s' has no USB ids - the game will still see its hotkey buttons", n);
            continue;
        }
        for (int a = 0; a < HK_COUNT; a++)
            for (auto& b : g_joy[a]) {
                int mode = JoyHideMode(a);
                if (!mode || !JoyDevMatch(j, b)) continue;
                bool have = false;
                for (LONG k = 0; k < g_blockN; k++)
                    have = have || (g_blocks[k].vid == j.vid && g_blocks[k].pid == j.pid && g_blocks[k].btn == b.btn &&
                                    g_blocks[k].openOnly == (mode == 2));
                if (have || g_blockN >= 64) continue;
                g_blocks[g_blockN] = {j.vid, j.pid, b.btn, mode == 2};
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
    if (!down) return;
    int act = JoyAction(j, btn);
    if (act < 0 || !GH_JOY_FOCUSED()) return;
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
            j.repeat[b] = now + 33;
        }
    return true;
}

// ---- diagnostics ([settings] joy_diag=1; off by default): how does a game read its controllers? Written when FH6
// Steam read its pads through none of the paths above (it gets them through the Steam overlay's controller layer).
// Logs the devices the game opens itself and what it does with them (the exe imports CreateFile / DeviceIoControl /
// ReadFile), every driver call in the process with the modules that made it, Raw Input registrations and input DLLs.
bool g_joyDiag;
using CreateFileWFn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileAFn = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFile2Fn = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, LPCREATEFILE2_EXTENDED_PARAMETERS);
using DevIoFn = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using ReadFileFn = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
CreateFileWFn g_diagCfW;
CreateFileAFn g_diagCfA;
CreateFile2Fn g_diagCf2;
DevIoFn g_diagDevIo;
ReadFileFn g_diagRead;
struct DiagDev { HANDLE h; wchar_t path[200]; volatile LONG ioctls, reads; DWORD codes[8]; volatile LONG nCodes; };
DiagDev g_diagDevs[32];
volatile LONG g_diagDevN, g_diagLogs, g_diagOtherIo;
DWORD g_diagOtherCodes[16];
volatile LONG g_diagOtherN;

bool DiagLogOk() { return InterlockedIncrement(&g_diagLogs) <= 80; }

void DiagOpened(HANDLE h, const wchar_t* path)
{
    if (h == INVALID_HANDLE_VALUE || !path || !(path[0] == L'\\' && path[1] == L'\\' && (path[2] == L'?' || path[2] == L'.'))) return;
    LONG i = InterlockedIncrement(&g_diagDevN) - 1;
    if (i >= 32) return;
    g_diagDevs[i].h = h;
    lstrcpynW(g_diagDevs[i].path, path, 200);
    if (DiagLogOk()) Log("joy diag: the game opened device %ls (handle %p)", path, h);
}

DiagDev* DiagFind(HANDLE h)
{
    LONG n = g_diagDevN < 32 ? g_diagDevN : 32;
    for (LONG i = 0; i < n; i++)
        if (g_diagDevs[i].h == h) return &g_diagDevs[i];
    return nullptr;
}

HANDLE WINAPI DiagCfW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t)
{
    HANDLE h = g_diagCfW(p, a, s, sa, c, f, t);
    DiagOpened(h, p);
    return h;
}

HANDLE WINAPI DiagCfA(LPCSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t)
{
    HANDLE h = g_diagCfA(p, a, s, sa, c, f, t);
    if (h != INVALID_HANDLE_VALUE && p && p[0] == '\\' && p[1] == '\\') {
        wchar_t w[200];
        MultiByteToWideChar(CP_ACP, 0, p, -1, w, 200);
        DiagOpened(h, w);
    }
    return h;
}

HANDLE WINAPI DiagCf2(LPCWSTR p, DWORD a, DWORD s, DWORD c, LPCREATEFILE2_EXTENDED_PARAMETERS x)
{
    HANDLE h = g_diagCf2(p, a, s, c, x);
    DiagOpened(h, p);
    return h;
}

BOOL WINAPI DiagDevIo(HANDLE h, DWORD code, LPVOID in, DWORD nIn, LPVOID out, DWORD nOut, LPDWORD got, LPOVERLAPPED ov)
{
    BOOL r = g_diagDevIo(h, code, in, nIn, out, nOut, got, ov);
    if (DiagDev* d = DiagFind(h)) {
        InterlockedIncrement(&d->ioctls);
        bool seen = false;
        for (LONG i = 0; i < d->nCodes && i < 8; i++) seen = seen || d->codes[i] == code;
        if (!seen) {
            LONG i = InterlockedIncrement(&d->nCodes) - 1;
            if (i < 8) d->codes[i] = code;
            if (DiagLogOk()) Log("joy diag: DeviceIoControl 0x%08lX (in %lu, out %lu) on %ls", code, nIn, nOut, d->path);
        }
    } else {
        InterlockedIncrement(&g_diagOtherIo);
        bool seen = false;
        for (LONG i = 0; i < g_diagOtherN && i < 16; i++) seen = seen || g_diagOtherCodes[i] == code;
        if (!seen) {
            LONG i = InterlockedIncrement(&g_diagOtherN) - 1;
            if (i < 16) g_diagOtherCodes[i] = code;
            wchar_t path[200] = L"?";
            GetFinalPathNameByHandleW(h, path, 200, VOLUME_NAME_NT);
            if (DiagLogOk()) Log("joy diag: DeviceIoControl 0x%08lX (in %lu, out %lu) on a handle opened elsewhere: %ls", code, nIn, nOut, path);
        }
    }
    return r;
}

BOOL WINAPI DiagRead(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
    BOOL r = g_diagRead(h, buf, n, got, ov);
    if (DiagDev* d = DiagFind(h))
        if (InterlockedIncrement(&d->reads) == 1 && DiagLogOk()) Log("joy diag: ReadFile of %lu bytes from %ls", n, d->path);
    return r;
}

// Points the game exe's import of dll!name at `to`; the old address, or nullptr when the exe does not import it.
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

// Below every controller API (XInput, Windows.Gaming.Input, HID, DirectInput) are ntdll's NtDeviceIoControlFile and
// NtReadFile: those are watched too. Each device handle (not a disk file, pipe or socket) is named once, and each new
// driver call on it is logged with the modules on the stack - which shows the game's input path, whatever it is.
using NtDevIoFn = LONG(NTAPI*)(HANDLE, HANDLE, void*, void*, void*, ULONG, void*, ULONG, void*, ULONG);
using NtReadFn = LONG(NTAPI*)(HANDLE, HANDLE, void*, void*, void*, void*, ULONG, LARGE_INTEGER*, ULONG*);
using NtQueryObjectFn = LONG(NTAPI*)(HANDLE, int, void*, ULONG, ULONG*);
NtDevIoFn g_ntDevIo;
NtReadFn g_ntRead;
NtQueryObjectFn g_ntQueryObject;
struct NtH { HANDLE h; volatile LONG kind; wchar_t name[96]; volatile LONG ioctls, reads; DWORD codes[6]; volatile LONG nCodes; };
NtH g_ntH[512];                   // by handle value; kind 0 not looked at yet, 1 not a device, 2 a device
volatile LONG g_ntLogs;
thread_local bool t_inNt;         // our own calls (GetFileType, NtQueryObject) inside the hook

// "xinput1_4.dll+0x9b12 < Windows.Gaming.Input.dll+0x... < forzahorizon6.exe+0x..." (one entry per module run)
std::string NtStack()
{
    void* fr[24];
    USHORT n = RtlCaptureStackBackTrace(2, 24, fr, nullptr);
    std::string s;
    HMODULE last = nullptr;
    int parts = 0;
    for (USHORT i = 0; i < n && parts < 7; i++) {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)fr[i], &m);
        if (m == last) continue;
        last = m;
        wchar_t p[MAX_PATH] = L"?";
        if (m) GetModuleFileNameW(m, p, MAX_PATH);
        const wchar_t* b = wcsrchr(p, L'\\') ? wcsrchr(p, L'\\') + 1 : p;
        char u[MAX_PATH * 3], one[MAX_PATH * 3 + 32];
        WideCharToMultiByte(CP_UTF8, 0, b, -1, u, sizeof(u), nullptr, nullptr);
        sprintf_s(one, "%s%s+0x%llX", parts ? " < " : "", u, (unsigned long long)((BYTE*)fr[i] - (BYTE*)m));
        s += one;
        parts++;
    }
    return s;
}

NtH* NtLook(HANDLE h)
{
    NtH* e = &g_ntH[(uintptr_t(h) >> 2) & 511];
    if (e->h != h) {   // new (or a reused slot): look at it again
        e->h = h;
        e->ioctls = e->reads = e->nCodes = 0;
        e->name[0] = 0;
        e->kind = 0;
    }
    if (e->kind) return e->kind == 2 ? e : nullptr;
    t_inNt = true;
    DWORD type = GetFileType(h);   // safe on any handle; NtQueryObject is not on a pipe with a read pending
    bool device = type != FILE_TYPE_DISK && type != FILE_TYPE_PIPE && type != FILE_TYPE_REMOTE;
    if (device && g_ntQueryObject) {
        BYTE buf[1024];
        ULONG got = 0;
        if (g_ntQueryObject(h, 1 /* ObjectNameInformation */, buf, sizeof(buf), &got) >= 0) {
            struct Ustr { USHORT Length, MaximumLength; wchar_t* Buffer; };   // UNICODE_STRING, without winternl.h
            auto* us = reinterpret_cast<Ustr*>(buf);
            int len = us->Buffer ? int(us->Length / 2) : 0;
            if (len > 95) len = 95;
            if (len) memcpy(e->name, us->Buffer, len * 2);
            e->name[len] = 0;
        }
        if (!e->name[0]) lstrcpyW(e->name, L"(no name)");
    }
    t_inNt = false;
    e->kind = device ? 2 : 1;
    return device ? e : nullptr;
}

LONG NTAPI NtDiagDevIo(HANDLE h, HANDLE ev, void* apc, void* ctx, void* iosb, ULONG code, void* in, ULONG nIn, void* out, ULONG nOut)
{
    if (!t_inNt)
        if (NtH* e = NtLook(h)) {
            InterlockedIncrement(&e->ioctls);
            bool seen = false;
            for (LONG i = 0; i < e->nCodes && i < 6; i++) seen = seen || e->codes[i] == code;
            if (!seen) {
                LONG i = InterlockedIncrement(&e->nCodes) - 1;
                if (i < 6) e->codes[i] = code;
                if (InterlockedIncrement(&g_ntLogs) <= 300) {
                    t_inNt = true;
                    Log("joy diag: driver call 0x%08lX (in %lu, out %lu) on %ls from %s", code, nIn, nOut, e->name, NtStack().c_str());
                    t_inNt = false;
                }
            }
        }
    return g_ntDevIo(h, ev, apc, ctx, iosb, code, in, nIn, out, nOut);
}

LONG NTAPI NtDiagRead(HANDLE h, HANDLE ev, void* apc, void* ctx, void* iosb, void* buf, ULONG len, LARGE_INTEGER* off, ULONG* key)
{
    if (!t_inNt)
        if (NtH* e = NtLook(h))
            if (InterlockedIncrement(&e->reads) == 1 && InterlockedIncrement(&g_ntLogs) <= 300) {
                t_inNt = true;
                Log("joy diag: read of %lu bytes from %ls from %s", len, e->name, NtStack().c_str());
                t_inNt = false;
            }
    return g_ntRead(h, ev, apc, ctx, iosb, buf, len, off, key);
}

// An ntdll system-call stub ("mov r10, rcx; mov eax, n"): its 8 bytes go in a trampoline, and the stub starts with a
// jump to ours (one atomic 8-byte write; the 3 bytes after the jump are never reached).
bool NtHook(const char* name, void* to, void** orig)
{
    BYTE* p = reinterpret_cast<BYTE*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
    if (!p || (uintptr_t(p) & 7) || p[0] != 0x4C || p[1] != 0x8B || p[2] != 0xD1 || p[3] != 0xB8) {
        Log("joy diag: %s not watched (starts %02X %02X %02X %02X)", name, p ? p[0] : 0, p ? p[1] : 0, p ? p[2] : 0, p ? p[3] : 0);
        return false;
    }
    BYTE* t = static_cast<BYTE*>(VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    BYTE* stub = JoyStubNear(p, to);
    INT64 rel = stub ? INT64(stub - (p + 5)) : 0;
    if (!t || !stub || rel != INT64(INT32(rel))) return false;
    memcpy(t, p, 8);
    t[8] = 0xFF;
    t[9] = 0x25;
    memset(t + 10, 0, 4);
    BYTE* back = p + 8;
    memcpy(t + 14, &back, 8);
    FlushInstructionCache(GetCurrentProcess(), t, 64);
    *orig = t;
    DWORD old;
    if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &old)) return false;
    BYTE nb[8];
    memcpy(nb, p, 8);
    nb[0] = 0xE9;
    INT32 r32 = INT32(rel);
    memcpy(nb + 1, &r32, 4);
    LONG64 v;
    memcpy(&v, nb, 8);
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(p), v);
    VirtualProtect(p, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 8);
    return true;
}

void DiagInstall()
{
    g_ntQueryObject = reinterpret_cast<NtQueryObjectFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryObject"));
    bool a = NtHook("NtDeviceIoControlFile", (void*)&NtDiagDevIo, (void**)&g_ntDevIo);
    bool b = NtHook("NtReadFile", (void*)&NtDiagRead, (void**)&g_ntRead);
    Log("joy diag: watching every driver call in the process (NtDeviceIoControlFile %d, NtReadFile %d)", a, b);
    g_diagCfW = reinterpret_cast<CreateFileWFn>(JoyIatHook("KERNEL32.dll", "CreateFileW", (void*)&DiagCfW));
    g_diagCfA = reinterpret_cast<CreateFileAFn>(JoyIatHook("KERNEL32.dll", "CreateFileA", (void*)&DiagCfA));
    g_diagCf2 = reinterpret_cast<CreateFile2Fn>(JoyIatHook("KERNEL32.dll", "CreateFile2", (void*)&DiagCf2));
    g_diagDevIo = reinterpret_cast<DevIoFn>(JoyIatHook("KERNEL32.dll", "DeviceIoControl", (void*)&DiagDevIo));
    g_diagRead = reinterpret_cast<ReadFileFn>(JoyIatHook("KERNEL32.dll", "ReadFile", (void*)&DiagRead));
    Log("joy diag: watching the game's own device use (CreateFileW %d, CreateFileA %d, CreateFile2 %d, DeviceIoControl %d, "
        "ReadFile %d) - joy_diag=0 under [settings] turns this off", !!g_diagCfW, !!g_diagCfA, !!g_diagCf2, !!g_diagDevIo, !!g_diagRead);
}

void DiagReport(int secs)
{
    LONG n = g_diagDevN < 32 ? g_diagDevN : 32;
    Log("joy diag at %d s: %ld devices opened by the game, %ld driver calls on other handles", secs, g_diagDevN, g_diagOtherIo);
    for (LONG i = 0; i < n; i++)
        if (g_diagDevs[i].ioctls || g_diagDevs[i].reads)
            Log("joy diag:   %ls: %ld driver calls, %ld reads", g_diagDevs[i].path, g_diagDevs[i].ioctls, g_diagDevs[i].reads);
    for (auto& e : g_ntH)
        if (e.kind == 2 && e.ioctls + e.reads >= 20)
            Log("joy diag:   device %ls: %ld driver calls (first code 0x%08lX), %ld reads", e.name, e.ioctls, e.nCodes ? e.codes[0] : 0, e.reads);
    RAWINPUTDEVICE rid[16];
    UINT nr = 16;
    UINT got = GetRegisteredRawInputDevices(rid, &nr, sizeof(RAWINPUTDEVICE));
    if (got == UINT(-1)) got = 0;
    Log("joy diag:   Raw Input registrations: %u", got);
    for (UINT i = 0; i < got; i++)
        Log("joy diag:     usage page 0x%02X usage 0x%02X flags 0x%lX", rid[i].usUsagePage, rid[i].usUsage, rid[i].dwFlags);
    HMODULE mods[512];
    DWORD need = 0;
    if (K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &need)) {
        std::string list;
        for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 512; i++) {
            wchar_t p[MAX_PATH];
            if (!GetModuleFileNameW(mods[i], p, MAX_PATH)) continue;
            const wchar_t* b = wcsrchr(p, L'\\') ? wcsrchr(p, L'\\') + 1 : p;
            std::wstring low(b);
            for (auto& c : low) c = towlower(c);
            if (low.find(L"input") == std::wstring::npos && low.find(L"hid") == std::wstring::npos && low.find(L"xusb") == std::wstring::npos &&
                low.find(L"gaming") == std::wstring::npos && low.find(L"steam") == std::wstring::npos && low.find(L"vigem") == std::wstring::npos)
                continue;
            char u[MAX_PATH * 3];
            WideCharToMultiByte(CP_UTF8, 0, b, -1, u, sizeof(u), nullptr, nullptr);
            list += list.empty() ? "" : ", ";
            list += u;
        }
        Log("joy diag:   input-related DLLs loaded: %s", list.c_str());
    }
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
    if (!g_joyWnd ||
        FAILED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr))) {
        Log("joystick: DirectInput not available - joystick hotkeys off");
        return 0;
    }
    JoyMakeFormat();
    JoyOpen(true);
    JoyDiInstall(g_di);   // a game that reads controllers through DirectInput (FH4): before it opens its devices
    RoInitialize(RO_INIT_MULTITHREADED);   // for Windows.Gaming.Input
    ULONGLONG lastEnum = GetTickCount64(), lastHook = 0, started = lastEnum, lastPad = 0, lastXi14 = 0;
    bool told = false, hookDone = false, padDone = false, xi14Done = false, countsTold = false;
    for (;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 8, QS_ALLINPUT);
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&m);
        ULONGLONG now = GetTickCount64();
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
        if (now - lastEnum >= 10000 && (JoyMissing() || (JoyAnyXInputName() && !JoyHaveXInputPad()))) {
            lastEnum = now;
            if (!told && JoyMissing()) {
                Log("joystick: a controller a hotkey names is not attached - looking for it every 10 s");
                told = true;
            }
            JoyOpen(false);
        }
        // hide the bound buttons from the game; Windows fills the controller list a moment after the first ask
        // (2026-11-22) not before the game has loaded Windows.Gaming.Input itself, plus 5 s: asking for the controller
        // list early (2 s in) left FH5 Game Pass without its wheel - Windows announces each controller once, and the
        // game, which starts listening ~70 s in, never heard of it
        static ULONGLONG wgiAt;
        if (!wgiAt && GetModuleHandleW(L"Windows.Gaming.Input.dll")) {
            wgiAt = now;
            Log("joystick: the game loaded Windows.Gaming.Input (%llu s in) - controller hooks 5 s later", (now - started) / 1000);
        }
        // Game Pass only: on Steam the hook must go in early, before the Steam overlay's (FH6 Steam lost the wheel when
        // ours went in after it, 2026-11-22) - the early ask never hurt there
        static const bool packaged = [] {
            using F = LONG(WINAPI*)(UINT32*, PWSTR);
            auto fn = reinterpret_cast<F>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetCurrentPackageFamilyName"));
            UINT32 len = 0;
            return fn && fn(&len, nullptr) == ERROR_INSUFFICIENT_BUFFER;   // APPMODEL_ERROR_NO_PACKAGE when not packaged
        }();
        bool wgiReady = !packaged || (wgiAt && now - wgiAt >= 5000);
        if (g_blockN && JoyHooksWanted() && !hookDone && wgiReady && now - lastHook >= 2000) {
            lastHook = now;
            hookDone = JoyBlockInstall();
        }
        if ((g_xiMask | g_xiOpenMask) && JoyHooksWanted() && !padDone && wgiReady && now - lastPad >= 2000) {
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
        static int diagAt[3] = {20, 60, 180};
        static int diagNext;
        if (g_joyDiag && diagNext < 3 && now - started >= ULONGLONG(diagAt[diagNext]) * 1000) DiagReport(diagAt[diagNext++]);
        // the counts once the game is surely running (its input starts well after launch: 0 at 20 s even when it works)
        if (g_blockN && !countsTold && now - started >= 180000) {
            countsTold = true;
            Log("joystick: reads by the game in its first 3 minutes: RawGameController %ld, Gamepad %ld, XInput %ld, xinput1_4 %ld",
                g_wgiCalls, g_padCalls, g_xiCalls, g_xi14Calls);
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
    bool any = false;
    for (int a = 0; a < HK_COUNT; a++) any = any || !g_joy[a].empty();
    if (!any || started) return;
    started = true;
    Log("config: joystick hotkey buttons %s (joy_block=%d)", g_joyBlockOn ? "hidden from the game" : "seen by the game too - not hidden",
        g_joyBlockOn ? 1 : 0);
    g_joyDiag = GetPrivateProfileIntW(L"settings", L"joy_diag", 0, ini) != 0;
    if (g_joyDiag) DiagInstall();   // now, before the game opens its devices
    CloseHandle(CreateThread(nullptr, 0, JoyThread, nullptr, 0, nullptr));
}
