// ghwheelpad.inc - the wheel as an Xbox pad (2026-12-10, FH6 first; players asked to fly the drone and work photo mode
// from the wheel instead of keeping a pad around). camhook includes it right after ghjoy.inc, inside its anonymous
// namespace; the GH_JOY_HELD / GH_PAD_* hooks in ghjoy.inc and the xinput proxy's exports lead here.
//
// No driver: the game reads its pads through XInput, which is our own proxy (and, on Steam, the overlay's hook in front
// of our export, which still ends in ours). The proxy answers for one pad slot nobody is plugged into with a reading
// made here, and XInputGetCapabilities says a gamepad is there.
//
// Two independent switches:
//  * [settings] wheel_pad=1 - while the drone ('CopterHud'), photo mode ('PhotoMode') or Forzavista ('Autovista') is up
//    (layout since 2026-12-10 evening, GrayHorizon's: gas minus brake = left stick forward / back, steering = right stick left /
//    right, d-pad up / down = right stick up / down, d-pad left / right = left stick left / right; the paddles = up /
//    down as RB / LB or RT / LT, wheel_pad_paddles = bumpers | triggers | off; [hotkeys] mode_up / mode_down / mode_left /
//    mode_right / mode_rise / mode_lower take any buttons or hat directions instead of the wheel's d-pad and paddles,
//    hidden from the game only while a mode is up). Before that:
//    steering = left stick X, gas minus brake = left stick Y (wheel_pad_pedals=triggers: gas RT, brake LT instead),
//    the wheel's d-pad = the right stick. Meanwhile the game's own reading of that wheel has its axes frozen where they
//    were when the mode started and its d-pad centred, so the wheel does not also drive / steer the game.
//    Read through Windows.Gaming.Input's RacingWheel (the driver's own steering / pedal mapping, no axis numbers).
//  * [hotkeys] pad_a / pad_b / pad_x / pad_y / pad_lb / pad_rb / pad_back / pad_start / pad_ls / pad_rs / pad_lt / pad_rt /
//    pad_up / pad_down / pad_left / pad_right (the d-pad, 2026-12-21) = <device>:B<n>
//    (2026-12-10: GrayHorizon - the right stick click is the drone's turbo, Back hides photo mode's interface)
//    (any of them, always on): that button is hidden from the
//    game and is the pad's A / B / X / Y instead. Keyboard keys are not taken for these.
// Tuning: wheel_pad_angle (degrees of wheel turn for a full stick, default 90), wheel_pad_deadzone (degrees, 2),
// wheel_pad_pedal_deadzone (percent, 5), wheel_pad_dpad (right stick tilt from the d-pad, percent, 100),
// wheel_pad_slot (1-4, 0 = automatic: the last free one).
// The shift paddles (2026-12-10, GrayHorizon: "right bumper and left bumper for up and down, right goes up"): in the modes the
// right paddle is RB and the left one LB (wheel_pad_paddles=0: not). Which of the game's raw buttons they are is learnt
// from the first press (a raw button going down within 150 ms of RacingWheel's NextGear / PreviousGear), and from then on
// hidden from the game while a mode is up - the very first press may still shift a gear.

bool g_wpOn;                    // wheel_pad=1 (drone + photo mode)
bool g_wpTriggers;              // wheel_pad_pedals=triggers
bool g_wpPaddles = true;        // wheel_pad_paddles (default 1): the shift paddles are RB / LB in the modes
// When the pad is plugged in (2026-12-10): wheel_pad_connect=always (default): from the start. =auto: only while a mode
// is up, a pad button is held, and kWpLingerMs after - tried when the car stopped driving, but the game shows "controller
// disconnected" at every unplug, and a wheel plus a real pad drive fine together (GrayHorizon), so the pad was not the cause.
bool g_wpAlways;
constexpr ULONGLONG kWpLingerMs = 3000;
volatile ULONGLONG g_wpLastUse;
volatile LONG g_wpPaddleRaw[2] = {-1, -1};   // the game's raw button of the left / right paddle (learnt), -1 not yet
volatile LONG g_wpRawRise = -1;              // the game's last raw button to go down in a mode, and when
volatile ULONGLONG g_wpRawRiseAt;
float g_wpAngle = 90.f, g_wpDead = 2.f, g_wpPedalDead = 0.05f, g_wpDpad = 1.f;
int g_wpSlotCfg;                // wheel_pad_slot - 1, or -1 automatic
bool g_wpPadBound;              // a pad_a .. pad_rs binding exists
constexpr int kWpBtns = HK_PAD_RIGHT - HK_PAD_A + 1;
volatile LONG g_wpHeld[kWpBtns];   // A B X Y LB RB Back Start LS RS LT RT, d-pad up down left right: wheel buttons holding each down
constexpr int kWpModeCtl = HK_MODE_RB - HK_MODE_UP + 1;
volatile LONG g_wpModeHeld[kWpModeCtl];   // mode_up / down / left / right / rise / lower / hide_ui / lb / rb: buttons holding each
int g_wpPaddleOut = 2;          // wheel_pad_paddles: 0 off, 1 bumpers (RB up, LB down), 2 triggers (RT up, LT down; the default
                                // since 2026-12-10 - GrayHorizon: the drone climbs on RT, descends on LT; RB is turbo / stabilize)
