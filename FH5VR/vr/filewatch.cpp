// Diagnostics (2026-10-18, Game Pass render size): where does the game read its video settings from? Patches the game
// exe's own import table (before any game code runs - we are loaded as one of its imports) for CreateFileW / CreateFileA
// / CreateFile2 and PlayFab's PFGameSaveFilesGetFolder, and logs every file opened whose path mentions the settings or
// game saves, and the folder PlayFab hands the game. Off unless gh5vr.ini file_watch=1.
#include <windows.h>
#include <cwchar>
#include <cstring>
#include "xrshared.h"

void FxLog(const char* fmt, ...);   // camhook.cpp
#define Log FxLog

namespace {

using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFile2_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, DWORD, void*);
using GetFolder_t = HRESULT(WINAPI*)(void*, size_t, char*, size_t*);
CreateFileW_t o_CreateFileW;
CreateFileA_t o_CreateFileA;
CreateFile2_t o_CreateFile2;
GetFolder_t o_GetFolder;
volatile LONG g_logged;

bool Wanted(const wchar_t* p)
{
    if (!p) return false;
    wchar_t low[520];
    wcsncpy_s(low, p, _TRUNCATE);
    _wcslwr_s(low);
    return wcsstr(low, L"userconfig") || wcsstr(low, L"localstorage") || wcsstr(low, L"gamesave") || wcsstr(low, L"playfab") ||
           wcsstr(low, L"connectedstorage");
}

void Note(const char* api, const wchar_t* p, DWORD access, HANDLE h)
{
    if (!Wanted(p) || InterlockedIncrement(&g_logged) > 200) return;
    Log("filewatch: %s(%ls) %s -> %s", api, p, (access & GENERIC_WRITE) ? "write" : "read",
        h == INVALID_HANDLE_VALUE ? "failed" : "ok");
}

__declspec(noinline) HANDLE WINAPI HookBody_CreateFileW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t)
{
    HANDLE h = o_CreateFileW(p, a, s, sa, c, f, t);
    Note("CreateFileW", p, a, h);
    return h;
}

HANDLE WINAPI Hook_CreateFileW(LPCWSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t)
{
    static GhStackSlot slot = {"CreateFileW", kGhStackNeed};
    if (GhStackLow(slot)) return o_CreateFileW(p, a, s, sa, c, f, t);
    return HookBody_CreateFileW(p, a, s, sa, c, f, t);
}
__declspec(noinline) HANDLE WINAPI HookBody_CreateFileA(LPCSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t)
{
    HANDLE h = o_CreateFileA(p, a, s, sa, c, f, t);
    if (p) {
        wchar_t w[520];
        MultiByteToWideChar(CP_ACP, 0, p, -1, w, 520);
        Note("CreateFileA", w, a, h);
    }
    return h;
}

HANDLE WINAPI Hook_CreateFileA(LPCSTR p, DWORD a, DWORD s, LPSECURITY_ATTRIBUTES sa, DWORD c, DWORD f, HANDLE t)
{
    static GhStackSlot slot = {"CreateFileA", kGhStackNeed};
    if (GhStackLow(slot)) return o_CreateFileA(p, a, s, sa, c, f, t);
    return HookBody_CreateFileA(p, a, s, sa, c, f, t);
}
__declspec(noinline) HANDLE WINAPI HookBody_CreateFile2(LPCWSTR p, DWORD a, DWORD s, DWORD c, void* x)
{
    HANDLE h = o_CreateFile2(p, a, s, c, x);
    Note("CreateFile2", p, a, h);
    return h;
}

HANDLE WINAPI Hook_CreateFile2(LPCWSTR p, DWORD a, DWORD s, DWORD c, void* x)
{
    static GhStackSlot slot = {"CreateFile2", kGhStackNeed};
    if (GhStackLow(slot)) return o_CreateFile2(p, a, s, c, x);
    return HookBody_CreateFile2(p, a, s, c, x);
}
__declspec(noinline) HRESULT WINAPI HookBody_GetFolder(void* user, size_t size, char* buf, size_t* used)
{
    HRESULT hr = o_GetFolder(user, size, buf, used);
    Log("filewatch: PFGameSaveFilesGetFolder -> 0x%08lX '%s'", (unsigned long)hr, SUCCEEDED(hr) && buf ? buf : "");
    return hr;
}

HRESULT WINAPI Hook_GetFolder(void* user, size_t size, char* buf, size_t* used)
{
    static GhStackSlot slot = {"GetFolder", kGhStackNeed};
    if (GhStackLow(slot)) return o_GetFolder(user, size, buf, used);
    return HookBody_GetFolder(user, size, buf, used);
}

// Swap the game exe's import of `fn` (any DLL) for `hook`; the original into *orig. False if not imported.
bool PatchImport(const char* fn, void* hook, void** orig)
{
    auto* base = reinterpret_cast<BYTE*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    bool done = false;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, iat++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto* ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(ibn->Name), fn)) continue;
            DWORD old;
            if (!VirtualProtect(&iat->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) continue;
            if (!*orig) *orig = reinterpret_cast<void*>(iat->u1.Function);
            iat->u1.Function = reinterpret_cast<ULONG_PTR>(hook);
            VirtualProtect(&iat->u1.Function, sizeof(void*), old, &old);
            done = true;
        }
    }
    return done;
}

}   // namespace

void FileWatchStart()
{
    bool w = PatchImport("CreateFileW", (void*)&Hook_CreateFileW, (void**)&o_CreateFileW);
    bool a = PatchImport("CreateFileA", (void*)&Hook_CreateFileA, (void**)&o_CreateFileA);
    bool c2 = PatchImport("CreateFile2", (void*)&Hook_CreateFile2, (void**)&o_CreateFile2);
    bool g = PatchImport("PFGameSaveFilesGetFolder", (void*)&Hook_GetFolder, (void**)&o_GetFolder);
    Log("filewatch: on - CreateFileW %s, CreateFileA %s, CreateFile2 %s, PFGameSaveFilesGetFolder %s", w ? "hooked" : "not imported",
        a ? "hooked" : "not imported", c2 ? "hooked" : "not imported", g ? "hooked" : "not imported");
}
