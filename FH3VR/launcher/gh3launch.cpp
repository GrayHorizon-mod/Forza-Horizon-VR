// "GrayHorizon FH3.exe": starts the Microsoft Store FH3 with the GrayHorizon VR mod, for installs whose game folder
// (C:\Program Files\WindowsApps) can't be written, so the Aftermath stand-in can't go in.
// The technique is uwpinject's (Francesco149, Unlicense), which the FH3ArcFix external launcher also uses: Windows'
// package debug settings (IPackageDebugSettings) start FH3 with this exe as its "debugger". Windows then runs us
// again with "-p <pid> -tid <tid>" while the new FH3 process waits suspended; that copy loads gh3vr.dll into it and
// lets it go. The debugger setting is cleared straight after, so FH3 started any other way stays plain.
// FH3's sandbox can only read folders that grant its package SID, so this folder is given read + execute for it
// (the user owns the folder they unzipped into: no admin needed).
// Log: gh3launch.log beside the exe (both copies append to it).
// --uninstall ("Uninstall GrayHorizon FH3.cmd"): back to a plain FH3 - see Uninstall below.
#include <windows.h>
#include <shobjidl.h>
#include <appmodel.h>
#include <aclapi.h>
#include <sddl.h>
#include <userenv.h>
#include <tlhelp32.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>
#include <string>
#include <vector>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "userenv.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")

static const wchar_t kFamily[] = L"Microsoft.OpusPG_8wekyb3d8bbwe";
static const wchar_t kAumidFallback[] = L"Microsoft.OpusPG_8wekyb3d8bbwe!OpusReleaseFinal";
static const wchar_t kGameExe[] = L"forza_x64_release_final.exe";
static const wchar_t kDll[] = L"gh3vr.dll";                               // what gets loaded into FH3
static const wchar_t kProxyDll[] = L"GFSDK_Aftermath_Lib_UWP.x64.dll";    // the same DLL, under its game-folder name
static const wchar_t kDoneEvent[] = L"Local\\GrayHorizonFH3Launch";
static const wchar_t kTitle[] = L"GrayHorizon FH3";

static wchar_t g_dir[MAX_PATH];   // this exe's folder, with the trailing backslash

static void Log(const char* fmt, ...)
{
    wchar_t path[MAX_PATH];
    swprintf_s(path, L"%sgh3launch.log", g_dir);
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char line[1024];
    int n = sprintf_s(line, "%04d-%02d-%02d %02d:%02d:%02d [%lu] ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
                      t.wSecond, GetCurrentProcessId());
    va_list a;
    va_start(a, fmt);
    n += vsprintf_s(line + n, sizeof(line) - n - 2, fmt, a);
    va_end(a);
    line[n++] = '\r';
    line[n++] = '\n';
    DWORD w;
    WriteFile(f, line, n, &w, nullptr);
    CloseHandle(f);
}

static void Fail(const wchar_t* fmt, ...)
{
    wchar_t msg[1024];
    va_list a;
    va_start(a, fmt);
    vswprintf_s(msg, fmt, a);
    va_end(a);
    Log("ERROR: %ls", msg);
    MessageBoxW(nullptr, msg, kTitle, MB_OK | MB_ICONERROR | MB_SETFOREGROUND);
}