volatile LONG g_wpMode;         // 0 none, 1 drone, 2 photo mode (wheel_pad on)
volatile LONG g_wpEpoch;        // + 1 each time a mode starts (the game's wheel reading freezes anew)
DWORD g_wpThreadId;             // our own RacingWheel reads pass the freeze untouched
volatile USHORT g_wpVid, g_wpPid;   // the RacingWheel we read (its RawGameController ids)
volatile LONG g_wpSlot = -1;    // the XInput user index the pad answers on
volatile LONG g_wpRealConn[4];  // a real pad answered on that index last time
volatile LONG g_wpReads[4], g_wpReadsOk[4], g_wpOurReads;   // the game's XInput reads per index (the 3-minute log)
volatile LONG g_wpFront[4], g_wpCaps[4];   // reads per index through a hook in front of ours (all the game makes), caps asks

struct WpStick { SHORT lx, ly, rx, ry; BYTE lt, rt; WORD btn; };   // btn: the paddles' LB / RB
SRWLOCK g_wpLock = SRWLOCK_INIT;
WpStick g_wpStick;              // the wheel's part of the pad (zero outside the modes)

bool WheelPadEnabled() { return g_wpOn || g_wpPadBound; }

// ghjoy.inc JoyEdge: a button of action a went down / up
void WheelPadHeld(int a, bool down)
{
    volatile LONG* n = a >= HK_PAD_A && a <= HK_PAD_RIGHT ? &g_wpHeld[a - HK_PAD_A]
                     : a >= HK_MODE_UP && a <= HK_MODE_RB ? &g_wpModeHeld[a - HK_MODE_UP] : nullptr;
    if (!n) return;
    if (down) InterlockedIncrement(n);
    else if (InterlockedDecrement(n) < 0) InterlockedExchange(n, 0);
}

// ghjoy.inc JoyWgiRead: the game's reading of a controller. While a mode is up, the RacingWheel's axes stay where they
// were when it started and its switches (the d-pad) read centred. Per controller object: the Fanatec is two of them with
// the same USB ids (12 axes / 4 switches and 8 axes / 1 switch, 2026-12-10) - one shared snapshot pasted one's axes
// into the other's reading.
struct WpRawDev { void* self; LONG epoch; UINT32 snapN; DOUBLE snap[32]; bool prev[128]; };
WpRawDev g_wpRawDevs[6];
void WheelPadRaw(void* self, USHORT vid, USHORT pid, UINT32 nb, void* b, UINT32 ns, void* sw, UINT32 na, DOUBLE* a)
{
    if (!g_wpOn || GetCurrentThreadId() == g_wpThreadId) return;
    if (!g_wpMode || vid != g_wpVid || pid != g_wpPid) return;
    WpRawDev* d = nullptr;
    for (auto& e : g_wpRawDevs)
        if (e.self == self || !e.self) {
            if (!e.self) e.self = self, e.epoch = -1;
            d = &e;
            break;
        }
    if (!d) return;
    // the paddles: the last raw button to go down (for the learning), then the learnt ones hidden
    auto* btns = static_cast<boolean*>(b);
    bool* prev = d->prev;
    for (UINT32 i = 0; btns && i < nb && i < 128; i++) {
        bool down = btns[i] != 0;
        if (down && !prev[i]) {
            g_wpRawRiseAt = GetTickCount64();
            InterlockedExchange(&g_wpRawRise, LONG(i));
        }
        prev[i] = down;
    }
    for (int k = 0; k < 2 && btns && g_wpPaddles; k++) {
        LONG i = g_wpPaddleRaw[k];
        if (i >= 0 && UINT32(i) < nb) btns[i] = false;
    }
    LONG e = g_wpEpoch;
    if (e != d->epoch && a) {
        d->epoch = e;
        d->snapN = na < 32 ? na : 32;
        memcpy(d->snap, a, d->snapN * sizeof(DOUBLE));
        Log("wheel pad: the game's reading of %04X:%04X (%u axes, %u switches) frozen while the mode is up", vid, pid, na, ns);
    }
    if (a)
        for (UINT32 i = 0; i < na && i < d->snapN; i++) a[i] = d->snap[i];
    auto* s = static_cast<wgi::GameControllerSwitchPosition*>(sw);
    for (UINT32 i = 0; s && i < ns; i++) s[i] = wgi::GameControllerSwitchPosition_Center;
}

