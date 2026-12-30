// ghwheelpad3.inc - the wheel as an Xbox pad, FH3's own (2026-12-10, after FH6 / FH5 / FH4's ghwheelpad.inc). camhook
// includes it right after ghjoy.inc, inside its anonymous namespace.
//
// FH3 is a Store app that reads every controller through Windows.Gaming.Input (no XInput at all: 0 reads in every log),
// so there is no proxy slot to answer in. Instead a Gamepad object of our own is put in the list the game gets from
// Gamepad.Gamepads, and announced to each GamepadAdded handler it registers. Its readings are made from the wheel the
// same way as in the other games. THE TEST BUILD logs every question the game asks it (interfaces, the user, ...).
//
// Settings (the same keys as the other games): [settings] wheel_pad, wheel_pad_pedals, wheel_pad_paddles,
// wheel_pad_angle, wheel_pad_deadzone, wheel_pad_pedal_deadzone, wheel_pad_dpad; [hotkeys] pad_* (always) and mode_*
// (only while a mode is up). wheel_pad_slot / wheel_pad_connect do not apply (always plugged in).
// Modes: the drone (its camera, CamCopter), photo mode (its UI scene), Forzavista (UI scene 0xA, 2026-12-10).
// The game's own RacingWheel reading is frozen during a mode: steering / pedals / clutch / handbrake stay where they were
// when it started, the d-pad and the gear paddles (flags in FH3's reading, no raw buttons to learn) read up.

bool g_wpOn;                    // wheel_pad=1
bool g_wpTriggers;              // wheel_pad_pedals=triggers
int g_wpPaddleOut = 2;          // wheel_pad_paddles: 0 off, 1 bumpers (RB up, LB down), 2 triggers (RT up, LT down)
float g_wpAngle = 90.f, g_wpDead = 2.f, g_wpPedalDead = 0.08f, g_wpDpad = 1.f;
bool g_wpPadBound;              // a pad_a .. pad_rt binding exists
constexpr int kWpBtns = HK_PAD_RIGHT - HK_PAD_A + 1;
volatile LONG g_wpHeld[kWpBtns];   // A B X Y LB RB Back Start LS RS LT RT, d-pad up down left right: wheel buttons holding each down
constexpr int kWpModeCtl = HK_MODE_RB - HK_MODE_UP + 1;
volatile LONG g_wpModeHeld[kWpModeCtl];
volatile LONG g_wpMode;         // 0 none, 1 drone, 2 photo mode, 3 Forzavista
volatile LONG g_wpEpoch;        // + 1 each time a mode starts (the game's wheel reading freezes anew)
DWORD g_wpThreadId;             // our own RacingWheel reads pass untouched
wgi::IGameController* volatile g_wpWheelGc;   // the wheel's controller (its user is the pad's)

struct WpStick { SHORT lx, ly, rx, ry; BYTE lt, rt; WORD btn; };   // btn: XInput bits (the paddles' buttons)
SRWLOCK g_wpLock = SRWLOCK_INIT;
WpStick g_wpStick;

bool WheelPadEnabled() { return g_wpOn || g_wpPadBound; }
bool WheelPadOwn() { return g_wpThreadId && GetCurrentThreadId() == g_wpThreadId; }

volatile LONG g_wpQLogs;
void WpLog(const char* fmt, ...)   // the test build's questions log (capped)
{
    if (InterlockedIncrement(&g_wpQLogs) > 150) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    Log("wheel pad: %s", buf);
}

// ghjoy.inc JoyEdge: a button of action a went down / up
void WheelPadHeld(int a, bool down)
{
    volatile LONG* n = a >= HK_PAD_A && a <= HK_PAD_RIGHT ? &g_wpHeld[a - HK_PAD_A]
                     : a >= HK_MODE_UP && a <= HK_MODE_RB ? &g_wpModeHeld[a - HK_MODE_UP] : nullptr;
    if (!n) return;
    if (down) InterlockedIncrement(n);
    else if (InterlockedDecrement(n) < 0) InterlockedExchange(n, 0);
}

