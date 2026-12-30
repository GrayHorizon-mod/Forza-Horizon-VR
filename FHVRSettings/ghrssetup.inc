// ---- Set up ReShade (2026-11-28, Options page button). ReShade's own setup cannot write to a Game Pass game (it finds
// the locked WindowsApps copy), and the mod does not need anything that setup puts in the game folder anyway: the mod
// loads ReShade64.dll itself (reshade_dll=) and makes its own OpenXR layer file for it. So this button fetches only what
// is needed, from the same places ReShade's setup uses, into ReShade's folder for this game (the folder of the ini, or
// reshade_folder=):
//   <folder>\ReShade\ReShade64.dll   taken out of the official full add-on setup from reshade.me (the setup is a zip
//                                    with the DLLs in it; Windows' tar.exe unpacks it). The setup has to be signed by
//                                    ReShade's own certificate (pinned below; the same one since 2019, valid to 2039).
//   <folder>\reshade-shaders\        the "Standard effects" and SweetFX packages (ReShade's setup ticks both by default)
//   <folder>\ReShade.ini             made if missing; the shader folder added to its search paths if not there;
//                                    "Effect Runtime Sync" (built into ReShade: the monitor's overlay drives the headset)
//                                    taken out of DisabledAddons
//   the ini                          reshade=1, reshade_dll=<that DLL>
// The full add-on build is needed: the standard one turns all add-ons off in online games (Effect Runtime Sync and
// GrayHorizon's monitor-off with them). The setup is never run. Shared by both Settings sources (FHVRSettings, FH3VR):
// they define g_wnd, g_ini, g_mod->game, Tr, Tf, Status, UpdLog, GameRunning and gh::HttpGet before this, and
//   std::wstring RsFolder();        where ReShade\ReShade64.dll and reshade-shaders\ go
//   std::wstring RsConfigFolder();  the folder of the ReShade.ini ReShade uses (FH3: LocalState\ReShade)
//   void RsAfterSetup();            on the window's thread once it is done (FH3: the d3d12.dll copy, layer file, listing)
#include <wintrust.h>
#include <softpub.h>
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")

const UINT WM_GH_RSSAY = WM_APP + 41, WM_GH_RSDONE = WM_APP + 42;
struct RsSetupResult { bool ok = false; std::wstring err, version, dll; };
bool g_rsBusy;

namespace rss {

const char kCertSha1[] = "589690208A5E52FB96980C4A6698F50ACD47C49F";   // CN=ReShade, E=info@reshade.me (2019-03-16 .. 2039-12-31)
const wchar_t kSite[] = L"https://reshade.me/";
const wchar_t* const kShaderZips[] = {
    L"https://github.com/crosire/reshade-shaders/archive/slim.zip",   // Standard effects
    L"https://github.com/CeeJayDK/SweetFX/archive/master.zip",        // SweetFX by CeeJay.dk
};

void Say(const std::wstring& t) { PostMessageW(g_wnd, WM_GH_RSSAY, 0, LPARAM(new std::wstring(t))); }

std::wstring Err(const wchar_t* what, DWORD e) { return std::wstring(what) + L" (Windows error " + std::to_wstring(e) + L")"; }

bool Write(const std::wstring& path, const std::string& data, std::wstring* err)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return *err = Err((L"could not write " + path).c_str(), GetLastError()), false;
    DWORD wr = 0;
    bool ok = WriteFile(f, data.data(), DWORD(data.size()), &wr, nullptr) && wr == data.size();
    DWORD e = GetLastError();
    CloseHandle(f);
    if (!ok) return *err = Err((L"could not write " + path).c_str(), e), false;
    return true;
}

// Windows' own tar.exe (Windows 10 1803 and later): 0 = done
DWORD Tar(const std::wstring& args)
{
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = std::wstring(sys) + L"\\tar.exe", cmd = L"\"" + tar + L"\" " + args;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tar.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return 0xFFFFFFFF;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    return code;
}