// ghjoy.inc DiState / DiData: FH4 reads its wheel through DirectInput (2026-12-10 port). The same freeze as WheelPadRaw:
// the axes stay where they were when the mode started, the first POV reads centred, the learnt paddles are hidden; and
// the paddle learning watches the buttons going down.
bool WheelPadDiDev(USHORT vid, USHORT pid) { return g_wpOn && vid && vid == g_wpVid && pid == g_wpPid; }
struct WpDiDev { void* self; LONG epoch; int n; LONG snap[16]; bool prev[128]; };
WpDiDev g_wpDiDevs[6];
void WheelPadDi(void* self, USHORT vid, USHORT pid, BYTE* d, DWORD cb, const DWORD* axisOfs, int nAxes, const DWORD* btnOfs, DWORD povOfs)
{
    if (!WheelPadDiDev(vid, pid)) return;
    WpDiDev* w = nullptr;
    for (auto& e : g_wpDiDevs)
        if (e.self == self || !e.self) {
            if (!e.self) e.self = self, e.epoch = -1;
            w = &e;
            break;
        }
    if (!w) return;
    for (int i = 0; i < 128; i++) {   // the last button to go down (the paddle learning)
        DWORD o = btnOfs[i];
        if (o == 0xFFFFFFFF || o >= cb) continue;
        bool down = (d[o] & 0x80) != 0;
        if (down && !w->prev[i] && g_wpMode) {
            g_wpRawRiseAt = GetTickCount64();
            InterlockedExchange(&g_wpRawRise, LONG(i));
        }
        w->prev[i] = down;
    }
    if (!g_wpMode) return;
    for (int k = 0; k < 2 && g_wpPaddles; k++) {
        LONG i = g_wpPaddleRaw[k];
        if (i >= 0 && i < 128 && btnOfs[i] != 0xFFFFFFFF && btnOfs[i] < cb) d[btnOfs[i]] = 0;
    }
    LONG e = g_wpEpoch;
    if (e != w->epoch) {
        w->epoch = e;
        w->n = nAxes < 16 ? nAxes : 16;
        for (int i = 0; i < w->n; i++)
            if (axisOfs[i] + 4 <= cb) memcpy(&w->snap[i], d + axisOfs[i], 4);
        Log("wheel pad: the game's DirectInput reading of %04X:%04X (%d axes) frozen while the mode is up", vid, pid, nAxes);
    }
    for (int i = 0; i < w->n && i < nAxes; i++)
        if (axisOfs[i] + 4 <= cb) memcpy(d + axisOfs[i], &w->snap[i], 4);
    if (povOfs != 0xFFFFFFFF && povOfs + 4 <= cb) {
        DWORD c = 0xFFFFFFFF;
        memcpy(d + povOfs, &c, 4);
    }
}