// ---------------------------------------------------------------------------------------------------------------
// The second copy: Windows' "debugger" call. FH3's first thread is suspended; load the mod, then let it run.
// A remote LoadLibraryW thread does the process start-up itself (the first thread to run does), so by the time the
// mod's DllMain runs, the game's own DLLs are loaded and bound, as with the Aftermath stand-in - just no game code yet.
static int InjectInto(DWORD pid, DWORD tid, const wchar_t* fullName)
{
    Log("debugger call: pid %lu tid %lu", pid, tid);
    wchar_t dll[MAX_PATH];
    swprintf_s(dll, L"%s%s", g_dir, kDll);
    bool ok = false, died = false;
    HANDLE p = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE |
                           PROCESS_VM_READ | SYNCHRONIZE, FALSE, pid);
    if (!p) {
        Log("OpenProcess failed: %lu", GetLastError());
    } else {
        SIZE_T bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
        void* remote = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        auto load = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        if (!remote || !WriteProcessMemory(p, remote, dll, bytes, nullptr)) {
            Log("writing the DLL path failed: %lu", GetLastError());
        } else {
            HANDLE t = CreateRemoteThread(p, nullptr, 0, load, remote, 0, nullptr);
            if (!t) {
                Log("CreateRemoteThread failed: %lu", GetLastError());
            } else {
                // the mod's DllMain asks the headset for its resolution (a few seconds with SteamVR starting up)
                DWORD wr = WaitForSingleObject(t, 90000);
                DWORD code = 0;
                GetExitCodeThread(t, &code);
                // a game that crashes ends this thread with the crash's code, which isn't 0 either; a module address has
                // its low 16 bits clear
                died = wr == WAIT_OBJECT_0 && ((code & 0xffff) || WaitForSingleObject(p, 0) == WAIT_OBJECT_0);
                ok = wr == WAIT_OBJECT_0 && code != 0 && !died;
                Log("LoadLibraryW %ls: %s (0x%08lx)", dll, wr != WAIT_OBJECT_0 ? "timed out" : died ? "FH3 CRASHED or closed" : ok ? "loaded" : "FAILED", code);
                CloseHandle(t);
            }
        }
        if (remote) VirtualFreeEx(p, remote, 0, MEM_RELEASE);
        CloseHandle(p);
    }
    // FH3 runs either way: without the mod if the load failed
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME, FALSE, tid);
    if (th) {
        ResumeThread(th);
        CloseHandle(th);
    } else if (!died) {
        Log("OpenThread failed: %lu - FH3 stays suspended", GetLastError());
    }
    if (fullName && *fullName) {
        IPackageDebugSettings* dbg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_PackageDebugSettings, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dbg)))) {
            dbg->DisableDebugging(fullName);
            dbg->Release();
        }
    }
    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, kDoneEvent);
    if (ev) {
        SetEvent(ev);
        CloseHandle(ev);
    }
    if (died)
        Fail(L"FH3 crashed or closed while the GrayHorizon mod was loading.\n\n"
             L"Details are in gh3launch.log in this folder:\n%s", g_dir);
    else if (!ok)
        Fail(L"FH3 started, but the GrayHorizon mod didn't load into it.\n\n"
             L"Details are in gh3launch.log in this folder:\n%s", g_dir);
    return ok ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------------------------
// The first copy: checks, folder access, then start FH3 through the package debug settings.

static bool FileExists(const wchar_t* path) { return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES; }

static bool GameRunning()
{
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{sizeof(e)};
    bool found = false;
    for (BOOL more = Process32FirstW(s, &e); more && !found; more = Process32NextW(s, &e))
        found = !_wcsicmp(e.szExeFile, kGameExe);
    CloseHandle(s);
    return found;
}

// gh3vr.dll is the release's GFSDK_Aftermath_Lib_UWP.x64.dll under another name: loaded under the Aftermath name it
// would also stand in for the game's own Aftermath (Windows matches loaded DLLs by name). One zip serves both
// install routes, so make the copy here when it's missing or older.
static bool PrepareDll()
{
    wchar_t dll[MAX_PATH], proxy[MAX_PATH];
    swprintf_s(dll, L"%s%s", g_dir, kDll);
    swprintf_s(proxy, L"%s%s", g_dir, kProxyDll);
    WIN32_FILE_ATTRIBUTE_DATA a{}, b{};
    bool haveProxy = GetFileAttributesExW(proxy, GetFileExInfoStandard, &a);
    bool haveDll = GetFileAttributesExW(dll, GetFileExInfoStandard, &b);
    if (haveProxy && (!haveDll || CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) != 0)) {
        if (!CopyFileW(proxy, dll, FALSE)) {
            Fail(L"Couldn't copy %s to %s (error %lu).", kProxyDll, kDll, GetLastError());
            return false;
        }
        Log("copied %ls to %ls", kProxyDll, kDll);
        return true;
    }
    if (haveDll) return true;
    Fail(L"%s isn't in this folder.\n\nKeep all the files of the GrayHorizon FH3 download together, with this "
         L"launcher:\n%s", kProxyDll, g_dir);
    return false;
}