// signed, unchanged since signing, and by ReShade's certificate. ReShade signs with its own certificate, which Windows
// does not know (WinVerifyTrust: untrusted root) - the signature itself must still be intact, and the certificate is
// pinned by its SHA-1.
bool SignedByReShade(const std::wstring& path, std::wstring* err)
{
    WINTRUST_FILE_INFO fi{sizeof(fi)};
    fi.pcwszFilePath = path.c_str();
    WINTRUST_DATA wd{sizeof(wd)};
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    wd.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    GUID act = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG st = WinVerifyTrust(nullptr, &act, &wd);
    bool ok = false;
    std::string thumb;
    if (st == ERROR_SUCCESS || st == CERT_E_UNTRUSTEDROOT || st == CERT_E_CHAINING) {
        CRYPT_PROVIDER_DATA* pd = WTHelperProvDataFromStateData(wd.hWVTStateData);
        CRYPT_PROVIDER_SGNR* sg = pd ? WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0) : nullptr;
        if (sg && sg->csCertChain && sg->pasCertChain && sg->pasCertChain[0].pCert) {
            BYTE h[20];
            DWORD n = sizeof(h);
            if (CertGetCertificateContextProperty(sg->pasCertChain[0].pCert, CERT_SHA1_HASH_PROP_ID, h, &n) && n == 20) {
                char hx[41];
                for (int i = 0; i < 20; i++) sprintf_s(hx + i * 2, 3, "%02X", h[i]);
                thumb = hx;
                ok = thumb == kCertSha1;
            }
        }
    }
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &act, &wd);
    if (!ok) {
        wchar_t m[200];
        if (thumb.empty()) swprintf_s(m, L"ReShade's setup is not properly signed (check 0x%08lX) - not used", (unsigned long)st);
        else swprintf_s(m, L"ReShade's setup is signed by another certificate (%hs) - not used", thumb.c_str());
        *err = m;
    }
    return ok;
}

// the newest full add-on setup on reshade.me's front page: "/downloads/ReShade_Setup_6.8.0_Addon.exe"
bool FindSetup(std::wstring* url, std::wstring* ver, std::wstring* err)
{
    std::string page;
    if (!gh::HttpGet(kSite, &page, 4u << 20, err)) return *err = L"reshade.me: " + *err, false;
    const char pre[] = "/downloads/ReShade_Setup_", post[] = "_Addon.exe";
    for (size_t at = page.find(pre); at != std::string::npos; at = page.find(pre, at + 1)) {
        size_t v0 = at + sizeof(pre) - 1, v1 = v0;
        while (v1 < page.size() && (isdigit((unsigned char)page[v1]) || page[v1] == '.')) v1++;
        if (v1 > v0 && !page.compare(v1, sizeof(post) - 1, post)) {
            std::string v = page.substr(v0, v1 - v0);
            *ver = std::wstring(v.begin(), v.end());
            *url = std::wstring(L"https://reshade.me/downloads/ReShade_Setup_") + *ver + L"_Addon.exe";
            return true;
        }
    }
    return *err = L"no add-on download found on reshade.me (the page may have changed)", false;
}

bool HasText(const std::wstring& path, const char* s)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = GetFileSize(f, nullptr), rd = 0;
    std::string b(n, '\0');
    ReadFile(f, &b[0], n, &rd, nullptr);
    CloseHandle(f);
    return b.find(s) != std::string::npos;
}

std::wstring Lower(std::wstring s)
{
    for (auto& c : s) c = towlower(c);
    return s;
}