// a buffered DirectInput event of the wheel to drop while a mode is up: axes, the POV, the learnt paddles
bool WheelPadDiEvent(USHORT vid, USHORT pid, DWORD ofs, const DWORD* axisOfs, int nAxes, const DWORD* btnOfs, DWORD povOfs)
{
    if (!g_wpMode || !WheelPadDiDev(vid, pid)) return false;
    if (ofs == povOfs) return true;
    for (int i = 0; i < nAxes; i++)
        if (axisOfs[i] == ofs) return true;
    for (int k = 0; k < 2 && g_wpPaddles; k++) {
        LONG i = g_wpPaddleRaw[k];
        if (i >= 0 && i < 128 && btnOfs[i] == ofs) return true;
    }
    return false;
}

// the user index the pad is on: the configured one, or the last index no real pad answers on
LONG WheelPadPickSlot()
{
    if (g_wpSlotCfg >= 0) return g_wpSlotCfg;
    for (LONG i = 3; i >= 0; i--)
        if (!g_wpRealConn[i]) return i;
    return -1;
}

// the pad is plugged in now (wheel_pad_connect)
bool WheelPadLive()
{
    if (g_wpAlways) return true;
    ULONGLONG now = GetTickCount64();
    bool use = g_wpMode != 0;
    for (int i = 0; i < kWpBtns && !use; i++) use = g_wpHeld[i] > 0;
    if (use) g_wpLastUse = now;
    bool live = use || (g_wpLastUse && now - g_wpLastUse < kWpLingerMs);
    static volatile LONG was = -1;
    if (InterlockedExchange(&was, live) != LONG(live)) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 100) Log("wheel pad: the virtual pad is %s", live ? "plugged in" : "unplugged (the wheel drives the game alone)");
    }
    return live;
}

bool WheelPadSlot(DWORD user)
{
    if (!WheelPadEnabled() || user > 3) return false;
    LONG slot = g_wpSlot;
    if (slot < 0 || g_wpRealConn[slot]) {   // first use, or a real pad took it: pick again
        LONG now = WheelPadPickSlot();
        if (now != slot) {
            InterlockedExchange(&g_wpSlot, now);
            if (now >= 0) Log("wheel pad: the virtual pad is XInput pad %ld%s", now + 1, g_wpSlotCfg >= 0 ? " (wheel_pad_slot)" : "");
            else Log("wheel pad: every XInput slot has a real pad - no virtual pad");
            slot = now;
        }
    }
    return slot == LONG(user) && !g_wpRealConn[user] && WheelPadLive();
}

// Every XInputGetState(Ex) result of the game's (real: the call went to the system's XInput, so r says whether a real
// pad is there; otherwise it came back through another hook). On the pad's slot with no real pad: our reading.
DWORD WheelPadXi(DWORD user, void* state, DWORD r, bool real)
{
    if (user < 4 && !real) InterlockedIncrement(&g_wpFront[user]);
    if (user < 4 && real) {
        InterlockedExchange(&g_wpRealConn[user], r == ERROR_SUCCESS);
        InterlockedIncrement(&g_wpReads[user]);
        if (r == ERROR_SUCCESS) InterlockedIncrement(&g_wpReadsOk[user]);
    }
    if (r == ERROR_SUCCESS || !state || !WheelPadSlot(user)) return r;
    InterlockedIncrement(&g_wpOurReads);
    static const WORD kBits[kWpBtns] = {0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080, 0, 0,   // (LT RT: below)
                                       0x0001, 0x0002, 0x0004, 0x0008};   // d-pad (2026-12-21)
    WORD btn = 0;
    for (int i = 0; i < kWpBtns; i++)
        if (g_wpHeld[i] > 0) btn |= kBits[i];
    AcquireSRWLockShared(&g_wpLock);
    WpStick st = g_wpStick;
    ReleaseSRWLockShared(&g_wpLock);
    btn |= st.btn;
    if (g_wpMode) {   // the modes' own buttons (2026-12-10): hide the user interface, LB, RB
        if (g_wpModeHeld[HK_MODE_HIDE_UI - HK_MODE_UP] > 0) btn |= 0x0020;
        if (g_wpModeHeld[HK_MODE_LB - HK_MODE_UP] > 0) btn |= 0x0100;
        if (g_wpModeHeld[HK_MODE_RB - HK_MODE_UP] > 0) btn |= 0x0200;
    }
    if (g_wpHeld[HK_PAD_LT - HK_PAD_A] > 0) st.lt = 255;   // pad_lt / pad_rt: the trigger all the way
    if (g_wpHeld[HK_PAD_RT - HK_PAD_A] > 0) st.rt = 255;
    // XINPUT_STATE: dwPacketNumber, then XINPUT_GAMEPAD { wButtons, bLeftTrigger, bRightTrigger, sThumbLX/LY/RX/RY }
    BYTE* p = static_cast<BYTE*>(state);
    static DWORD packet = 1;
    static WORD lastBtn;
    static WpStick last;
    if (btn != lastBtn || memcmp(&st, &last, sizeof(st))) {
        packet++;
        lastBtn = btn;
        last = st;
    }
    memcpy(p, &packet, 4);
    memcpy(p + 4, &btn, 2);
    p[6] = st.lt;
    p[7] = st.rt;
    memcpy(p + 8, &st.lx, 2);
    memcpy(p + 10, &st.ly, 2);
    memcpy(p + 12, &st.rx, 2);
    memcpy(p + 14, &st.ry, 2);
    static volatile LONG told;
    if (!InterlockedExchange(&told, 1)) Log("wheel pad: the game reads the virtual pad (XInput pad %lu)", user + 1);
    static WORD loggedBtn;
    if (btn && btn != loggedBtn) {
        static volatile LONG n;
        if (InterlockedIncrement(&n) <= 40) Log("wheel pad: the game read pad buttons 0x%04X", btn);
    }
    loggedBtn = btn;
    return ERROR_SUCCESS;
}

