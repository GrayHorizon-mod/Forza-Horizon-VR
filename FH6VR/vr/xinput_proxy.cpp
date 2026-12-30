// xinput proxy: forwards every export to the real System32 DLL of the same name.
// The Steam games import XINPUT1_3.dll, the Game Pass ones XINPUT1_4.dll (FH6 by ordinal: 2 XInputGetState,
// 4 XInputGetCapabilities - the same ordinals as here). Dropping this next to the game exe under that name loads us;
// we forward to the System32 DLL we were named after (a Game Pass-only PC may not have xinput1_3 at all).
#include <windows.h>

void StartCamHooks(HMODULE self);   // camhook.cpp

static HMODULE g_real;

// Linux (Wine / Proton, GitHub #39, 2026-12-23): the launch option that loads this mod there (WINEDLLOVERRIDES
// "xinput1_3=n,b") goes by the file's name, so it also makes Wine take the system32 copy as it is - and Steam's DirectX
// setup puts Microsoft's own xinput1_3.dll there, which knows nothing of Wine's pads: every read said "not connected".
// xinput1_4.dll is always Wine's own, with the same functions.
void GhProxyLog(const char* text, unsigned long n);   // camhook.cpp
#ifndef GH_ON_WINE
#define GH_ON_WINE() (GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr)
#endif
static HMODULE WineXInput()
{
    if (!GH_ON_WINE()) return nullptr;
    wchar_t path[MAX_PATH];
    GetSystemDirectoryW(path, MAX_PATH);
    lstrcatW(path, L"\\xinput1_4.dll");
    HMODULE m = LoadLibraryW(path);
    if (m) GhProxyLog("xinput: running under Wine - the game's pad calls go to its xinput1_4.dll", 0);
    else GhProxyLog("xinput: running under Wine - xinput1_4.dll not loaded (error %lu), using the usual file", GetLastError());
    return m;
}

static FARPROC Real(LPCSTR name)
{
    if (!g_real) g_real = WineXInput();
    if (!g_real) {
        wchar_t self[MAX_PATH] = L"", path[MAX_PATH];
        HMODULE me = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&Real), &me);
        GetModuleFileNameW(me, self, MAX_PATH);
        const wchar_t* base = wcsrchr(self, L'\\');
        base = base ? base + 1 : self;
        GetSystemDirectoryW(path, MAX_PATH);
        lstrcatW(path, L"\\");
        lstrcatW(path, _wcsnicmp(base, L"xinput", 6) ? L"xinput1_3.dll" : base);
        g_real = LoadLibraryW(path);
    }
    return g_real ? GetProcAddress(g_real, name) : nullptr;
}