// ReShade.ini: comma lists. The shader folder in the search paths, Effect Runtime Sync not disabled.
void FixReShadeIni(const std::wstring& folder, const std::wstring& cfgFolder)
{
    CreateDirectoryW(cfgFolder.c_str(), nullptr);
    std::wstring cfg = cfgFolder + L"\\ReShade.ini";
    bool same = !_wcsicmp(folder.c_str(), cfgFolder.c_str());   // relative paths when the shaders sit beside the ini
    bool fresh = GetFileAttributesW(cfg.c_str()) == INVALID_FILE_ATTRIBUTES;
    wchar_t b[4096];
    struct { const wchar_t *key, *rel; } paths[] = {{L"EffectSearchPaths", L".\\reshade-shaders\\Shaders\\**"},
                                                    {L"TextureSearchPaths", L".\\reshade-shaders\\Textures\\**"}};
    for (auto& p : paths) {
        GetPrivateProfileStringW(L"GENERAL", p.key, L"", b, 4096, cfg.c_str());
        std::wstring abs = folder + (p.rel + 1), mine = same ? p.rel : abs;   // folder\reshade-shaders\...
        std::wstring cur = b, low = Lower(cur), r = Lower(p.rel), a = Lower(abs);
        r = r.substr(0, r.size() - 3), a = a.substr(0, a.size() - 3);          // without "\**"
        if ((same && low.find(r) != std::wstring::npos) || low.find(a) != std::wstring::npos) continue;
        WritePrivateProfileStringW(L"GENERAL", p.key, (cur.empty() ? mine : mine + L"," + cur).c_str(), cfg.c_str());
    }
    if (fresh) WritePrivateProfileStringW(L"INPUT", L"KeyOverlay", L"36,0,0,0", cfg.c_str());   // Home, ReShade's default
    GetPrivateProfileStringW(L"ADDON", L"DisabledAddons", L"", b, 4096, cfg.c_str());
    std::wstring in = b, out;
    bool dropped = false;
    for (size_t s = 0; s <= in.size();) {
        size_t e = in.find(L',', s);
        if (e == std::wstring::npos) e = in.size();
        std::wstring item = in.substr(s, e - s);
        if (!_wcsicmp(item.c_str(), L"Effect Runtime Sync")) dropped = true;
        else if (!item.empty()) out += (out.empty() ? L"" : L",") + item;
        s = e + 1;
    }
    if (dropped) WritePrivateProfileStringW(L"ADDON", L"DisabledAddons", out.c_str(), cfg.c_str());
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, cfg.c_str());
}

bool Run(RsSetupResult* r)
{
    std::wstring folder = RsFolder(), dir = folder + L"\\ReShade", url;
    CreateDirectoryW(folder.c_str(), nullptr);
    if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return r->err = Err((L"could not make " + dir).c_str(), GetLastError()), false;

    Say(Tr(L"ReShade: looking for the newest version on reshade.me ..."));
    if (!FindSetup(&url, &r->version, &r->err)) return false;
    Say(Tf(L"ReShade: downloading ReShade %s (full add-on version) ...", r->version.c_str()));
    std::string data;
    if (!gh::HttpGet(url, &data, 64u << 20, &r->err)) return r->err = L"reshade.me: " + r->err, false;
    std::wstring setup = dir + L"\\ReShade_Setup.tmp", unpack = dir + L"\\unpack.tmp";
    if (!Write(setup, data, &r->err)) return false;
    data.clear();
    bool ok = SignedByReShade(setup, &r->err);
    if (ok) {
        CreateDirectoryW(unpack.c_str(), nullptr);
        DWORD code = Tar(L"-xf \"" + setup + L"\" -C \"" + unpack + L"\" ReShade64.dll");
        std::wstring got = unpack + L"\\ReShade64.dll";
        if (code || GetFileAttributesW(got.c_str()) == INVALID_FILE_ATTRIBUTES)
            ok = false, r->err = L"tar.exe could not take ReShade64.dll out of the setup (exit code " + std::to_wstring(code) + L")";
        else if (HasText(got, "limited add-on functionality"))   // only the standard build has this text
            ok = false, r->err = L"the download is the standard ReShade, not the full add-on version";
        else {
            r->dll = dir + L"\\ReShade64.dll";
            if (!MoveFileExW(got.c_str(), r->dll.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
                ok = false, r->err = Err((L"could not put ReShade64.dll in " + dir + L" (is the game still running?)").c_str(), GetLastError());
        }
        DeleteFileW(got.c_str());
        RemoveDirectoryW(unpack.c_str());
    }
    DeleteFileW(setup.c_str());
    if (!ok) return false;

    std::wstring shaders = folder + L"\\reshade-shaders";
    CreateDirectoryW(shaders.c_str(), nullptr);
    for (int i = 0; i < 2; i++) {
        Say(Tf(L"ReShade: downloading effects (%d of 2) ...", i + 1));
        if (!gh::HttpGet(kShaderZips[i], &data, 64u << 20, &r->err)) return r->err = L"GitHub: " + r->err, false;
        std::wstring zip = dir + L"\\shaders.tmp";
        if (!Write(zip, data, &r->err)) return false;
        data.clear();
        // the zip's top folder (reshade-shaders-slim\, SweetFX-master\) dropped: its Shaders\ and Textures\ go in as they are
        DWORD code = Tar(L"-xf \"" + zip + L"\" -C \"" + shaders + L"\" --strip-components=1 \"*/Shaders\" \"*/Textures\"");
        DeleteFileW(zip.c_str());
        if (code) return r->err = L"tar.exe could not unpack the effects (exit code " + std::to_wstring(code) + L")", false;
    }

    FixReShadeIni(folder, RsConfigFolder());
    WritePrivateProfileStringW(L"settings", L"reshade", L"1", g_ini.c_str());
    WritePrivateProfileStringW(L"settings", L"reshade_dll", r->dll.c_str(), g_ini.c_str());
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());
    return true;
}

DWORD WINAPI Thread(void*)
{
    auto* r = new RsSetupResult{};
    r->ok = Run(r);
    if (!PostMessageW(g_wnd, WM_GH_RSDONE, 0, LPARAM(r))) delete r;
    return 0;
}

}   // namespace rss