// GetCapabilities with no real pad there: on the virtual pad's slot, an Xbox pad's capabilities
bool WheelPadCaps(DWORD user, void* caps)
{
    if (user < 4) InterlockedIncrement(&g_wpCaps[user]);
    if (!caps || !WheelPadSlot(user)) return false;
    // XINPUT_CAPABILITIES { Type GAMEPAD, SubType GAMEPAD, Flags, Gamepad (what it has), Vibration }
    BYTE* p = static_cast<BYTE*>(caps);
    memset(p, 0, 20);
    p[0] = 1;
    p[1] = 1;
    const WORD btn = 0xF3FF;
    memcpy(p + 4, &btn, 2);
    p[6] = p[7] = 0xFF;
    const SHORT full = 0x7FC0;
    for (int k = 0; k < 4; k++) memcpy(p + 8 + 2 * k, &full, 2);
    memset(p + 16, 0xFF, 4);
    static volatile LONG told;
    if (!InterlockedExchange(&told, 1)) Log("wheel pad: the game asked what XInput pad %lu is - an Xbox pad", user + 1);
    return true;
}

SHORT WpAxis(float v)
{
    if (v > 1.f) v = 1.f;
    if (v < -1.f) v = -1.f;
    return SHORT(v * 32767.f);
}

// Every RacingWheel Windows lists (up to 4), with the USB ids of the first (for the freeze). A wheel can be listed twice:
// the Fanatec is two devices with the same ids, one of them always reading zero, in either order (2026-12-10).
constexpr int kWpWheels = 4;
int WheelPadFind(wgi::IRacingWheel** wheels)
{
    HSTRING cls = nullptr;
    const wchar_t* name = RuntimeClass_Windows_Gaming_Input_RacingWheel;
    WindowsCreateString(name, UINT32(wcslen(name)), &cls);
    wgi::IRacingWheelStatics* st = nullptr;
    HRESULT hr = RoGetActivationFactory(cls, __uuidof(wgi::IRacingWheelStatics), reinterpret_cast<void**>(&st));
    WindowsDeleteString(cls);
    if (FAILED(hr) || !st) return 0;
    ABI::Windows::Foundation::Collections::IVectorView<wgi::RacingWheel*>* list = nullptr;
    unsigned count = 0;
    int n = 0;
    if (SUCCEEDED(st->get_RacingWheels(&list)) && list) {
        list->get_Size(&count);
        for (unsigned i = 0; i < count && n < kWpWheels; i++)
            if (SUCCEEDED(list->GetAt(i, &wheels[n])) && wheels[n]) n++;
        list->Release();
    }
    st->Release();
    if (!n) return 0;
    wgi::IRacingWheel* wheel = wheels[0];
    // its ids, through RawGameController.FromGameController
    USHORT vid = 0, pid = 0;
    WindowsCreateString(RuntimeClass_Windows_Gaming_Input_RawGameController,
                        UINT32(wcslen(RuntimeClass_Windows_Gaming_Input_RawGameController)), &cls);
    wgi::IRawGameControllerStatics* rs = nullptr;
    if (SUCCEEDED(RoGetActivationFactory(cls, __uuidof(wgi::IRawGameControllerStatics), reinterpret_cast<void**>(&rs))) && rs) {
        wgi::IGameController* gc = nullptr;
        wgi::IRawGameController* raw = nullptr;
        if (SUCCEEDED(wheel->QueryInterface(__uuidof(wgi::IGameController), reinterpret_cast<void**>(&gc))) && gc &&
            SUCCEEDED(rs->FromGameController(gc, &raw)) && raw) {
            raw->get_HardwareVendorId(&vid);
            raw->get_HardwareProductId(&pid);
            raw->Release();
        }
        if (gc) gc->Release();
        rs->Release();
    }
    WindowsDeleteString(cls);
    DOUBLE maxAngle = 0;
    wheel->get_MaxWheelAngle(&maxAngle);
    g_wpVid = vid;
    g_wpPid = pid;
    Log("wheel pad: reading racing wheel %04X:%04X (%u wheel(s) listed - the one that moves is used; its full turn %.0f degrees)", vid, pid,
        count, maxAngle);
    return n;
}

