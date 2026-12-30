// Where the mod keeps its files (the ini, logs, seat / HUD saves, stats): next to the DLL - except in a Microsoft
// Store / Game Pass install, recognised by its package manifest (appxmanifest.xml; not by MicrosoftGame.Config, which
// Steam FH6 has too). That folder is writable only by administrators and the game itself cannot write to it, so the files live in
// Documents\GrayHorizon\<game> instead; on the first run there, the gh?vr*.ini files shipped next to the DLL are copied
// over. The rule depends on that file only, so the game, the headset probe (rundll32) and GrayHorizon Settings always
// agree on the folder. (Game Pass FH6, 2026-10-18.)
// FH3 (2026-10-28) is different again: a UWP app in an AppContainer sandbox, which can write neither next to the DLL nor
// to Documents - only its own package folder. Its files live in the package's LocalState
// (%LOCALAPPDATA%\Packages\Microsoft.OpusPG_8wekyb3d8bbwe\LocalState), the folder the mod's XrDataDir picks.
#pragma once
#include <windows.h>
#include <shlobj.h>
#include <wchar.h>
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

// FH3's LocalState into out (MAX_PATH). Inside the sandbox (the game, or this program started by the mod) the temp
// folder is ...\Packages\<family>\AC\Temp\ and LocalState sits two folders up; outside it, under %LOCALAPPDATA%.
inline bool GhFh3LocalState(wchar_t* out)
{
    wchar_t t[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, t);
    bool inside = n > 0 && n < MAX_PATH && wcsstr(t, L"\\Packages\\") && wcsstr(t, L"\\AC\\Temp");
    if (inside) {
        for (int up = 0; up < 3; up++) *wcsrchr(t, L'\\') = 0;   // the trailing "\", "Temp", "AC"
        swprintf_s(out, MAX_PATH, L"%s\\LocalState", t);
    } else {
        wchar_t la[MAX_PATH];
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH)) return false;
        swprintf_s(out, MAX_PATH, L"%s\\Packages\\Microsoft.OpusPG_8wekyb3d8bbwe\\LocalState", la);
    }
    CreateDirectoryW(out, nullptr);
    DWORD a = GetFileAttributesW(out);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

// The folder (no trailing backslash) for module `self`; game = L"FH6" etc., prefix = L"gh6vr" (for the ini copy).
inline const wchar_t* GhDataDir(HMODULE self, const wchar_t* game, const wchar_t* prefix)
{
    static wchar_t dir[MAX_PATH];
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    struct Args { HMODULE self; const wchar_t* game; const wchar_t* prefix; } a{self, game, prefix};
    InitOnceExecuteOnce(&once, [](PINIT_ONCE, PVOID p, PVOID*) -> BOOL {
        Args& a = *static_cast<Args*>(p);
        wchar_t dll[MAX_PATH], cfg[MAX_PATH];
        GetModuleFileNameW(a.self, dll, MAX_PATH);
        *wcsrchr(dll, L'\\') = 0;
        wcscpy_s(dir, dll);
        wchar_t d[MAX_PATH];
        if (!wcscmp(a.game, L"FH3")) {   // FH3: its package's LocalState (see GhFh3LocalState)
            if (!GhFh3LocalState(d)) return TRUE;
        } else {
            swprintf_s(cfg, L"%s\\appxmanifest.xml", dll);
            if (GetFileAttributesW(cfg) == INVALID_FILE_ATTRIBUTES) return TRUE;   // Steam and the like: next to the DLL
            PWSTR docs = nullptr;
            if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_CREATE, nullptr, &docs)) || !docs) return TRUE;
            swprintf_s(d, L"%s\\GrayHorizon", docs);
            CoTaskMemFree(docs);
            CreateDirectoryW(d, nullptr);
            wcscat_s(d, L"\\");
            wcscat_s(d, a.game);
            CreateDirectoryW(d, nullptr);
            { DWORD at = GetFileAttributesW(d);   // INVALID_FILE_ATTRIBUTES has the directory bit set too
            if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) return TRUE; }
        }
        wcscpy_s(dir, d);
        // first run: the shipped settings come along (never over files already there)
        wchar_t pat[MAX_PATH];
        swprintf_s(pat, L"%s\\%s*.ini", dll, a.prefix);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(pat, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                wchar_t from[MAX_PATH], to[MAX_PATH];
                swprintf_s(from, L"%s\\%s", dll, fd.cFileName);
                swprintf_s(to, L"%s\\%s", dir, fd.cFileName);
                CopyFileW(from, to, TRUE);
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        return TRUE;
    }, &a, nullptr);
    return dir;
}

// dir\file into out (MAX_PATH)
inline void GhDataPath(HMODULE self, const wchar_t* game, const wchar_t* prefix, const wchar_t* file, wchar_t* out)
{
    swprintf_s(out, MAX_PATH, L"%s\\%s", GhDataDir(self, game, prefix), file);
}