// Named exports keep the real signatures; ordinal-only ones (100-103) forward raw args.
#define FWD(ret, name, params, args, fail)                         \
    extern "C" ret WINAPI name params                              \
    {                                                              \
        using F = ret(WINAPI*) params;                             \
        static F fn = reinterpret_cast<F>(Real(#name));             \
        return fn ? fn args : fail;                                  \
    }

// GetState(Ex) and GetKeystroke: the game's pad readings, minus the buttons bound as mod hotkeys (ghjoy.inc)
void JoyXInputFilter(DWORD user, void* state);
bool JoyXInputKeyHidden(WORD vk);
// the wheel as a pad (ghwheelpad.inc): every GetState result goes there; on the virtual pad's slot it answers itself
DWORD JoyXInputPad(DWORD user, void* state, DWORD r);
bool JoyXInputPadSlot(DWORD user);
bool JoyXInputPadCaps(DWORD user, void* caps);

extern "C" DWORD WINAPI XInputGetState(DWORD i, void* s)
{
    using F = DWORD(WINAPI*)(DWORD, void*);
    static F fn = reinterpret_cast<F>(Real("XInputGetState"));
    DWORD r = fn ? fn(i, s) : ERROR_DEVICE_NOT_CONNECTED;
    if (r == ERROR_SUCCESS) JoyXInputFilter(i, s);
    return JoyXInputPad(i, s, r);
}

extern "C" DWORD WINAPI XInputSetState(DWORD i, void* v)
{
    using F = DWORD(WINAPI*)(DWORD, void*);
    static F fn = reinterpret_cast<F>(Real("XInputSetState"));
    DWORD r = fn ? fn(i, v) : ERROR_DEVICE_NOT_CONNECTED;
    return r != ERROR_SUCCESS && JoyXInputPadSlot(i) ? ERROR_SUCCESS : r;   // the virtual pad: rumble goes nowhere
}

extern "C" DWORD WINAPI XInputGetCapabilities(DWORD i, DWORD f, void* c)
{
    using F = DWORD(WINAPI*)(DWORD, DWORD, void*);
    static F fn = reinterpret_cast<F>(Real("XInputGetCapabilities"));
    DWORD r = fn ? fn(i, f, c) : ERROR_DEVICE_NOT_CONNECTED;
    return r != ERROR_SUCCESS && JoyXInputPadCaps(i, c) ? ERROR_SUCCESS : r;   // the virtual pad
}
FWD(DWORD, XInputGetDSoundAudioDeviceGuids, (DWORD i, GUID* r, GUID* c), (i, r, c), ERROR_DEVICE_NOT_CONNECTED)
FWD(DWORD, XInputGetBatteryInformation, (DWORD i, BYTE t, void* b), (i, t, b), ERROR_DEVICE_NOT_CONNECTED)
extern "C" DWORD WINAPI XInputGetKeystroke(DWORD i, DWORD r, void* k)
{
    using F = DWORD(WINAPI*)(DWORD, DWORD, void*);
    static F fn = reinterpret_cast<F>(Real("XInputGetKeystroke"));
    if (!fn) return ERROR_DEVICE_NOT_CONNECTED;
    for (int n = 0; n < 32; n++) {   // skip the keystrokes of hidden buttons
        DWORD res = fn(i, r, k);
        if (res == ERROR_DEVICE_NOT_CONNECTED && JoyXInputPadSlot(i)) return ERROR_EMPTY;   // the virtual pad: no keystrokes
        if (res != ERROR_SUCCESS || !k || !JoyXInputKeyHidden(*static_cast<WORD*>(k))) return res;
    }
    return ERROR_EMPTY;
}

extern "C" void WINAPI XInputEnable(BOOL enable)
{
    using F = void(WINAPI*)(BOOL);
    static F f = reinterpret_cast<F>(Real("XInputEnable"));
    if (f) f(enable);
}

#define FWD_ORD(name, ord)                                                     \
    extern "C" DWORD WINAPI name(void* a, void* b, void* c, void* d)           \
    {                                                                          \
        using F = DWORD(WINAPI*)(void*, void*, void*, void*);                  \
        static F f = reinterpret_cast<F>(Real(MAKEINTRESOURCEA(ord)));         \
        return f ? f(a, b, c, d) : ERROR_DEVICE_NOT_CONNECTED;                 \
    }

extern "C" DWORD WINAPI XInputGetStateEx(DWORD i, void* s)   // the same layout as GetState, plus the guide button
{
    using F = DWORD(WINAPI*)(DWORD, void*);
    static F f = reinterpret_cast<F>(Real(MAKEINTRESOURCEA(100)));
    DWORD r = f ? f(i, s) : ERROR_DEVICE_NOT_CONNECTED;
    if (r == ERROR_SUCCESS) JoyXInputFilter(i, s);
    return JoyXInputPad(i, s, r);
}
FWD_ORD(XInputWaitForGuideButton, 101)
FWD_ORD(XInputCancelGuideButtonWait, 102)
FWD_ORD(XInputPowerOffController, 103)

void GhExitNote(bool processEnding);   // camhook (ghcrash.inc): who closed the game
BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_DETACH) GhExitNote(reserved != nullptr);
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        // loaded by rundll32 = the headset probe helper (xrhook FhvrProbe): nothing to hook there
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* name = wcsrchr(exe, L'\\');
        if (name && !_wcsicmp(name + 1, L"rundll32.exe")) return TRUE;
        StartCamHooks(inst);
    }
    return TRUE;
}
