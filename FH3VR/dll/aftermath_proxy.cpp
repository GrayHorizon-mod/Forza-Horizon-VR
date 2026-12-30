// GFSDK_Aftermath_Lib_UWP.x64.dll stand-in: FH3 (forza_x64_release_final.exe) loads NVIDIA's Aftermath library at
// start, so this file in its place loads us. Its 9 exports go on to the real one, renamed gfsdk_orig.dll
// (the linker lines below, as in the probe; gh3vr.def has FhvrProbe). FH3 has no xinput import (it reads pads through Windows.Gaming.Input), hence not FH4's xinput1_3.dll.
// Proven by the FH3 probes v7-v10 (FH3VR/probe): loaded at start, before FH3 makes its D3D12 device and swapchain.
#include <windows.h>
#include <unknwn.h>

void StartCamHooks(HMODULE self);   // camhook.cpp

// The C runtime's invalid-parameter stop (0xC0000409 at _invoke_watson): the first FH3 run (2026-10-28) died there
// before gh3vr.log was even open. This handler goes in before anything else of ours runs (init_seg(lib): ahead of the
// other files' globals), writes the call stack to gh3vr_invalid_param.txt in the temp folder (module+offset; ours: look
// it up in gh3vr.map), and lets the call fail softly instead of ending the game.
#include <stdlib.h>
#include <stdio.h>
#pragma warning(disable : 4073)
#pragma init_seg(lib)
static void __cdecl InvalidParam(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) > 8) return;
    wchar_t path[MAX_PATH];                     // the temp folder: inside FH3's sandbox the game folder is read-only
    GetTempPathW(MAX_PATH - 32, path);          // (...\Packages\Microsoft.OpusPG_8wekyb3d8bbwe\AC\Temp)
    wcscat_s(path, L"gh3vr_invalid_param.txt");
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    void* fr[40];
    USHORT k = RtlCaptureStackBackTrace(1, 40, fr, nullptr);
    char line[512];
    DWORD w;
    int len = sprintf_s(line, "invalid parameter #%ld, thread %lu:\r\n", n, GetCurrentThreadId());
    WriteFile(f, line, len, &w, nullptr);
    for (USHORT i = 0; i < k; i++) {
        HMODULE m = nullptr;
        wchar_t mn[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)fr[i], &m) && m)
            GetModuleFileNameW(m, mn, MAX_PATH);
        const wchar_t* s = wcsrchr(mn, L'\\') ? wcsrchr(mn, L'\\') + 1 : mn;
        len = sprintf_s(line, "  %ls+0x%llx\r\n", s, m ? (unsigned long long)((BYTE*)fr[i] - (BYTE*)m) : 0ull);
        WriteFile(f, line, len, &w, nullptr);
    }
    CloseHandle(f);
}
static struct EarlyHandler {
    EarlyHandler() { _set_invalid_parameter_handler(InvalidParam); }
} g_earlyHandler;

#pragma comment(linker, "/export:??4GFSDK_Aftermath_ContextData@@QEAAAEAU0@$$QEAU0@@Z=gfsdk_orig.??4GFSDK_Aftermath_ContextData@@QEAAAEAU0@$$QEAU0@@Z,@1")
#pragma comment(linker, "/export:??4GFSDK_Aftermath_ContextData@@QEAAAEAU0@AEBU0@@Z=gfsdk_orig.??4GFSDK_Aftermath_ContextData@@QEAAAEAU0@AEBU0@@Z,@2")
#pragma comment(linker, "/export:?getErrorCode@GFSDK_Aftermath_ContextData@@QEAA?AW4GFSDK_Aftermath_Result@@XZ=gfsdk_orig.?getErrorCode@GFSDK_Aftermath_ContextData@@QEAA?AW4GFSDK_Aftermath_Result@@XZ,@3")
#pragma comment(linker, "/export:GFSDK_Aftermath_DX11_GetData=gfsdk_orig.GFSDK_Aftermath_DX11_GetData,@4")
#pragma comment(linker, "/export:GFSDK_Aftermath_DX11_Initialize=gfsdk_orig.GFSDK_Aftermath_DX11_Initialize,@5")
#pragma comment(linker, "/export:GFSDK_Aftermath_DX11_SetEventMarker=gfsdk_orig.GFSDK_Aftermath_DX11_SetEventMarker,@6")


