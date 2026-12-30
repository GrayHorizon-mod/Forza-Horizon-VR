// Install from the download (2026-12-11, GrayHorizon): GrayHorizon Settings started from the unzipped release folder - the
// mod's files beside it, the game's exe not - offers to put the mod into the game: the Steam and Game Pass copies it
// finds, or a folder the player picks. FH4 / FH5 / FH6 (FH3 has its own launcher model).
// Included by fhvr_settings.cpp after GameRunning(), IniBase() and ProxyName(); run from wWinMain before the window.
#include <shobjidl.h>

// this program sits in a download, not in a game folder: the mod's DLL is here, the game's exe is not
bool InstallFromDownload()
{
    return GetFileAttributesW((g_dir + g_mod->exe).c_str()) == INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW((g_dir + L"appxmanifest.xml").c_str()) == INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW((g_dir + L"xinput1_3.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
}

struct InstTarget {
    std::wstring dir;   // the game folder, trailing backslash
    bool gamePass;
};
static bool InstHasExe(const std::wstring& dir) { return GetFileAttributesW((dir + g_mod->exe).c_str()) != INVALID_FILE_ATTRIBUTES; }
static bool InstIsGamePass(const std::wstring& dir) { return GetFileAttributesW((dir + L"appxmanifest.xml").c_str()) != INVALID_FILE_ATTRIBUTES; }
// the game's folders under `parent\*\` (+ sub, e.g. L"Content\\")
static void InstScan(const std::wstring& parent, const wchar_t* sub, std::vector<InstTarget>& out)
{
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((parent + L"*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        std::wstring d = parent + fd.cFileName + L"\\" + sub;
        if (!InstHasExe(d)) continue;
        bool seen = false;
        for (auto& t : out) seen |= !lstrcmpiW(t.dir.c_str(), d.c_str());
        if (!seen) out.push_back({d, InstIsGamePass(d)});
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}
// Steam: every library in libraryfolders.vdf (and Steam's own folder), steamapps\common\*
static void InstFindSteam(std::vector<InstTarget>& out)
{
    wchar_t sp[MAX_PATH] = {};
    DWORD n = sizeof(sp);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, sp, &n) != ERROR_SUCCESS) return;
    std::wstring steam = sp;
    for (auto& c : steam)
        if (c == L'/') c = L'\\';
    std::vector<std::wstring> libs{steam};
    std::ifstream in(steam + L"\\steamapps\\libraryfolders.vdf");
    std::string t((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()), key = "\"path\"";
    for (size_t p = t.find(key); p != std::string::npos; p = t.find(key, p + 1)) {
        size_t a = t.find('"', p + key.size()), b = a == std::string::npos ? a : t.find('"', a + 1);
        while (b != std::string::npos && t[b - 1] == '\\' && t[b - 2] != '\\') b = t.find('"', b + 1);   // (an escaped quote)
        if (b == std::string::npos) break;
        std::string v = t.substr(a + 1, b - a - 1), u;
        for (size_t i = 0; i < v.size(); i++) u += v[i] == '\\' && i + 1 < v.size() && v[i + 1] == '\\' ? v[i++] : v[i];   // "D:\\Steam" -> D:\Steam
        int wn = MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, nullptr, 0);
        std::wstring w(wn ? wn - 1 : 0, L'\0');
        if (wn) MultiByteToWideChar(CP_UTF8, 0, u.c_str(), -1, w.data(), wn);
        libs.push_back(w);
    }
    for (auto& l : libs) InstScan(l + L"\\steamapps\\common\\", L"", out);
}
// Game Pass: each fixed drive's Xbox games folder (named in X:\.GamingRoot; XboxGames if it can't be read), *\Content
static void InstFindGamePass(std::vector<InstTarget>& out)
{
    DWORD drives = GetLogicalDrives();
    for (int i = 2; i < 26; i++) {   // (C: on)
        if (!(drives & (1u << i))) continue;
        wchar_t root[4] = {wchar_t(L'A' + i), L':', L'\\', 0};
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        std::vector<std::wstring> dirs;
        std::ifstream in(std::wstring(root) + L".GamingRoot", std::ios::binary);
        std::string b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (b.size() > 10 && !b.compare(0, 4, "RGBX")) {   // "RGBX", a count, then the folders (UTF-16, each ending in 0)
            std::wstring cur;
            for (size_t p = 8; p + 1 < b.size(); p += 2) {
                wchar_t c = wchar_t((unsigned char)b[p] | ((unsigned char)b[p + 1] << 8));
                if (c) cur += c;
                else if (!cur.empty()) dirs.push_back(cur), cur.clear();
            }
        }
        if (dirs.empty()) dirs.push_back(L"XboxGames");
        for (auto& d : dirs) InstScan(std::wstring(root) + d + L"\\", L"Content\\", out);
    }
}
// the folder picker; returns the game folder (trailing backslash) or empty
static std::wstring InstPickFolder(HWND owner)
{
    std::wstring r;
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IFileOpenDialog* d = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) {
        DWORD o = 0;
        d->GetOptions(&o);
        d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        d->SetTitle(Tf(L"The %s folder (with %s)", g_mod->game, g_mod->exe).c_str());
        IShellItem* it = nullptr;
        if (SUCCEEDED(d->Show(owner)) && SUCCEEDED(d->GetResult(&it))) {
            PWSTR p = nullptr;
            if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
                r = p;
                if (r.back() != L'\\') r += L'\\';
                CoTaskMemFree(p);
            }
            it->Release();
        }
        d->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return r;
}
// the files of the download that go into the game: the DLLs, this program, the readme and licences, and the ini when the
// game has none yet (a reinstall keeps the player's settings)
static bool InstWanted(const std::wstring& name)
{
    std::wstring l = name;
    for (auto& c : l) c = towlower(c);
    auto ends = [&](const wchar_t* e) { size_t n = wcslen(e); return l.size() > n && !l.compare(l.size() - n, n, e); };
    if (ends(L".dll") || ends(L".html")) return true;
    if (l == L"grayhorizon settings.exe") return true;
    if (!lstrcmpiW(name.c_str(), g_mod->ini)) return true;
    return ends(L".txt") && (!l.compare(0, 7, L"license") || !l.compare(0, 18, L"third_party_notices"));
}
// the copy itself (this process, or an elevated copy of it: --install-to); returns 0, or the Windows error of the file
// that failed (*failed: its name)
DWORD InstallCopy(const std::wstring& to, std::wstring* failed)
{
    bool gp = InstIsGamePass(to);
    bool four = gp || (GetFileAttributesW((to + L"xinput1_4.dll").c_str()) != INVALID_FILE_ATTRIBUTES &&
                       GetFileAttributesW((to + L"xinput1_3.dll").c_str()) == INVALID_FILE_ATTRIBUTES);
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((g_dir + L"*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD err = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring name = fd.cFileName;
        if (!InstWanted(name)) continue;
        std::wstring dst = name;
        if (four && !lstrcmpiW(name.c_str(), L"xinput1_3.dll")) dst = L"xinput1_4.dll";   // (the Game Pass games load XINPUT1_4)
        if (!lstrcmpiW(name.c_str(), g_mod->ini) && GetFileAttributesW((to + dst).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        if (!CopyFileW((g_dir + name).c_str(), (to + dst).c_str(), FALSE)) {
            err = GetLastError();
            if (failed) *failed = dst;
            break;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return err;
}
// --install-to <dir>: the copy with administrator rights (no window); the exit code is the Windows error, 0 done
int InstallHeadless(const std::wstring& to)
{
    std::wstring d = to;
    if (!d.empty() && d.back() != L'\\') d += L'\\';
    return int(InstallCopy(d, nullptr));
}
// the offer and the install; true: done here (installed and the game's copy of this program started, or cancelled) -
// wWinMain ends this copy
bool InstallOffer()
{
    std::vector<InstTarget> found;
    InstFindSteam(found);
    if (g_mod != &kMods[0]) InstFindGamePass(found);   // (FH4 has no Game Pass version GrayHorizon supports)
    std::wstring ver = gh::FileVersion(g_dir + L"xinput1_3.dll");
    if (ver.empty()) ver = L"?";
    for (;;) {
        // the choices: one per game found, then "choose the folder"
        std::vector<std::wstring> labels;
        std::vector<TASKDIALOG_BUTTON> btn;
        for (auto& t : found) {
            std::wstring had;
            for (const wchar_t* px : {L"xinput1_3.dll", L"xinput1_4.dll"})
                if (had.empty()) had = gh::FileVersion(t.dir + px);
            std::wstring top = t.gamePass ? Tr(L"Game Pass") : Tr(L"Steam"), note = t.dir.substr(0, t.dir.size() - 1);
            if (!had.empty()) note += L"\n" + Tf(L"GrayHorizon %s is installed here", had.c_str());
            labels.push_back(top + L"\n" + note);
        }
        labels.push_back(std::wstring(Tr(L"Choose the game folder...")) + L"\n" + Tf(L"The folder with %s", g_mod->exe));
        for (size_t i = 0; i < labels.size(); i++) btn.push_back({int(100 + i), labels[i].c_str()});
        std::wstring head = Tf(L"Install GrayHorizon %s into %s?", ver.c_str(), g_mod->game);
        std::wstring body = Tf(L"GrayHorizon Settings is running from the downloaded folder, not from the game:\n%s\n\n", g_dir.c_str()) +
                            (found.empty() ? Tf(L"%s was not found in Steam or Game Pass. Choose its folder:", g_mod->game)
                                           : std::wstring(Tr(L"Choose the game to install it into:")));
        std::wstring foot = Tr(L"Your game's own files are not changed. A GrayHorizon ini that is already there is kept, with your settings.");
        TASKDIALOGCONFIG tc{sizeof(tc)};
        tc.hInstance = g_inst;
        tc.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
        tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        tc.pszWindowTitle = L"GrayHorizon Settings";
        tc.pszMainIcon = MAKEINTRESOURCEW(1);   // (res/grayhorizon.ico)
        tc.pszMainInstruction = head.c_str();
        tc.pszContent = body.c_str();
        tc.pszFooter = foot.c_str();
        tc.pszFooterIcon = TD_INFORMATION_ICON;
        tc.cButtons = UINT(btn.size());
        tc.pButtons = btn.data();
        int pressed = 0;
        if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, nullptr)) || pressed < 100) return true;   // cancelled
        std::wstring to;
        if (size_t(pressed - 100) < found.size()) to = found[pressed - 100].dir;
        else {
            to = InstPickFolder(nullptr);
            if (to.empty()) continue;
            if (!InstHasExe(to) && InstHasExe(to + L"Content\\")) to += L"Content\\";   // (a Game Pass game's own folder)
            if (!InstHasExe(to)) {
                MessageBoxW(nullptr, Tf(L"%s is not in that folder:\n%s\n\nChoose the folder the game is installed in.", g_mod->exe, to.c_str()).c_str(),
                            L"GrayHorizon Settings", MB_ICONWARNING);
                continue;
            }
            if (!lstrcmpiW(to.c_str(), g_dir.c_str())) continue;
        }
        // not while the game or the game's GrayHorizon Settings runs: their files are in use
        for (;;) {
            HANDLE mx = OpenMutexW(SYNCHRONIZE, FALSE, (L"FHVR_settings_" + IniBase()).c_str());
            bool open = mx != nullptr;
            if (mx) CloseHandle(mx);
            if (!GameRunning() && !open) break;
            if (MessageBoxW(nullptr, Tf(L"Close %s and GrayHorizon Settings first, then press Retry.", g_mod->game).c_str(),
                            L"GrayHorizon Settings", MB_RETRYCANCEL | MB_ICONINFORMATION) != IDRETRY)
                return true;
        }
        std::wstring failed;
        DWORD err = InstIsGamePass(to) ? ERROR_ACCESS_DENIED : InstallCopy(to, &failed);   // (Game Pass folders: administrators only)
        if (err == ERROR_ACCESS_DENIED) {   // again with administrator rights: Windows asks
            SHELLEXECUTEINFOW se{sizeof(se)};
            se.fMask = SEE_MASK_NOCLOSEPROCESS;
            se.lpVerb = L"runas";
            se.lpFile = g_self.c_str();
            std::wstring dir = to.substr(0, to.size() - 1), args = L"--install-to \"" + dir + L"\"";
            se.lpParameters = args.c_str();
            se.lpDirectory = g_dir.c_str();
            se.nShow = SW_HIDE;
            if (!ShellExecuteExW(&se) || !se.hProcess) {
                MessageBoxW(nullptr, Tf(L"GrayHorizon was not installed: Windows did not allow changes in\n%s", dir.c_str()).c_str(),
                            L"GrayHorizon Settings", MB_ICONWARNING);
                continue;
            }
            WaitForSingleObject(se.hProcess, INFINITE);
            DWORD code = 1;
            GetExitCodeProcess(se.hProcess, &code);
            CloseHandle(se.hProcess);
            err = code, failed.clear();
        }
        if (err) {
            wchar_t* msg = nullptr;
            FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, err, 0,
                           reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
            std::wstring why = msg ? msg : Tf(L"Windows error %lu", err);
            if (msg) LocalFree(msg);
            MessageBoxW(nullptr, (Tf(L"GrayHorizon was not installed in\n%s\n\n", to.c_str()) + (failed.empty() ? L"" : failed + L": ") + why).c_str(),
                        L"GrayHorizon Settings", MB_ICONWARNING);
            continue;
        }
        MessageBoxW(nullptr, Tf(L"GrayHorizon %s is installed in\n%s\n\nGrayHorizon Settings opens from the game's folder now. "
                                L"The downloaded folder is not needed any more.", ver.c_str(), to.c_str()).c_str(),
                    L"GrayHorizon Settings", MB_ICONINFORMATION);
        ShellExecuteW(nullptr, L"open", (to + L"GrayHorizon Settings.exe").c_str(), nullptr, to.c_str(), SW_SHOWNORMAL);
        return true;
    }
}