// FH3's sandbox SID (the AppContainer name is the package family name in lower case)
static PSID SandboxSid()
{
    std::wstring name = kFamily;
    for (auto& c : name) c = towlower(c);
    PSID sid = nullptr;
    return SUCCEEDED(DeriveAppContainerSidFromAppContainerName(name.c_str(), &sid)) ? sid : nullptr;
}

// Give FH3's sandbox (its package SID) read + execute on this folder and everything in it, unless it has that already.
static bool GrantFolder()
{
    wchar_t root[MAX_PATH], fs[32];
    DWORD flags = 0;
    if (GetVolumePathNameW(g_dir, root, MAX_PATH) &&
        GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, &flags, fs, 32) && !(flags & FS_PERSISTENT_ACLS)) {
        Log("%ls has no permissions (%ls): nothing to grant", root, fs);
        return true;
    }
    PSID sid = SandboxSid();
    if (!sid) {
        Fail(L"Couldn't work out FH3's sandbox identity.");
        return false;
    }
    PACL old = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD e = GetNamedSecurityInfoW(g_dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &old, nullptr, &sd);
    if (e != ERROR_SUCCESS) {
        FreeSid(sid);
        Fail(L"Couldn't read this folder's permissions (error %lu):\n%s", e, g_dir);
        return false;
    }
    const DWORD kRX = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    const BYTE kInherit = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE;
    bool has = false;
    for (WORD i = 0; old && i < old->AceCount && !has; i++) {
        ACE_HEADER* h = nullptr;
        if (!GetAce(old, i, (void**)&h) || h->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
        auto* ace = (ACCESS_ALLOWED_ACE*)h;
        has = EqualSid(&ace->SidStart, sid) && (ace->Mask & kRX) == kRX && (h->AceFlags & kInherit) == kInherit;
    }
    bool ok = true;
    if (has) {
        Log("folder already open to FH3's sandbox");
    } else {
        EXPLICIT_ACCESSW ea{};
        ea.grfAccessPermissions = kRX;
        ea.grfAccessMode = GRANT_ACCESS;
        ea.grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
        ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
        ea.Trustee.ptstrName = (LPWSTR)sid;
        PACL nw = nullptr;
        e = SetEntriesInAclW(1, &ea, old, &nw);
        if (e == ERROR_SUCCESS)
            e = SetNamedSecurityInfoW(g_dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, nw, nullptr);
        if (nw) LocalFree(nw);
        if (e == ERROR_SUCCESS) {
            Log("gave FH3's sandbox read + execute on %ls", g_dir);
        } else {
            ok = false;
            Fail(L"Windows won't let this launcher give FH3 access to its folder (error %lu):\n%s\n\n"
                 L"Put the GrayHorizon FH3 folder somewhere of your own - for example in Documents or D:\\Games, "
                 L"not in Program Files - and start it again.", e, g_dir);
        }
    }
    LocalFree(sd);
    FreeSid(sid);
    return ok;
}

static bool FindPackage(std::wstring& fullName, std::wstring& aumid, std::wstring& path, bool quiet = false)
{
    UINT32 count = 0, len = 0;
    LONG r = GetPackagesByPackageFamily(kFamily, &count, nullptr, &len, nullptr);
    if (r != ERROR_INSUFFICIENT_BUFFER || !count) {
        if (quiet) return false;
        Fail(L"Forza Horizon 3 isn't installed for this Windows user (package %s not found).", kFamily);
        return false;
    }
    std::vector<PWSTR> names(count);
    std::vector<wchar_t> buf(len);
    if (GetPackagesByPackageFamily(kFamily, &count, names.data(), &len, buf.data()) != ERROR_SUCCESS) {
        Fail(L"Couldn't read FH3's package name.");
        return false;
    }
    fullName = names[0];
    wchar_t p[MAX_PATH];
    UINT32 plen = MAX_PATH;
    if (GetPackagePathByFullName(fullName.c_str(), &plen, p) == ERROR_SUCCESS) path = p;
    aumid = kAumidFallback;
    PACKAGE_INFO_REFERENCE ref = nullptr;
    if (OpenPackageInfoByFullName(fullName.c_str(), 0, &ref) == ERROR_SUCCESS) {
        UINT32 blen = 0, n = 0;
        if (GetPackageApplicationIds(ref, &blen, nullptr, &n) == ERROR_INSUFFICIENT_BUFFER && n) {
            std::vector<BYTE> ids(blen);
            if (GetPackageApplicationIds(ref, &blen, ids.data(), &n) == ERROR_SUCCESS && n) {
                const wchar_t* id = ((PCWSTR*)ids.data())[0];
                aumid = wcschr(id, L'!') ? std::wstring(id) : std::wstring(kFamily) + L"!" + id;
            }
        }
        ClosePackageInfo(ref);
    }
    Log("package %ls at %ls, app %ls", fullName.c_str(), path.c_str(), aumid.c_str());
    return true;
}