#pragma comment(linker, "/export:GFSDK_Aftermath_DX12_GetData=gfsdk_orig.GFSDK_Aftermath_DX12_GetData,@7")
#pragma comment(linker, "/export:GFSDK_Aftermath_DX12_Initialize=gfsdk_orig.GFSDK_Aftermath_DX12_Initialize,@8")
#pragma comment(linker, "/export:GFSDK_Aftermath_DX12_SetEventMarker=gfsdk_orig.GFSDK_Aftermath_DX12_SetEventMarker,@9")

// ReShade in FH3 - the FH204 "unsupported graphics card" fix (2026-11-17). Without it the warning also resets all of the
// game's video settings. The adapter probe is TargetHardwareProfiler.dll (FH3 looks up CreateContext / RunProfile /
// GetSystemInformation in it). It imports D3D12CreateDevice (by ordinal, #101) and D3D12SerializeRootSignature from
// "d3d12.dll" - with ReShade as the proxy, ReShade's. With ReShade in the process the devices answer
// D3D12_FEATURE_D3D12_OPTIONS with TiledResourcesTier 4 (3 without), and FH3 (2016, tier 3 was the top) takes the unknown
// tier as an unsupported card. The check runs in the profiler, before FH3 makes its own device. So on the game's first
// GetProcAddress into the profiler, its d3d12.dll imports are bound to the real System32 d3d12.dll, and its
// D3D12CreateDevice goes through us: the real device's CheckFeatureSupport (vtable slot 13, shared by every real device,
// also the ones behind ReShade's wrappers) answers that tier as 3.
void FxLog(const char* fmt, ...);   // camhook.cpp (its log)
#define Log FxLog
HMODULE GhReShadeModule();          // camhook.cpp (ghreshade.inc)
static FARPROC(WINAPI* o_GetProcAddress)(HMODULE, LPCSTR);
using CreateDevFn = HRESULT(WINAPI*)(IUnknown*, int, REFIID, void**);
using CheckFsFn = HRESULT(STDMETHODCALLTYPE*)(void*, int, void*, UINT);
static CreateDevFn o_ThpCreateDev;
static CheckFsFn o_RealCheckFs;
static HRESULT STDMETHODCALLTYPE Real_CheckFs(void* dev, int feature, void* data, UINT size)
{
    HRESULT hr = o_RealCheckFs(dev, feature, data, size);
    if (SUCCEEDED(hr) && feature == 0 && data && size >= 16) {
        UINT* tier = reinterpret_cast<UINT*>(static_cast<BYTE*>(data) + 12);
        if (*tier > 3) {
            static volatile LONG once;
            if (!InterlockedExchange(&once, 1)) Log("reshade: TiledResourcesTier %u answered as 3 (real D3D12 device; FH204 otherwise)", *tier);
            *tier = 3;
        }
    }
    return hr;
}
static HRESULT WINAPI Thp_CreateDev(IUnknown* adapter, int fl, REFIID riid, void** out)
{
    HRESULT hr = o_ThpCreateDev(adapter, fl, riid, out);
    if (SUCCEEDED(hr) && out && *out && !o_RealCheckFs) {
        void** vt = *static_cast<void***>(*out);
        DWORD old;
        if (VirtualProtect(&vt[13], sizeof(void*), PAGE_READWRITE, &old)) {
            o_RealCheckFs = reinterpret_cast<CheckFsFn>(vt[13]);
            vt[13] = reinterpret_cast<void*>(&Real_CheckFs);
            VirtualProtect(&vt[13], sizeof(void*), old, &old);
            Log("reshade: the real D3D12 device's CheckFeatureSupport hooked (TargetHardwareProfiler's first device)");
        }
    }
    return hr;
}
static void ThpPatch(HMODULE thp)
{
    static volatile LONG done;
    if (InterlockedExchange(&done, 1)) return;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    wcscat_s(sys, L"\\d3d12.dll");
    HMODULE real = GetModuleHandleW(sys);
    if (!real) real = LoadLibraryW(sys);
    if (!real) {
        Log("reshade: TargetHardwareProfiler fix - %ls would not load (%lu)", sys, GetLastError());
        return;
    }
    auto base = reinterpret_cast<BYTE*>(thp);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int n = 0, bad = 0;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++) {
        if (!imp->OriginalFirstThunk || _stricmp(reinterpret_cast<char*>(base + imp->Name), "d3d12.dll")) continue;
        auto th = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (auto o = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk); o->u1.AddressOfData; o++, th++) {
            LPCSTR what = IMAGE_SNAP_BY_ORDINAL(o->u1.Ordinal)
                              ? MAKEINTRESOURCEA(IMAGE_ORDINAL(o->u1.Ordinal))
                              : reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + o->u1.AddressOfData)->Name;
            FARPROC p = GetProcAddress(real, what);
            if (!p) { bad++; continue; }
            if (p == GetProcAddress(real, "D3D12CreateDevice")) {   // (#101): through us, for the tier cap on its devices
                o_ThpCreateDev = reinterpret_cast<CreateDevFn>(p);
                p = reinterpret_cast<FARPROC>(&Thp_CreateDev);
            }
            DWORD old;
            VirtualProtect(&th->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            th->u1.Function = reinterpret_cast<ULONGLONG>(p);
            VirtualProtect(&th->u1.Function, sizeof(void*), old, &old);
            n++;
        }
    }
    Log("reshade: TargetHardwareProfiler.dll - %d d3d12.dll import(s) bound to %ls instead of ReShade%s", n, sys,
        bad ? " (some not found there)" : "");
}