// ghjoy.inc JoyWheelRead, after the hotkey hiding: the game's RacingWheel reading while a mode is up
struct WpWheelDev { void* self; LONG epoch; INT32 gear; DOUBLE wheel, gas, brake, clutch, hand; };
WpWheelDev g_wpWheelDevs[6];
void WheelPadWheel(void* self, wgi::RacingWheelReading* r)
{
    if (!g_wpOn || !g_wpMode) return;
    WpWheelDev* d = nullptr;
    for (auto& e : g_wpWheelDevs)
        if (e.self == self || !e.self) {
            if (!e.self) e.self = self, e.epoch = -1;
            d = &e;
            break;
        }
    if (!d) return;
    LONG e = g_wpEpoch;
    if (e != d->epoch) {
        d->epoch = e;
        d->gear = r->PatternShifterGear, d->wheel = r->Wheel, d->gas = r->Throttle, d->brake = r->Brake;
        d->clutch = r->Clutch, d->hand = r->Handbrake;
        Log("wheel pad: the game's racing wheel reading frozen while the mode is up (wheel %.3f, gas %.2f, brake %.2f)", d->wheel, d->gas, d->brake);
    }
    // the pedals read released, not where they were (2026-12-11: the gas held at 0.17 as the drone started - the drone then
    // ignored the virtual pad for its whole flight, as if the wheel were the controller in use; at 0.05 it flew)
    r->PatternShifterGear = d->gear, r->Wheel = d->wheel, r->Throttle = 0, r->Brake = 0;
    r->Clutch = 0, r->Handbrake = 0;
    r->Buttons = wgi::RacingWheelButtons(UINT32(r->Buttons) & ~0x3Fu);   // gears + d-pad up
}

// ---- the pad's reading
void WheelPadReading(wgi::GamepadReading* r)
{
    static const WORD kBits[kWpBtns] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080, 0, 0,
                                       0x0001, 0x0002, 0x0004, 0x0008};   // d-pad (2026-12-21)
    WORD btn = 0;
    for (int i = 0; i < kWpBtns; i++)
        if (g_wpHeld[i] > 0) btn |= kBits[i];
    AcquireSRWLockShared(&g_wpLock);
    WpStick st = g_wpStick;
    ReleaseSRWLockShared(&g_wpLock);
    btn |= st.btn;
    if (g_wpMode) {
        if (g_wpModeHeld[HK_MODE_HIDE_UI - HK_MODE_UP] > 0) btn |= 0x0020;
        if (g_wpModeHeld[HK_MODE_LB - HK_MODE_UP] > 0) btn |= 0x0100;
        if (g_wpModeHeld[HK_MODE_RB - HK_MODE_UP] > 0) btn |= 0x0200;
    }
    if (g_wpHeld[HK_PAD_LT - HK_PAD_A] > 0) st.lt = 255;
    if (g_wpHeld[HK_PAD_RT - HK_PAD_A] > 0) st.rt = 255;
    LARGE_INTEGER q, f;
    QueryPerformanceCounter(&q);
    QueryPerformanceFrequency(&f);
    r->Timestamp = UINT64(double(q.QuadPart) * 1e6 / double(f.QuadPart));
    r->Buttons = wgi::GamepadButtons(JoyPadBits(btn));
    r->LeftTrigger = st.lt / 255.0;
    r->RightTrigger = st.rt / 255.0;
    r->LeftThumbstickX = st.lx / 32767.0;
    r->LeftThumbstickY = st.ly / 32767.0;
    r->RightThumbstickX = st.rx / 32767.0;
    r->RightThumbstickY = st.ry / 32767.0;
    static WORD loggedBtn;
    if (btn && btn != loggedBtn) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 40) Log("wheel pad: the game read pad buttons 0x%04X", btn);
    }
    loggedBtn = btn;
}