// Does this folder grant FH3's sandbox anything of its own (not inherited)? remove: take those entries out.
static bool SandboxAce(const wchar_t* dir, PSID sid, bool remove)
{
    PACL acl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (GetNamedSecurityInfoW(dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl, nullptr, &sd) != ERROR_SUCCESS)
        return false;
    bool found = false;
    for (int i = acl ? acl->AceCount - 1 : -1; i >= 0; i--) {
        ACE_HEADER* h = nullptr;
        if (!GetAce(acl, i, (void**)&h) || h->AceType != ACCESS_ALLOWED_ACE_TYPE || (h->AceFlags & INHERITED_ACE)) continue;
        if (!EqualSid(&((ACCESS_ALLOWED_ACE*)h)->SidStart, sid)) continue;
        found = true;
        if (remove) DeleteAce(acl, i);
    }
    if (found && remove) {
        DWORD e = SetNamedSecurityInfoW((LPWSTR)dir, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
        Log("permission for FH3's sandbox taken off %ls: %lu", dir, e);
    }
    LocalFree(sd);
    return found;
}

// Everything GrayHorizon leaves on the PC, apart from its own folder: FH3's start setting (normally cleared at every
// start already), this folder's permission for FH3's sandbox, the mod's files in FH3's LocalState (gh3vr*: settings,
// logs, seat and HUD layouts) and temp folder, and the Settings window's place in HKCU\Software\GrayHorizon. The
// Screenshots folder stays (the player's pictures). The DLSS permission on C:\ProgramData\NVIDIA\NGX needs admin to
// take back: the closing message gives the command when it is there.
static int Uninstall()
{
    Log("---- uninstall");
    if (GameRunning()) {
        Fail(L"Forza Horizon 3 is running. Close it, then run the uninstall again.");
        return 1;
    }
    // Settings saves its window position as it closes: open now, it would write it back afterwards
    while (FindWindowW(L"fhvr_settings", L"GrayHorizon VR for Forza Horizon 3 - settings and live status (gh3vr.ini)"))
        if (MessageBoxW(nullptr, L"GrayHorizon Settings is open. Close it, then press OK.", kTitle,
                        MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK)
            return 1;
    wchar_t la[MAX_PATH] = L"";
    GetEnvironmentVariableW(L"LOCALAPPDATA", la, MAX_PATH);
    std::wstring pkg = std::wstring(la) + L"\\Packages\\" + kFamily;
    wchar_t ask[1024];
    swprintf_s(ask, L"This puts Forza Horizon 3 back as it was without GrayHorizon:\n\n"
                    L"- FH3 starts normally again (Windows' start setting for it is cleared)\n"
                    L"- this folder no longer gives FH3 access\n"
                    L"- GrayHorizon's settings, logs and seat / HUD layouts are deleted from\n   %s\\LocalState\n"
                    L"- GrayHorizon Settings forgets its window position\n\n"
                    L"Your screenshots (the Screenshots folder there) and your FH3 saves are not touched.\n\nGo ahead?", pkg.c_str());
    if (MessageBoxW(nullptr, ask, kTitle, MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) != IDYES) return 1;

    UINT32 count = 0, len = 0;
    if (GetPackagesByPackageFamily(kFamily, &count, nullptr, &len, nullptr) == ERROR_INSUFFICIENT_BUFFER && count) {
        std::vector<PWSTR> names(count);
        std::vector<wchar_t> buf(len);
        IPackageDebugSettings* dbg = nullptr;
        if (GetPackagesByPackageFamily(kFamily, &count, names.data(), &len, buf.data()) == ERROR_SUCCESS &&
            SUCCEEDED(CoCreateInstance(CLSID_PackageDebugSettings, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dbg)))) {
            for (UINT32 i = 0; i < count; i++) Log("start setting cleared for %ls: 0x%08lx", names[i], dbg->DisableDebugging(names[i]));
            dbg->Release();
        }
    }
    PSID sid = SandboxSid();
    // never in FH3's own folder (install route B, launcher copied in with the rest): its permissions are the game's
    std::wstring fullName, aumid, gamePath;
    bool inGame = false;
    if (count && FindPackage(fullName, aumid, gamePath, true)) {
        std::wstring d = g_dir;
        if (d.size() > 1) d.pop_back();
        inGame = !_wcsicmp(d.c_str(), gamePath.c_str());
    }
    if (sid && !inGame) SandboxAce(g_dir, sid, true);

    int deleted = 0, failed = 0;
    for (const wchar_t* sub : {L"\\LocalState\\", L"\\AC\\Temp\\"}) {
        std::wstring dir = pkg + sub;
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((dir + L"gh3*").c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (DeleteFileW((dir + fd.cFileName).c_str())) deleted++;
            else failed++, Log("couldn't delete %ls%ls: %lu", dir.c_str(), fd.cFileName, GetLastError());
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    Log("deleted %d file(s), %d failed", deleted, failed);
    Log("helper link removed: %ld", RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Classes\\grayhorizon-fh3"));
    PWSTR desk = nullptr;   // the desktop shortcut GrayHorizon Settings offers (it starts FH3 through this folder)
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desk))) {
        std::wstring lnk = std::wstring(desk) + L"\\GrayHorizon FH3.lnk";
        if (FileExists(lnk.c_str())) Log("desktop shortcut removed: %d", DeleteFileW(lnk.c_str()));
        CoTaskMemFree(desk);
    }
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\GrayHorizon", 0, KEY_SET_VALUE | KEY_QUERY_VALUE, &k) == ERROR_SUCCESS) {
        Log("Settings' window position removed: %ld", RegDeleteValueW(k, L"gh3vr"));
        DWORD values = 0, keys = 0;
        RegQueryInfoKeyW(k, nullptr, nullptr, nullptr, &keys, nullptr, nullptr, &values, nullptr, nullptr, nullptr, nullptr);
        RegCloseKey(k);
        if (!values && !keys) RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\GrayHorizon");   // (other GrayHorizon games keep theirs)
    }

    std::wstring msg = L"Done: FH3 is back to normal.";
    if (failed) msg += L"\n\nSome files couldn't be deleted - gh3launch.log in this folder lists them.";
    PWSTR pd = nullptr;
    if (sid && SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &pd))) {
        std::wstring ngx = std::wstring(pd) + L"\\NVIDIA\\NGX";
        if (SandboxAce(ngx.c_str(), sid, false)) {
            LPWSTR ss = nullptr;
            ConvertSidToStringSidW(sid, &ss);
            msg += L"\n\nYou gave FH3 access to NVIDIA's DLSS folder. To take that back, run this in a terminal opened as "
                   L"administrator:\n\nicacls \"" + ngx + L"\" /remove \"*" + (ss ? ss : L"") + L"\"";
            LocalFree(ss);
        }
    }
    CoTaskMemFree(pd);
    if (sid) FreeSid(sid);
    msg += L"\n\nLast step: close this and delete this folder:\n" + std::wstring(g_dir);
    MessageBoxW(nullptr, msg.c_str(), kTitle, MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
    return 0;
}