static FARPROC WINAPI Rs_GetProcAddress(HMODULE m, LPCSTR name)
{
    wchar_t tn[MAX_PATH] = L"";
    GetModuleFileNameW(m, tn, MAX_PATH);
    const wchar_t* s = wcsrchr(tn, L'\\');
    if (s && !_wcsicmp(s + 1, L"TargetHardwareProfiler.dll")) ThpPatch(m);
    return o_GetProcAddress(m, name);
}
static void ReShadeProfilerFix()   // with ReShade only: the game's GetProcAddress import through Rs_GetProcAddress
{
    if (!GhReShadeModule()) return;
    auto base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int n = 0;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++) {
        if (!imp->OriginalFirstThunk) continue;
        auto th = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (auto o = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk); o->u1.AddressOfData; o++, th++) {
            if (IMAGE_SNAP_BY_ORDINAL(o->u1.Ordinal)) continue;
            if (strcmp(reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + o->u1.AddressOfData)->Name, "GetProcAddress")) continue;
            DWORD old;
            VirtualProtect(&th->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            o_GetProcAddress = reinterpret_cast<decltype(o_GetProcAddress)>(th->u1.Function);
            th->u1.Function = reinterpret_cast<ULONGLONG>(&Rs_GetProcAddress);
            VirtualProtect(&th->u1.Function, sizeof(void*), old, &old);
            n++;
        }
    }
    Log("reshade: %d GetProcAddress import(s) of the game hooked (TargetHardwareProfiler fix)", n);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        // loaded by rundll32 = the headset probe helper (xrhook FhvrProbe): nothing to hook there
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        const wchar_t* name = wcsrchr(exe, L'\\');
        if (name && !_wcsicmp(name + 1, L"rundll32.exe")) return TRUE;
        StartCamHooks(inst);
        ReShadeProfilerFix();
    }
    return TRUE;
}