DWORD WINAPI WheelPadThread(LPVOID)
{
    g_wpThreadId = GetCurrentThreadId();
    RoInitialize(RO_INIT_MULTITHREADED);
    wgi::IRacingWheel* wheels[kWpWheels] = {};
    int nWheels = 0, active = 0;            // the listed wheels; the one in use: the last to move
    ULONGLONG moved[kWpWheels] = {};
    wgi::RacingWheelReading last[kWpWheels] = {};
    wgi::IRacingWheel* wheel = nullptr;     // wheels[active] (or none)
    DOUBLE maxAngle = 900;
    auto dropWheels = [&] {
        for (int i = 0; i < nWheels; i++) wheels[i]->Release();
        nWheels = active = 0;
        wheel = nullptr;
        memset(moved, 0, sizeof(moved));
        memset(last, 0, sizeof(last));
    };
    ULONGLONG wgiAt = 0, lastFind = 0, lastLog = 0;
    char lastScene[64] = "";
    for (;;) {
        Sleep(4);
        ULONGLONG now = GetTickCount64();
        // the mode, from the game's UI scene
        char sc[64] = "";
        LONG mode = 0;
        if (g_wpOn && ReadUiScene(sc, sizeof(sc))) {
            mode = !strcmp(sc, "CopterHud") ? 1 : strstr(sc, "PhotoMode") ? 2 : strstr(sc, "Autovista") ? 3 : 0;
            if (strcmp(sc, lastScene)) {   // (the test build: which scenes photo mode goes through)
                static int n;
                if (n++ < 200) Log("wheel pad: UI scene '%s'%s", sc, mode == 1 ? " - drone" : mode == 2 ? " - photo mode" : mode == 3 ? " - Forzavista" : "");
                strcpy_s(lastScene, sc);
            }
        } else if (g_wpOn) {
            mode = g_wpMode;   // caught mid-change: as it was
        }
        if (mode != g_wpMode) {
            if (mode) InterlockedIncrement(&g_wpEpoch);
            if (mode && wheel) {   // the wheel again: a wheel that reconnected (the Fanatec does while the game starts)
                dropWheels();      // leaves a stale object that reads all zeros (2026-12-10)
                lastFind = 0;
            }
            InterlockedExchange(&g_wpMode, mode);
            Log("wheel pad: %s", mode == 1 ? "drone - the wheel is the pad's sticks" : mode == 2 ? "photo mode - the wheel is the pad's sticks"
                                                                                       : mode == 3 ? "Forzavista - the wheel is the pad's sticks"
                                                                                       : "the wheel is the wheel again");
        }
        // the wheel: once the game has Windows.Gaming.Input, plus 5 s (asking early lost FH5 Game Pass its wheel)
        if (!wgiAt && GetModuleHandleW(L"Windows.Gaming.Input.dll")) wgiAt = now;
        // (FH4 never loads Windows.Gaming.Input itself - it reads the wheel through DirectInput: ask it after 15 s anyway)
        static const ULONGLONG threadStart = now;
        bool wgiOk = (wgiAt && now - wgiAt >= 5000) || now - threadStart >= 15000;
        if (g_wpOn && !wheel && wgiOk && (!lastFind || now - lastFind >= 5000)) {
            lastFind = now;
            nWheels = WheelPadFind(wheels);
            if (nWheels) {
                wheel = wheels[0];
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
            // read them all; use the one that moved last (a dead duplicate never moves)
            wgi::RacingWheelReading r{};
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
                wheel->get_MaxWheelAngle(&maxAngle);
                if (maxAngle < 90) maxAngle = 900;
                Log("wheel pad: listed wheel %d moves - reading that one", active + 1);
            }
            r = last[active];
            if (failed[active]) {   // unplugged: look for it again
                dropWheels();
                g_wpVid = g_wpPid = 0;
                Log("wheel pad: the racing wheel stopped answering - looking for it again");
            } else {
                float deg = float(r.Wheel * maxAngle * 0.5), mag = fabsf(deg);
                static LONG loggedEpoch = -1;   // each mode's first reading (a stale wheel reads all zeros)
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
                // the d-pad and up / down: the mode_* bindings where set, else the wheel's own d-pad and paddles
                auto ctl = [&](int a, UINT32 flag) {
                    return g_joy[a].empty() ? (b & flag) != 0 : g_wpModeHeld[a - HK_MODE_UP] > 0;
                };
                float up = ctl(HK_MODE_UP, wgi::RacingWheelButtons_DPadUp) ? 1.f : 0.f;
                float down = ctl(HK_MODE_DOWN, wgi::RacingWheelButtons_DPadDown) ? 1.f : 0.f;
                float left = ctl(HK_MODE_LEFT, wgi::RacingWheelButtons_DPadLeft) ? 1.f : 0.f;
                float right = ctl(HK_MODE_RIGHT, wgi::RacingWheelButtons_DPadRight) ? 1.f : 0.f;
                bool rise = g_wpPaddleOut && ctl(HK_MODE_RISE, wgi::RacingWheelButtons_NextGear);
                bool lower = g_wpPaddleOut && ctl(HK_MODE_LOWER, wgi::RacingWheelButtons_PreviousGear);
                st.rx = WpAxis(lx);                          // steering: rotate
                st.ry = WpAxis((up - down) * g_wpDpad);      // d-pad up / down
                st.lx = WpAxis((right - left) * g_wpDpad);   // d-pad left / right: sideways
                if (g_wpTriggers) {
                    st.rt = BYTE(gas * 255.f + 0.5f);
                    st.lt = BYTE(brake * 255.f + 0.5f);
                } else {
                    st.ly = WpAxis(gas - brake);             // forward / back
                }
                if (mode == 3) {
                    // Forzavista (GrayHorizon 2026-12-10): its camera height is a toggle on the left stick click - either one
                    if (rise || lower) st.btn |= 0x0040;
                } else if (g_wpPaddleOut == 2) {
                    if (rise) st.rt = 255;
                    if (lower) st.lt = 255;
                } else {
                    if (rise) st.btn |= 0x0200;
                    if (lower) st.btn |= 0x0100;
                }
                // which raw buttons the wheel's own paddles are (hidden from the game in the modes), when not rebound
                if (g_wpPaddles && g_joy[HK_MODE_RISE].empty() && g_joy[HK_MODE_LOWER].empty()) {
                    static UINT32 prevB;
                    static ULONGLONG flagAt[2];
                    for (int k = 0; k < 2; k++) {
                        UINT32 f = k ? wgi::RacingWheelButtons_NextGear : wgi::RacingWheelButtons_PreviousGear;
                        if ((b & f) && !(prevB & f)) flagAt[k] = now;
                        LONG raw = g_wpRawRise;
                        ULONGLONG at = g_wpRawRiseAt;
                        if (g_wpPaddleRaw[k] < 0 && flagAt[k] && now - flagAt[k] < 150 && raw >= 0 && raw != g_wpPaddleRaw[1 - k] &&
                            (at > flagAt[k] ? at - flagAt[k] : flagAt[k] - at) < 150) {
                            InterlockedExchange(&g_wpPaddleRaw[k], raw);
                            Log("wheel pad: the %s paddle is the wheel's B%ld - hidden from the game in the modes from now on", k ? "right" : "left", raw + 1);
                        }
                    }
                    prevB = b;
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
        // the game's XInput reads per index after 3 minutes (does it ask the empty slots? how often?)
        static ULONGLONG started = now;
        static bool countsTold;
        if (!countsTold && now - started >= 180000) {
            countsTold = true;
            Log("wheel pad: the game's XInput reads in 3 minutes (real pad answered): 1: %ld (%ld), 2: %ld (%ld), 3: %ld (%ld), 4: %ld (%ld); "
                "the virtual pad (XInput pad %ld) answered %ld", g_wpReads[0], g_wpReadsOk[0], g_wpReads[1], g_wpReadsOk[1], g_wpReads[2],
                g_wpReadsOk[2], g_wpReads[3], g_wpReadsOk[3], g_wpSlot + 1, g_wpOurReads);
            Log("wheel pad: in front of other hooks: reads 1: %ld, 2: %ld, 3: %ld, 4: %ld; capability asks 1: %ld, 2: %ld, 3: %ld, 4: %ld",
                g_wpFront[0], g_wpFront[1], g_wpFront[2], g_wpFront[3], g_wpCaps[0], g_wpCaps[1], g_wpCaps[2], g_wpCaps[3]);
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
    g_wpPaddleOut = !_wcsicmp(w, L"bumpers") ? 1 : (!_wcsicmp(w, L"off") || !wcscmp(w, L"0")) ? 0 : 2;   // (an old 1 = on: triggers now)
    g_wpPaddles = g_wpPaddleOut != 0;
    GetPrivateProfileStringW(L"settings", L"wheel_pad_connect", L"always", w, 32, ini);
    g_wpAlways = _wcsicmp(w, L"auto") != 0;
    auto num = [&](const wchar_t* key, float def, float lo, float hi) {
        wchar_t v[32];
        GetPrivateProfileStringW(L"settings", key, L"", v, 32, ini);
        float f = v[0] ? float(_wtof(v)) : def;
        return f < lo ? lo : f > hi ? hi : f;
    };
    g_wpAngle = num(L"wheel_pad_angle", 90.f, 10.f, 1080.f);
    g_wpDead = num(L"wheel_pad_deadzone", 2.f, 0.f, 45.f);
    g_wpPedalDead = num(L"wheel_pad_pedal_deadzone", 8.f, 0.f, 50.f) / 100.f;   // (5 let a resting 0.05-0.06 gas creep)
    g_wpDpad = num(L"wheel_pad_dpad", 100.f, 10.f, 100.f) / 100.f;
    int slot = GetPrivateProfileIntW(L"settings", L"wheel_pad_slot", 0, ini);
    g_wpSlotCfg = slot >= 1 && slot <= 4 ? slot - 1 : -1;
    g_wpPadBound = false;
    for (int a = HK_PAD_A; a <= HK_PAD_RIGHT; a++) {
        if (!g_hot[a].empty()) Log("config: %ls takes controller buttons only - its keyboard keys do nothing", kHotDefs[a].key);
        g_wpPadBound = g_wpPadBound || !g_joy[a].empty();
    }
    if (WheelPadEnabled())
        Log("config: wheel pad - drone / photo mode / Forzavista %s (pedals to the %s, %.0f deg = full stick, dead zone %.1f deg, pedals %.0f%%, d-pad %.0f%%), "
            "paddles %s, pad buttons %s, slot %s, plugged in %s",
            g_wpOn ? "on" : "off", g_wpTriggers ? "triggers" : "left stick", g_wpAngle, g_wpDead, g_wpPedalDead * 100.f, g_wpDpad * 100.f,
            g_wpPaddleOut == 2 ? "RT / LT" : g_wpPaddleOut ? "RB / LB" : "off", g_wpPadBound ? "bound" : "none", g_wpSlotCfg >= 0 ? "set" : "automatic", g_wpAlways ? "always" : "only when used");
    static bool started;
    if (g_wpOn && !started) {
        started = true;
        CloseHandle(CreateThread(nullptr, 0, WheelPadThread, nullptr, 0, nullptr));
    }
}