static int Launch()
{
    Log("---- start");
    std::wstring fullName, aumid, gamePath;
    if (!FindPackage(fullName, aumid, gamePath)) return 1;
    // the mod already in the game folder (install route B): it would load twice
    if (!gamePath.empty() && FileExists((gamePath + L"\\gfsdk_orig.dll").c_str())) {
        Fail(L"GrayHorizon is already installed in FH3's own folder:\n%s\n\nStart FH3 the usual way - this launcher "
             L"is for the Microsoft Store install, whose folder can't be changed.", gamePath.c_str());
        return 1;
    }
    if (GameRunning()) {
        Fail(L"Forza Horizon 3 is already running. Close it, then start this launcher again.");
        return 1;
    }
    if (!PrepareDll() || !GrantFolder()) return 1;

    IPackageDebugSettings* dbg = nullptr;
    IApplicationActivationManager* act = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_PackageDebugSettings, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&dbg));
    if (SUCCEEDED(hr)) hr = CoCreateInstance(CLSID_ApplicationActivationManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&act));
    if (FAILED(hr)) {
        Fail(L"Windows' app start service isn't available (0x%08lx).", hr);
        return 1;
    }
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, kDoneEvent);
    wchar_t exe[MAX_PATH], cmd[2 * MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    swprintf_s(cmd, L"\"%s\" --inject %s", exe, fullName.c_str());   // Windows adds " -p <pid> -tid <tid>"
    dbg->DisableDebugging(fullName.c_str());                          // a setting left behind by a crashed launcher
    hr = dbg->EnableDebugging(fullName.c_str(), cmd, nullptr);
    int rc = 1;
    if (FAILED(hr)) {
        Fail(L"Couldn't set up FH3's start (0x%08lx).", hr);
    } else {
        DWORD pid = 0;
        hr = act->ActivateApplication(aumid.c_str(), nullptr, AO_NONE, &pid);
        Log("ActivateApplication: 0x%08lx, pid %lu", hr, pid);
        if (FAILED(hr)) {
            if (WaitForSingleObject(done, 0) != WAIT_OBJECT_0)   // (when set, the second copy has already said what happened)
                Fail(L"Windows couldn't start Forza Horizon 3 (0x%08lx).", hr);
        } else if (WaitForSingleObject(done, 120000) != WAIT_OBJECT_0) {
            Fail(L"FH3 started without the mod (Windows didn't hand it over). Close FH3 and try again; "
                 L"gh3launch.log in this folder has the details.");
        } else {
            rc = 0;
        }
        dbg->DisableDebugging(fullName.c_str());
    }
    CloseHandle(done);
    act->Release();
    dbg->Release();
    return rc;
}