void OnReShadeSetup(int button, int check)
{
    if (g_rsBusy) return;
    if (GameRunning()) {
        MessageBoxW(g_wnd, Tf(L"Close %s first: the game holds ReShade's files while it runs.", g_mod->game).c_str(),
                    Tr(L"Set up ReShade"), MB_ICONINFORMATION);
        return;
    }
    std::wstring folder = RsFolder();
    std::wstring msg = Tf(L"This downloads ReShade (the full add-on version) from reshade.me, and its standard effects and SweetFX "
                          L"from GitHub, into:\n%s\n\nReShade is made by crosire, not by GrayHorizon. Nothing is installed in Windows "
                          L"and ReShade's own setup is not needed. ReShade effects in VR is turned on.\n\nContinue?", folder.c_str());
    if (MessageBoxW(g_wnd, msg.c_str(), Tr(L"Set up ReShade"), MB_YESNO | MB_ICONQUESTION) != IDYES) return;
    g_rsBusy = true;
    EnableWindow(GetDlgItem(g_wnd, button), FALSE);
    if (HANDLE t = CreateThread(nullptr, 0, rss::Thread, nullptr, 0, nullptr)) CloseHandle(t);
    else g_rsBusy = false, EnableWindow(GetDlgItem(g_wnd, button), TRUE);
    (void)check;
}

void OnReShadeSetupDone(RsSetupResult* r, int button, int check)
{
    g_rsBusy = false;
    EnableWindow(GetDlgItem(g_wnd, button), TRUE);
    if (r->ok) {
        UpdLog(L"reshade: set up ReShade " + r->version + L" (" + r->dll + L")");
        CheckDlgButton(g_wnd, check, BST_CHECKED);
        RsAfterSetup();
        Status(Tf(L"ReShade %s is set up. It starts with the game.", r->version.c_str()).c_str());
        MessageBoxW(g_wnd, Tf(L"ReShade %s is set up for %s.\n\nStart the game and press Home on the keyboard for ReShade's overlay "
                              L"(on the monitor). Effects you turn on there show in the headset too. While you drive, the "
                              L"monitor shows the game without effects, which saves time; they show there while the overlay is open.",
                              r->version.c_str(), g_mod->game).c_str(),
                    Tr(L"Set up ReShade"), MB_ICONINFORMATION);
    } else {
        UpdLog(L"reshade: setup failed - " + r->err);
        Status(Tf(L"ReShade was not set up: %s", r->err.c_str()).c_str());
        MessageBoxW(g_wnd, Tf(L"ReShade was not set up:\n%s", r->err.c_str()).c_str(), Tr(L"Set up ReShade"), MB_ICONWARNING);
    }
    delete r;
}