// ---- the Gamepad object (one, never freed)
volatile LONG g_wpPadReads;
struct WpPad : wgi::IGamepad, wgi::IGamepad2, wgi::IGameController, wgi::IGameControllerBatteryInfo, IAgileObject {
    // IUnknown / IInspectable (one set for every interface)
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(wgi::IGamepad))
            *out = static_cast<wgi::IGamepad*>(this);
        else if (iid == __uuidof(wgi::IGamepad2))
            *out = static_cast<wgi::IGamepad2*>(this);
        else if (iid == __uuidof(wgi::IGameController))
            *out = static_cast<wgi::IGameController*>(this);
        else if (iid == __uuidof(wgi::IGameControllerBatteryInfo))
            *out = static_cast<wgi::IGameControllerBatteryInfo*>(this);
        else if (iid == __uuidof(IAgileObject))
            *out = static_cast<IAgileObject*>(this);
        if (!*out && iid == __uuidof(wgi::IRacingWheel)) return E_NOINTERFACE;   // (asked of every pad, every frame: is it a wheel)
        wchar_t g[48];
        StringFromGUID2(iid, g, 48);
        if (*out) {
            static int seen;   // each interface once
            int bit = iid == __uuidof(wgi::IGamepad2) ? 1 : iid == __uuidof(wgi::IGameController) ? 2
                    : iid == __uuidof(wgi::IGameControllerBatteryInfo) ? 4 : iid == __uuidof(IAgileObject) ? 8 : 0;
            if (bit && !(seen & bit)) seen |= bit, WpLog("the game asks the virtual pad for %ls - given", g);
            return S_OK;
        }
        WpLog("the game asks the virtual pad for %ls - not one of ours", g);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return 2; }
    ULONG STDMETHODCALLTYPE Release() override { return 1; }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG* n, IID** iids) override
    {
        WpLog("the game asks the virtual pad's interfaces");
        static const IID k[] = {__uuidof(wgi::IGamepad), __uuidof(wgi::IGamepad2), __uuidof(wgi::IGameController),
                                __uuidof(wgi::IGameControllerBatteryInfo)};
        *iids = static_cast<IID*>(CoTaskMemAlloc(sizeof k));
        if (!*iids) return E_OUTOFMEMORY;
        memcpy(*iids, k, sizeof k);
        *n = ULONG(sizeof k / sizeof k[0]);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override
    {
        WpLog("the game asks the virtual pad's class name");
        return WindowsCreateString(RuntimeClass_Windows_Gaming_Input_Gamepad, UINT32(wcslen(RuntimeClass_Windows_Gaming_Input_Gamepad)), name);
    }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* t) override { *t = BaseTrust; return S_OK; }
    // IGamepad
    HRESULT STDMETHODCALLTYPE get_Vibration(wgi::GamepadVibration* v) override { if (v) *v = {}; return S_OK; }
    HRESULT STDMETHODCALLTYPE put_Vibration(wgi::GamepadVibration) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetCurrentReading(wgi::GamepadReading* r) override
    {
        if (!r) return E_POINTER;
        if (InterlockedIncrement(&g_wpPadReads) == 1) Log("wheel pad: the game reads the virtual pad");
        WheelPadReading(r);
        return S_OK;
    }
    // IGamepad2
    HRESULT STDMETHODCALLTYPE GetButtonLabel(wgi::GamepadButtons b, wgi::GameControllerButtonLabel* l) override
    {
        static bool told;
        if (!told) told = true, WpLog("the game asks the virtual pad's button labels");
        if (!l) return E_POINTER;
        *l = wgi::GameControllerButtonLabel_None;
        switch (UINT32(b)) {   // what an Xbox pad says
        case 0x1: *l = wgi::GameControllerButtonLabel_XboxMenu; break;
        case 0x2: *l = wgi::GameControllerButtonLabel_XboxView; break;
        case 0x4: *l = wgi::GameControllerButtonLabel_XboxA; break;
        case 0x8: *l = wgi::GameControllerButtonLabel_XboxB; break;
        case 0x10: *l = wgi::GameControllerButtonLabel_XboxX; break;
        case 0x20: *l = wgi::GameControllerButtonLabel_XboxY; break;
        case 0x40: *l = wgi::GameControllerButtonLabel_XboxUp; break;
        case 0x80: *l = wgi::GameControllerButtonLabel_XboxDown; break;
        case 0x100: *l = wgi::GameControllerButtonLabel_XboxLeft; break;
        case 0x200: *l = wgi::GameControllerButtonLabel_XboxRight; break;
        case 0x400: *l = wgi::GameControllerButtonLabel_XboxLeftBumper; break;
        case 0x800: *l = wgi::GameControllerButtonLabel_XboxRightBumper; break;
        case 0x1000: *l = wgi::GameControllerButtonLabel_XboxLeftStickButton; break;
        case 0x2000: *l = wgi::GameControllerButtonLabel_XboxRightStickButton; break;
        }
        return S_OK;
    }
    // IGameController: no headset, wired, the wheel's user
    HRESULT STDMETHODCALLTYPE add_HeadsetConnected(__FITypedEventHandler_2_Windows__CGaming__CInput__CIGameController_Windows__CGaming__CInput__CHeadset*,
                                                   EventRegistrationToken* t) override
    {
        if (t) t->value = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE remove_HeadsetConnected(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_HeadsetDisconnected(__FITypedEventHandler_2_Windows__CGaming__CInput__CIGameController_Windows__CGaming__CInput__CHeadset*,
                                                      EventRegistrationToken* t) override
    {
        if (t) t->value = 2;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE remove_HeadsetDisconnected(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_UserChanged(__FITypedEventHandler_2_Windows__CGaming__CInput__CIGameController_Windows__CSystem__CUserChangedEventArgs*,
                                              EventRegistrationToken* t) override
    {
        WpLog("the game listens for the virtual pad's user changing");
        if (t) t->value = 3;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE remove_UserChanged(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Headset(wgi::IHeadset** h) override { if (h) *h = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_IsWireless(boolean* w) override { if (w) *w = false; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_User(ABI::Windows::System::IUser** u) override
    {
        if (!u) return E_POINTER;
        *u = nullptr;
        wgi::IGameController* gc = g_wpWheelGc;
        HRESULT hr = gc ? gc->get_User(u) : S_OK;
        static int n;
        if (n++ < 5) WpLog("the game asks the virtual pad's user - %s", *u ? "the wheel's" : "none (no wheel yet / the wheel has none)");
        return hr;
    }
    // IGameControllerBatteryInfo
    HRESULT STDMETHODCALLTYPE TryGetBatteryReport(ABI::Windows::Devices::Power::IBatteryReport** r) override
    {
        if (r) *r = nullptr;
        return S_OK;
    }
};
WpPad g_wpPad;
wgi::IGamepad* WpPadPtr() { return static_cast<wgi::IGamepad*>(&g_wpPad); }

// ---- Gamepad.Gamepads with ours at the end
namespace wfc = ABI::Windows::Foundation::Collections;
using WpView = wfc::IVectorView<wgi::Gamepad*>;
using WpIterable = wfc::IIterable<wgi::Gamepad*>;
using WpIterator = wfc::IIterator<wgi::Gamepad*>;

struct WpList : WpView, WpIterable {
    volatile LONG refs = 1;
    std::vector<wgi::IGamepad*> items;   // real ones (held) + ours
    ~WpList() { for (auto* p : items) p->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IInspectable) || iid == __uuidof(WpView)) *out = static_cast<WpView*>(this);
        else if (iid == __uuidof(WpIterable)) *out = static_cast<WpIterable*>(this);
        else if (iid == __uuidof(IAgileObject)) *out = static_cast<WpView*>(this);
        if (!*out) {
            wchar_t g[48];
            StringFromGUID2(iid, g, 48);
            WpLog("the game asks the pad list for %ls - not one of ours", g);
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return ULONG(n);
    }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG* n, IID** iids) override { *n = 0; *iids = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override { *name = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* t) override { *t = BaseTrust; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetAt(unsigned i, wgi::IGamepad** item) override
    {
        if (!item) return E_POINTER;
        *item = nullptr;
        if (i >= items.size()) return E_BOUNDS;
        (*item = items[i])->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Size(unsigned* n) override { *n = unsigned(items.size()); return S_OK; }
    HRESULT STDMETHODCALLTYPE IndexOf(wgi::IGamepad* v, unsigned* i, boolean* found) override
    {
        *found = false, *i = 0;
        for (size_t k = 0; k < items.size(); k++)
            if (items[k] == v) return *found = true, *i = unsigned(k), S_OK;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMany(unsigned start, unsigned cap, wgi::IGamepad** out, unsigned* actual) override
    {
        unsigned n = 0;
        for (unsigned k = start; k < items.size() && n < cap; k++, n++) (out[n] = items[k])->AddRef();
        *actual = n;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE First(WpIterator** it) override;
};
struct WpIter : WpIterator {
    volatile LONG refs = 1;
    WpList* list;
    unsigned pos = 0;
    explicit WpIter(WpList* l) : list(l) { l->AddRef(); }
    ~WpIter() { list->Release(); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override
    {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(IUnknown) && iid != __uuidof(IInspectable) && iid != __uuidof(WpIterator) && iid != __uuidof(IAgileObject))
            return E_NOINTERFACE;
        *out = static_cast<WpIterator*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ULONG(InterlockedIncrement(&refs)); }
    ULONG STDMETHODCALLTYPE Release() override
    {
        LONG n = InterlockedDecrement(&refs);
        if (!n) delete this;
        return ULONG(n);
    }
    HRESULT STDMETHODCALLTYPE GetIids(ULONG* n, IID** iids) override { *n = 0; *iids = nullptr; return S_OK; }
    HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override { *name = nullptr; return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* t) override { *t = BaseTrust; return S_OK; }
    HRESULT STDMETHODCALLTYPE get_Current(wgi::IGamepad** c) override
    {
        if (pos >= list->items.size()) return *c = nullptr, E_BOUNDS;
        (*c = list->items[pos])->AddRef();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean* h) override { *h = pos < list->items.size(); return S_OK; }
    HRESULT STDMETHODCALLTYPE MoveNext(boolean* h) override
    {
        if (pos < list->items.size()) pos++;
        *h = pos < list->items.size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMany(unsigned cap, wgi::IGamepad** out, unsigned* actual) override
    {
        unsigned n = 0;
        while (pos < list->items.size() && n < cap) (out[n++] = list->items[pos++])->AddRef();
        *actual = n;
        return S_OK;
    }
};
HRESULT STDMETHODCALLTYPE WpList::First(WpIterator** it)
{
    *it = new WpIter(this);
    return S_OK;
}

// ---- IGamepadStatics: its vtable's add_GamepadAdded / get_Gamepads point here
using WpGetPads = HRESULT(STDMETHODCALLTYPE*)(wgi::IGamepadStatics*, WpView**);
using WpAddPad = HRESULT(STDMETHODCALLTYPE*)(wgi::IGamepadStatics*, __FIEventHandler_1_Windows__CGaming__CInput__CGamepad*, EventRegistrationToken*);
using WpRemovePad = HRESULT(STDMETHODCALLTYPE*)(wgi::IGamepadStatics*, EventRegistrationToken);
WpGetPads g_wpGetPadsOrig;
WpAddPad g_wpAddedOrig;
WpRemovePad g_wpRemovedOrig;   // remove_GamepadAdded
struct WpHandler { __FIEventHandler_1_Windows__CGaming__CInput__CGamepad* h; INT64 token; bool told; };
WpHandler g_wpHandlers[16];
SRWLOCK g_wpHandlerLock = SRWLOCK_INIT;
volatile LONG g_wpListAsks;

HRESULT STDMETHODCALLTYPE WpGetPadsHook(wgi::IGamepadStatics* self, WpView** out)
{
    HRESULT hr = g_wpGetPadsOrig(self, out);
    if (FAILED(hr) || !out || !*out || WheelPadOwn() || !WheelPadEnabled()) return hr;
    WpView* real = *out;
    auto* l = new WpList;
    unsigned n = 0;
    real->get_Size(&n);
    for (unsigned i = 0; i < n; i++) {
        wgi::IGamepad* p = nullptr;
        if (SUCCEEDED(real->GetAt(i, &p)) && p) l->items.push_back(p);
    }
    l->items.push_back(WpPadPtr());
    real->Release();
    *out = static_cast<WpView*>(l);
    LONG k = InterlockedIncrement(&g_wpListAsks);
    if (k <= 5 || k == 100 || k == 10000) WpLog("the game asks for the pad list (%ld times so far) - %u real + the virtual pad", k, n);
    return hr;
}

HRESULT STDMETHODCALLTYPE WpAddedHook(wgi::IGamepadStatics* self, __FIEventHandler_1_Windows__CGaming__CInput__CGamepad* h, EventRegistrationToken* t)
{
    HRESULT hr = g_wpAddedOrig(self, h, t);
    if (FAILED(hr) || !h || !t || WheelPadOwn()) return hr;
    AcquireSRWLockExclusive(&g_wpHandlerLock);
    for (auto& e : g_wpHandlers)
        if (!e.h) {
            h->AddRef();
            e = {h, t->value, false};
            break;
        }
    ReleaseSRWLockExclusive(&g_wpHandlerLock);
    WpLog("the game listens for pads plugged in - the virtual pad is announced to it");
    return hr;
}

HRESULT STDMETHODCALLTYPE WpRemovedHook(wgi::IGamepadStatics* self, EventRegistrationToken t)
{
    AcquireSRWLockExclusive(&g_wpHandlerLock);
    for (auto& e : g_wpHandlers)
        if (e.h && e.token == t.value) {
            e.h->Release();
            e = {};
        }
    ReleaseSRWLockExclusive(&g_wpHandlerLock);
    return g_wpRemovedOrig(self, t);
}

// the handlers not told yet: the pad is plugged in (from our thread, as Windows calls them from its own)
void WpAnnounce()
{
    if (!WheelPadEnabled()) return;
    __FIEventHandler_1_Windows__CGaming__CInput__CGamepad* todo[16];
    int n = 0;
    AcquireSRWLockExclusive(&g_wpHandlerLock);
    for (auto& e : g_wpHandlers)
        if (e.h && !e.told) {
            e.told = true;
            e.h->AddRef();
            todo[n++] = e.h;
        }
    ReleaseSRWLockExclusive(&g_wpHandlerLock);
    for (int i = 0; i < n; i++) {
        HRESULT hr = todo[i]->Invoke(nullptr, WpPadPtr());
        WpLog("the virtual pad announced to the game (GamepadAdded) - 0x%08lX", hr);
        todo[i]->Release();
    }
}

bool WpPatchSlot(void** vt, int slot, void* to, void** orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = vt[slot];
    vt[slot] = to;
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

// Gamepad's statics: their vtable's add_GamepadAdded (6), remove_GamepadAdded (7) and get_Gamepads (10) to ours
bool WpInstall()
{
    auto st = static_cast<wgi::IGamepadStatics*>(JoyFactory(RuntimeClass_Windows_Gaming_Input_Gamepad, __uuidof(wgi::IGamepadStatics)));
    if (!st) return false;
    void** vt = *reinterpret_cast<void***>(st);
    if (vt[10] == (void*)&WpGetPadsHook) return true;
    bool ok = WpPatchSlot(vt, 10, (void*)&WpGetPadsHook, (void**)&g_wpGetPadsOrig) &&
              WpPatchSlot(vt, 6, (void*)&WpAddedHook, (void**)&g_wpAddedOrig) &&
              WpPatchSlot(vt, 7, (void*)&WpRemovedHook, (void**)&g_wpRemovedOrig);
    Log("wheel pad: Gamepad list %s (statics %p)", ok ? "hooked - the virtual pad is in it" : "NOT hooked", (void*)st);
    return ok;
}

SHORT WpAxis(float v)
{
    if (v > 1.f) v = 1.f;
    if (v < -1.f) v = -1.f;
    return SHORT(v * 32767.f);
}

// every RacingWheel Windows lists (up to 4); the Fanatec can be listed twice, one of them dead
constexpr int kWpWheels = 4;
int WheelPadFind(wgi::IRacingWheel** wheels)
{
    auto st = static_cast<wgi::IRacingWheelStatics*>(
        JoyFactory(RuntimeClass_Windows_Gaming_Input_RacingWheel, __uuidof(wgi::IRacingWheelStatics)));
    if (!st) return 0;
    wfc::IVectorView<wgi::RacingWheel*>* list = nullptr;
    unsigned count = 0;
    int n = 0;
    if (SUCCEEDED(st->get_RacingWheels(&list)) && list) {
        list->get_Size(&count);
        for (unsigned i = 0; i < count && n < kWpWheels; i++)
            if (SUCCEEDED(list->GetAt(i, &wheels[n])) && wheels[n]) n++;
        list->Release();
    }
    if (n) Log("wheel pad: reading the racing wheel (%u listed - the one that moves is used)", count);
    return n;
}

void WpSetWheelGc(wgi::IRacingWheel* w)
{
    wgi::IGameController* gc = nullptr;
    if (w) w->QueryInterface(IID_PPV_ARGS(&gc));
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&g_wpWheelGc), gc);   // (an old one is leaked on purpose:
                                                                                        // the game may be in get_User with it)
}

// (g_wpDroneCam: camhook, the active camera's class says drone)

DWORD WINAPI WheelPadThread(LPVOID)
{
    g_wpThreadId = GetCurrentThreadId();
    RoInitialize(RO_INIT_MULTITHREADED);
    bool installed = false;
    for (int i = 0; i < 2000 && !(installed = WpInstall()); i++) Sleep(5);   // before the game asks: at once
    wgi::IRacingWheel* wheels[kWpWheels] = {};
    int nWheels = 0, active = 0;
    ULONGLONG moved[kWpWheels] = {};
    wgi::RacingWheelReading last[kWpWheels] = {};
    wgi::IRacingWheel* wheel = nullptr;
    DOUBLE maxAngle = 900;
    auto dropWheels = [&] {
        for (int i = 0; i < nWheels; i++) wheels[i]->Release();
        nWheels = active = 0;
        wheel = nullptr;
        memset(moved, 0, sizeof(moved));
        memset(last, 0, sizeof(last));
    };
    ULONGLONG lastFind = 0, lastLog = 0, started = GetTickCount64();
    char lastScene[64] = "";
    for (;;) {
        Sleep(4);
        ULONGLONG now = GetTickCount64();
        if (!installed && now - started < 600000 && (now / 1000) % 2 == 0) installed = WpInstall();
        WpAnnounce();
        // the mode: photo mode from the UI scene, the drone from the camera (Forzavista: not known yet)
        char sc[64] = "";
        LONG mode = 0;
        if (g_wpOn) {
            bool haveScene = ReadUiScene(sc, sizeof(sc));
            // (Forzavista: UI scene 0xA - GrayHorizon sat in it for minutes; X in the car menu 0x5A opens it, the gas pedal opened its
            // upgrade choice 0x95 from it, 2026-12-10. Its camera is UICamFree, CinematicGameCamera when left idle.)
            mode = g_wpDroneCam ? 1 : haveScene && strstr(sc, "PhotoMode") ? 2 : haveScene && !strcmp(sc, "Scene_0xA") ? 3 : 0;
            if (haveScene && strcmp(sc, lastScene)) {   // (the test build: which scenes the modes go through)
                static int n;
                if (n++ < 200) Log("wheel pad: UI scene '%s'%s", sc, mode == 2 ? " - photo mode" : mode == 3 ? " - Forzavista" : "");
                strcpy_s(lastScene, sc);
            }
        }
        if (mode != g_wpMode) {
            // (Forzavista test 2026-12-10: who the game reads during a mode - the virtual pad, real pads, the wheel)
            static LONG atPad, atReal, atWheel;
            static ULONGLONG atT;
            if (g_wpMode)
                Log("wheel pad: in that mode (%.1f s) the game read the virtual pad %ld times, real pads %ld, the racing wheel %ld",
                    (now - atT) / 1000.0, g_wpPadReads - atPad, g_padCalls - atReal, g_wheelCalls - atWheel);
            atPad = g_wpPadReads, atReal = g_padCalls, atWheel = g_wheelCalls, atT = now;
            if (mode) InterlockedIncrement(&g_wpEpoch);
            if (mode && wheel) {   // a wheel that reconnected leaves a stale object that reads zeros
                dropWheels();
                lastFind = 0;
            }
            InterlockedExchange(&g_wpMode, mode);
            Log("wheel pad: %s", mode == 1 ? "drone - the wheel is the pad's sticks" : mode == 2 ? "photo mode - the wheel is the pad's sticks"
                                                                                       : mode == 3 ? "Forzavista - the wheel is the pad's sticks"
                                                                                       : "the wheel is the wheel again");
        }
        if (g_wpOn && !wheel && now - started >= 5000 && (!lastFind || now - lastFind >= 5000)) {
            lastFind = now;
            nWheels = WheelPadFind(wheels);
            if (nWheels) {
                wheel = wheels[0];
                WpSetWheelGc(wheel);
                wheel->get_MaxWheelAngle(&maxAngle);
                if (maxAngle < 90) maxAngle = 900;
            } else {
                static bool said;
                if (!said) Log("wheel pad: no racing wheel listed yet - looking every 5 s");
                said = true;
            }
        }
        WpStick st = {};
        if (mode && wheel) {
            bool failed[kWpWheels] = {};
            for (int i = 0; i < nWheels; i++) {
                wgi::RacingWheelReading ri{};
                if (FAILED(wheels[i]->GetCurrentReading(&ri))) {
                    failed[i] = true;
                    continue;
                }
                if (fabs(ri.Wheel - last[i].Wheel) > 0.002 || fabs(ri.Throttle - last[i].Throttle) > 0.02 ||
                    fabs(ri.Brake - last[i].Brake) > 0.02 || ri.Buttons != last[i].Buttons)
                    moved[i] = now;
                last[i] = ri;
            }
            int best = active;
            for (int i = 0; i < nWheels; i++)
                if (moved[i] > moved[best]) best = i;
            if (best != active) {
                active = best;
                wheel = wheels[active];
                WpSetWheelGc(wheel);
                wheel->get_MaxWheelAngle(&maxAngle);
                if (maxAngle < 90) maxAngle = 900;
                Log("wheel pad: listed wheel %d moves - reading that one", active + 1);
            }
            wgi::RacingWheelReading r = last[active];
            if (failed[active]) {
                dropWheels();
                Log("wheel pad: the racing wheel stopped answering - looking for it again");
            } else {
                float deg = float(r.Wheel * maxAngle * 0.5), mag = fabsf(deg);
                static LONG loggedEpoch = -1;
                if (loggedEpoch != g_wpEpoch) {
                    loggedEpoch = g_wpEpoch;
                    Log("wheel pad: first reading - wheel %.3f, gas %.2f, brake %.2f, buttons 0x%X", r.Wheel, r.Throttle, r.Brake, UINT32(r.Buttons));
                }
                float lx = mag <= g_wpDead ? 0.f : (mag - g_wpDead) / (g_wpAngle > g_wpDead ? g_wpAngle - g_wpDead : 1.f);
                if (deg < 0) lx = -lx;
                auto pedal = [](double v) {
                    float f = float(v);
                    return f <= g_wpPedalDead ? 0.f : (f - g_wpPedalDead) / (1.f - g_wpPedalDead);
                };
                float gas = pedal(r.Throttle), brake = pedal(r.Brake);
                UINT32 b = UINT32(r.Buttons);
                auto ctl = [&](int a, UINT32 flag) {
                    return g_joy[a].empty() ? (b & flag) != 0 : g_wpModeHeld[a - HK_MODE_UP] > 0;
                };
                float up = ctl(HK_MODE_UP, wgi::RacingWheelButtons_DPadUp) ? 1.f : 0.f;
                float down = ctl(HK_MODE_DOWN, wgi::RacingWheelButtons_DPadDown) ? 1.f : 0.f;
                float left = ctl(HK_MODE_LEFT, wgi::RacingWheelButtons_DPadLeft) ? 1.f : 0.f;
                float right = ctl(HK_MODE_RIGHT, wgi::RacingWheelButtons_DPadRight) ? 1.f : 0.f;
                bool rise = g_wpPaddleOut && ctl(HK_MODE_RISE, wgi::RacingWheelButtons_NextGear);
                bool lower = g_wpPaddleOut && ctl(HK_MODE_LOWER, wgi::RacingWheelButtons_PreviousGear);
                st.rx = WpAxis(lx);
                st.ry = WpAxis((up - down) * g_wpDpad);
                st.lx = WpAxis((right - left) * g_wpDpad);
                if (g_wpTriggers) {
                    st.rt = BYTE(gas * 255.f + 0.5f);
                    st.lt = BYTE(brake * 255.f + 0.5f);
                } else {
                    st.ly = WpAxis(gas - brake);
                }
                if (mode == 3) {
                    // Forzavista: nothing (FH3's has no camera height, GrayHorizon 2026-12-10; the left stick click FH4-6 use for it
                    // was followed by Forzavista closing)
                } else if (g_wpPaddleOut == 2) {
                    if (rise) st.rt = 255;
                    if (lower) st.lt = 255;
                } else {
                    if (rise) st.btn |= 0x0200;
                    if (lower) st.btn |= 0x0100;
                }
                static int nLog;
                if (now - lastLog >= 2000 && nLog < 60 && (st.lx || st.ly || st.rx || st.ry || st.lt || st.rt)) {
                    lastLog = now;
                    nLog++;
                    Log("wheel pad: wheel %.1f deg, gas %.2f, brake %.2f, d-pad 0x%X -> left %d,%d right %d,%d triggers %u,%u", deg, r.Throttle,
                        r.Brake, b & 0x3C, st.lx, st.ly, st.rx, st.ry, st.lt, st.rt);
                }
            }
        }
        AcquireSRWLockExclusive(&g_wpLock);
        g_wpStick = st;
        ReleaseSRWLockExclusive(&g_wpLock);
        static bool countsTold;
        if (!countsTold && now - started >= 180000) {
            countsTold = true;
            Log("wheel pad: in 3 minutes the game asked for the pad list %ld times and read the virtual pad %ld times", g_wpListAsks, g_wpPadReads);
        }
    }
}

// LoadHotkeys, before JoyStart: the settings, and the thread once
void WheelPadLoad(const wchar_t* ini)
{
    g_wpOn = GetPrivateProfileIntW(L"settings", L"wheel_pad", 0, ini) != 0;
    wchar_t w[32];
    GetPrivateProfileStringW(L"settings", L"wheel_pad_pedals", L"stick", w, 32, ini);
    g_wpTriggers = !_wcsicmp(w, L"triggers");
    GetPrivateProfileStringW(L"settings", L"wheel_pad_paddles", L"triggers", w, 32, ini);
    g_wpPaddleOut = !_wcsicmp(w, L"bumpers") ? 1 : (!_wcsicmp(w, L"off") || !wcscmp(w, L"0")) ? 0 : 2;
    auto num = [&](const wchar_t* key, float def, float lo, float hi) {
        wchar_t v[32];
        GetPrivateProfileStringW(L"settings", key, L"", v, 32, ini);
        float f = v[0] ? float(_wtof(v)) : def;
        return f < lo ? lo : f > hi ? hi : f;
    };
    g_wpAngle = num(L"wheel_pad_angle", 90.f, 10.f, 1080.f);
    g_wpDead = num(L"wheel_pad_deadzone", 2.f, 0.f, 45.f);
    g_wpPedalDead = num(L"wheel_pad_pedal_deadzone", 8.f, 0.f, 50.f) / 100.f;
    g_wpDpad = num(L"wheel_pad_dpad", 100.f, 10.f, 100.f) / 100.f;
    g_wpPadBound = false;
    for (int a = HK_PAD_A; a <= HK_PAD_RIGHT; a++) {
        if (!g_hot[a].empty()) Log("config: %ls takes controller buttons only - its keyboard keys do nothing", kHotDefs[a].key);
        g_wpPadBound = g_wpPadBound || !g_joy[a].empty();
    }
    if (WheelPadEnabled())
        Log("config: wheel pad (FH3: a Windows.Gaming.Input Gamepad of our own) - drone / photo mode %s (pedals to the %s, %.0f deg = full stick, "
            "dead zone %.1f deg, pedals %.0f%%, d-pad %.0f%%), paddles %s, pad buttons %s",
            g_wpOn ? "on" : "off", g_wpTriggers ? "triggers" : "left stick", g_wpAngle, g_wpDead, g_wpPedalDead * 100.f, g_wpDpad * 100.f,
            g_wpPaddleOut == 2 ? "RT / LT" : g_wpPaddleOut ? "RB / LB" : "off", g_wpPadBound ? "bound" : "none");
    static bool started;
    if (WheelPadEnabled() && !started) {
        started = true;
        CloseHandle(CreateThread(nullptr, 0, WheelPadThread, nullptr, 0, nullptr));
    }
}