// Started on its own (2026-11-15): FH3 starts from GrayHorizon Settings now (its Start button does the Toolkit key, FH3
// Data Out and the start marker, then runs this launcher with --launch), so hand over to it with --start.
static int HandToSettings()
{
    std::wstring exe = std::wstring(g_dir) + L"GrayHorizon Settings.exe";
    if (!FileExists(exe.c_str())) return Launch();   // (an old folder without it: start FH3 as before)
    std::wstring cmd = L"\"" + exe + L"\" --start";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE, 0, nullptr, g_dir, &si, &pi)) {
        Log("couldn't start %ls (%lu) - starting FH3 directly", exe.c_str(), GetLastError());
        return Launch();
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Log("handed over to GrayHorizon Settings --start");
    return 0;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    GetModuleFileNameW(nullptr, g_dir, MAX_PATH);
    *(wcsrchr(g_dir, L'\\') + 1) = 0;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    int rc;
    if (argc >= 2 && !wcscmp(argv[1], L"--inject")) {
        DWORD pid = 0, tid = 0;
        for (int i = 2; i + 1 < argc; i++) {
            if (!wcscmp(argv[i], L"-p")) pid = wcstoul(argv[i + 1], nullptr, 10);
            if (!wcscmp(argv[i], L"-tid")) tid = wcstoul(argv[i + 1], nullptr, 10);
        }
        const wchar_t* fullName = argc >= 3 && argv[2][0] != L'-' ? argv[2] : nullptr;
        rc = pid && tid ? InjectInto(pid, tid, fullName) : 1;
        if (!pid || !tid) Log("debugger call without -p/-tid: %ls", GetCommandLineW());
    } else if (argc >= 2 && !wcscmp(argv[1], L"--uninstall")) {
        rc = Uninstall();
    } else if (argc >= 2 && !wcscmp(argv[1], L"--launch")) {
        rc = Launch();   // from GrayHorizon Settings' Start button
    } else {
        rc = HandToSettings();
    }
    LocalFree(argv);
    CoUninitialize();
    return rc;
}
