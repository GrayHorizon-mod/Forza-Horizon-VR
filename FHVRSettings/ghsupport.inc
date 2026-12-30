// ghsupport.inc - the Support menu and the support package of GrayHorizon Settings (2026-12-03).
// Shared: FHVRSettings (FH4 / FH5 / FH6) and FH3VR\settings include this file from here.
//
// The Tools page (a tab since 2026-12-05; a menu behind a Tools button before that): the settings file, the log, the
// performance summary, the folders (logs, game, screenshots), Set up ReShade, copy the live status, save a picture of
// this window, and make a support package.
//
// Support package: one zip on the desktop (GrayHorizon-support-FH5-2026-12-03-0815.zip), shown in Explorer, ready to
// attach to a GitHub issue. It holds the mod's ini and logs from the data folder (gh?vr*.ini / *.log / *.txt, not the
// .bak copies or the F4 capture's .raw files), ReShade's log and ini when there are any, the live status, a picture of
// this window, system.txt (versions, Windows, CPU, GPU and driver, OpenXR runtime and API layers, the game folder's
// files, recent crashes of the game from the Windows event log) and, when ticked, the newest headset screenshot.
// Text files have the Windows user folder and the PC name blanked out: these go on public GitHub issues. The zip is
// stored (no compression): a few hundred KB of logs, and no zip library needed. Nothing is sent anywhere.
//
// Needs, from the including .cpp: g_mod, g_dir, g_data, g_self, g_wnd, g_liveText, Status, Tf, Tr, Open,
// InstalledVersion, GameRunning, GhRtActiveJson / GhListRuntimes (ghruntime.inc), gh::FileVersion - and it defines
// SupportExtraFiles(files) itself: more files for the package (FH3: FH3DataOut.ini; an empty function elsewhere).
// Include it after ghlook.inc, add ID_TOOL0 (190, ten ids) to the control ids and PG_TOOLS to the pages, and declare
// SupportToolsPage before Build calls it.
#include <wincodec.h>
#include <dxgi.h>
#include <winevt.h>
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "wevtapi.lib")
#pragma comment(lib, "ole32.lib")

void SupportExtraFiles(std::vector<std::wstring>& files);   // (each .cpp: full paths to add to the package)

// ---- small helpers ------------------------------------------------------------------------------------------------
static bool SupExists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

static std::wstring SupKnownFolder(REFKNOWNFOLDERID id)
{
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p)) && p) r = p;
    CoTaskMemFree(p);
    return r;
}

static std::wstring SupScreenshotDir() { std::wstring p = SupKnownFolder(FOLDERID_Pictures); return p.empty() ? p : p + L"\\GrayHorizon"; }

static std::string SupUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

static std::wstring SupFileName(const std::wstring& p) { size_t s = p.find_last_of(L"\\/"); return s == std::wstring::npos ? p : p.substr(s + 1); }

static std::wstring SupLower(std::wstring s) { for (auto& c : s) c = towlower(c); return s; }

static bool SupReadFile(const std::wstring& p, std::string& out, FILETIME* ft, ULONGLONG maxBytes)
{
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(f, &sz) && ULONGLONG(sz.QuadPart) <= maxBytes;
    if (ok && ft) GetFileTime(f, nullptr, nullptr, ft);
    if (ok) {
        out.resize(size_t(sz.QuadPart));
        DWORD got = 0;
        size_t at = 0;
        while (ok && at < out.size()) {
            DWORD want = DWORD(std::min<size_t>(out.size() - at, 1u << 20));
            ok = ReadFile(f, &out[at], want, &got, nullptr) && got;
            at += got;
        }
        out.resize(at);
        ok = true;   // a log the game is still writing may have grown or shrunk: what was read is kept
    }
    CloseHandle(f);
    return ok;
}

// ---- blanking out the user folder and the PC name ------------------------------------------------------------------
static void SupReplaceNoCase(std::string& s, const std::string& what, const std::string& with)
{
    if (what.size() < 3) return;
    auto low = [](char c) { return (c >= 'A' && c <= 'Z') ? char(c + 32) : c; };
    std::string r;
    r.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        bool hit = i + what.size() <= s.size();
        for (size_t k = 0; hit && k < what.size(); k++) hit = low(s[i + k]) == low(what[k]);
        if (hit) r += with, i += what.size();
        else r += s[i++];
    }
    s.swap(r);
}

struct SupBlank { std::string what, with; };
static std::vector<SupBlank> SupBlanks()
{
    std::vector<SupBlank> b;
    wchar_t prof[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH) && wcslen(prof) > 3) {
        std::wstring p = prof, q = p;
        for (auto& c : q) if (c == L'\\') c = L'/';
        std::wstring dbl;   // C:\\Users\\Name (as some logs and json write it)
        for (wchar_t c : p) { dbl += c; if (c == L'\\') dbl += L'\\'; }
        b.push_back({SupUtf8(dbl), "%USERPROFILE%"});
        b.push_back({SupUtf8(p), "%USERPROFILE%"});
        b.push_back({SupUtf8(q), "%USERPROFILE%"});
        // the 8.3 short form (C:\Users\USERNA~1) shows up in some paths
        wchar_t sh[MAX_PATH] = L"";
        if (GetShortPathNameW(prof, sh, MAX_PATH) && lstrcmpiW(sh, prof)) b.push_back({SupUtf8(sh), "%USERPROFILE%"});
    }
    wchar_t pc[MAX_COMPUTERNAME_LENGTH + 1] = L"";
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    if (GetComputerNameW(pc, &n) && n >= 3) b.push_back({SupUtf8(pc), "<PC>"});
    return b;
}

static void SupBlankText(std::string& s, const std::vector<SupBlank>& blanks)
{
    if (s.size() >= 2 && (unsigned char)s[0] == 0xFF && (unsigned char)s[1] == 0xFE) {   // UTF-16 (an ini saved that way)
        std::wstring w((s.size() - 2) / 2, 0);
        memcpy(&w[0], s.data() + 2, w.size() * 2);
        std::string u = SupUtf8(w);
        for (auto& b : blanks) SupReplaceNoCase(u, b.what, b.with);
        int n = MultiByteToWideChar(CP_UTF8, 0, u.c_str(), int(u.size()), nullptr, 0);
        std::wstring back(n, 0);
        MultiByteToWideChar(CP_UTF8, 0, u.c_str(), int(u.size()), &back[0], n);
        s.assign("\xFF\xFE", 2);
        s.append(reinterpret_cast<const char*>(back.data()), back.size() * 2);
        return;
    }
    for (auto& b : blanks) SupReplaceNoCase(s, b.what, b.with);
}

// ---- the zip (stored) ----------------------------------------------------------------------------------------------
struct SupZip {
    struct Entry { std::string name; DWORD crc, size, offset; WORD time, date; };
    std::string data;
    std::vector<Entry> entries;

    static DWORD Crc(const std::string& s)
    {
        static DWORD table[256];
        if (!table[1])
            for (DWORD i = 0; i < 256; i++) {
                DWORD c = i;
                for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
                table[i] = c;
            }
        DWORD c = 0xFFFFFFFFu;
        for (unsigned char b : s) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
        return c ^ 0xFFFFFFFFu;
    }
    void U16(WORD v) { data += char(v & 0xFF); data += char(v >> 8); }
    void U32(DWORD v) { U16(WORD(v & 0xFFFF)); U16(WORD(v >> 16)); }

    void Add(const std::wstring& name, const std::string& bytes, const FILETIME* ft = nullptr)
    {
        Entry e{SupUtf8(name), Crc(bytes), DWORD(bytes.size()), DWORD(data.size()), 0, 0x21};
        FILETIME use, loc;
        if (ft && (ft->dwLowDateTime || ft->dwHighDateTime)) use = *ft;
        else GetSystemTimeAsFileTime(&use);
        if (FileTimeToLocalFileTime(&use, &loc)) FileTimeToDosDateTime(&loc, &e.date, &e.time);
        U32(0x04034b50); U16(20); U16(0x0800); U16(0); U16(e.time); U16(e.date);   // (0x0800: the name is UTF-8)
        U32(e.crc); U32(e.size); U32(e.size); U16(WORD(e.name.size())); U16(0);
        data += e.name;
        data += bytes;
        entries.push_back(e);
    }
    std::string Finish()
    {
        DWORD cd = DWORD(data.size());
        for (auto& e : entries) {
            U32(0x02014b50); U16(20); U16(20); U16(0x0800); U16(0); U16(e.time); U16(e.date);
            U32(e.crc); U32(e.size); U32(e.size); U16(WORD(e.name.size())); U16(0); U16(0); U16(0); U16(0); U32(0); U32(e.offset);
            data += e.name;
        }
        DWORD cdSize = DWORD(data.size()) - cd;
        U32(0x06054b50); U16(0); U16(0); U16(WORD(entries.size())); U16(WORD(entries.size())); U32(cdSize); U32(cd); U16(0);
        return std::move(data);
    }
};

// ---- a picture of this window --------------------------------------------------------------------------------------
static bool SupWindowPng(HWND w, std::string& png)
{
    // This program is DPI-unaware: on a scaled monitor its own idea of window sizes is not the screen's. A
    // per-monitor-aware thread sees the window's real pixels, for the time of the picture.
    DPI_AWARENESS_CONTEXT dpiWas = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    struct DpiBack { DPI_AWARENESS_CONTEXT c; ~DpiBack() { if (c) SetThreadDpiAwarenessContext(c); } } dpiBack{dpiWas};
    // From the screen, as the player sees it: PrintWindow drew this window again at the monitor's scale (150%: a
    // cropped, enlarged corner, 2026-12-03). The window is in front - the player just clicked in it.
    RECT fr;
    if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof(fr))) && !GetWindowRect(w, &fr)) return false;
    int cw = fr.right - fr.left, ch = fr.bottom - fr.top;
    if (cw <= 0 || ch <= 0 || IsIconic(w)) return false;
    SetForegroundWindow(w);
    UpdateWindow(w);
    DwmFlush();
    Sleep(200);   // (the Support menu fading out)
    DwmFlush();
    HDC sdc = GetDC(nullptr), crop = CreateCompatibleDC(sdc);
    HBITMAP bc = CreateCompatibleBitmap(sdc, cw, ch);
    HGDIOBJ oc = SelectObject(crop, bc);
    bool ok = BitBlt(crop, 0, 0, cw, ch, sdc, fr.left, fr.top, SRCCOPY | CAPTUREBLT) != FALSE;
    SelectObject(crop, oc);
    DeleteDC(crop);
    ReleaseDC(nullptr, sdc);
    HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IWICImagingFactory* fac = nullptr;
    IWICBitmap* bmp = nullptr;
    IStream* st = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    ok = ok && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fac)));
    ok = ok && SUCCEEDED(fac->CreateBitmapFromHBITMAP(bc, nullptr, WICBitmapIgnoreAlpha, &bmp));
    ok = ok && SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &st));
    ok = ok && SUCCEEDED(fac->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc));
    ok = ok && SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache));
    ok = ok && SUCCEEDED(enc->CreateNewFrame(&frame, nullptr));
    ok = ok && SUCCEEDED(frame->Initialize(nullptr));
    ok = ok && SUCCEEDED(frame->WriteSource(bmp, nullptr));
    ok = ok && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
    if (ok) {
        STATSTG ss{};
        HGLOBAL hg = nullptr;
        ok = SUCCEEDED(st->Stat(&ss, STATFLAG_NONAME)) && SUCCEEDED(GetHGlobalFromStream(st, &hg));
        if (ok) {
            const char* p = static_cast<const char*>(GlobalLock(hg));
            ok = p != nullptr;
            if (ok) png.assign(p, size_t(ss.cbSize.QuadPart)), GlobalUnlock(hg);
        }
    }
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (bmp) bmp->Release();
    if (fac) fac->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    DeleteObject(bc);
    return ok && !png.empty();
}

static bool SupWriteFile(const std::wstring& p, const std::string& bytes)
{
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(f, bytes.data(), DWORD(bytes.size()), &put, nullptr) && put == bytes.size();
    CloseHandle(f);
    if (!ok) DeleteFileW(p.c_str());
    return ok;
}

static std::wstring SupStamp()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t s[32];
    swprintf_s(s, L"%04u-%02u-%02u-%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return s;
}

static std::wstring SupGame() { return std::wstring(L"FH") + g_mod->ini[2]; }

static void SupShowInExplorer(const std::wstring& file)
{
    ShellExecuteW(g_wnd, L"open", L"explorer.exe", (L"/select,\"" + file + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

static void SupOpenFolder(const std::wstring& dir)
{
    if (!SupExists(dir)) { Status(Tf(L"%s is not there yet.", dir.c_str()).c_str()); return; }
    ShellExecuteW(g_wnd, L"open", L"explorer.exe", (L"\"" + dir + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
}

// Save a picture of this window: Pictures\GrayHorizon (made if missing), or the data folder
void SupportSavePicture()
{
    std::string png;
    UpdateWindow(g_wnd);
    if (!SupWindowPng(g_wnd, png)) { Status(L"The picture of this window could not be made."); return; }
    std::wstring name = L"GrayHorizon Settings " + SupGame() + L" " + SupStamp() + L".png";
    std::wstring dir = SupScreenshotDir(), path;
    if (!dir.empty()) CreateDirectoryW(dir.c_str(), nullptr);
    if (!dir.empty() && SupWriteFile(dir + L"\\" + name, png)) path = dir + L"\\" + name;
    else if (SupWriteFile(g_data + name, png)) path = g_data + name;
    if (path.empty()) { Status(L"The picture of this window could not be saved."); return; }
    Status(Tf(L"Picture saved: %s", path.c_str()).c_str());
    SupShowInExplorer(path);
}

void SupportCopyStatus()
{
    if (g_liveText.empty()) { Status(L"No status has arrived yet: the game sends it while it runs."); return; }
    int n = MultiByteToWideChar(CP_ACP, 0, g_liveText.c_str(), int(g_liveText.size()), nullptr, 0);
    std::wstring txt(size_t(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, g_liveText.c_str(), int(g_liveText.size()), txt.data(), n);
    if (!g_liveVerdict.empty()) txt += L"\r\n Summary:   " + g_liveVerdict;   // (shown on its own line in the window, 2026-12-11)
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (txt.size() + 1) * sizeof(wchar_t));
    if (!h) return;
    wchar_t* p = static_cast<wchar_t*>(GlobalLock(h));
    memcpy(p, txt.c_str(), (txt.size() + 1) * sizeof(wchar_t));
    GlobalUnlock(h);
    if (OpenClipboard(g_wnd)) {
        EmptyClipboard();
        if (SetClipboardData(CF_UNICODETEXT, h)) h = nullptr;
        CloseClipboard();
    }
    if (h) { GlobalFree(h); Status(L"The status could not be copied."); }
    else Status(L"The live status is copied: paste it into a message or a GitHub issue.");
}

// ---- system.txt ----------------------------------------------------------------------------------------------------
static std::wstring SupReg(HKEY root, const wchar_t* key, const wchar_t* value)
{
    wchar_t v[512] = L"";
    DWORD cb = sizeof(v);
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND, nullptr, v, &cb) == ERROR_SUCCESS) return v;
    DWORD d = 0;
    cb = sizeof(d);
    if (RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &d, &cb) == ERROR_SUCCESS) return std::to_wstring(d);
    return L"";
}

static std::wstring SupFileLine(const std::wstring& path, const WIN32_FIND_DATAW& fd)
{
    FILETIME loc;
    SYSTEMTIME t{};
    FileTimeToLocalFileTime(&fd.ftLastWriteTime, &loc);
    FileTimeToSystemTime(&loc, &t);
    ULONGLONG size = (ULONGLONG(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
    std::wstring v = gh::FileVersion(path);
    wchar_t s[512];
    swprintf_s(s, L"  %-44s %12llu  %04u-%02u-%02u %02u:%02u  %s\r\n", fd.cFileName, size, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
               v.empty() ? L"" : (L"v" + v).c_str());
    return s;
}

static void SupOpenXrLayers(std::wstring& o, HKEY root, const wchar_t* rootName)
{
    HKEY k;
    if (RegOpenKeyExW(root, L"SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit", 0, KEY_READ, &k) != ERROR_SUCCESS) return;
    for (DWORD i = 0;; i++) {
        wchar_t name[1024];
        DWORD nl = 1024, type = 0, val = 1, cb = sizeof(val);
        LONG e = RegEnumValueW(k, i, name, &nl, nullptr, &type, reinterpret_cast<BYTE*>(&val), &cb);
        if (e == ERROR_NO_MORE_ITEMS) break;
        if ((e != ERROR_SUCCESS && e != ERROR_MORE_DATA) || type != REG_DWORD) continue;
        o += Tf(L"  %s %s  %s%s\r\n", rootName, val == 0 ? L"on " : L"off", name, SupExists(name) ? L"" : L"  (file missing)");
    }
    RegCloseKey(k);
}

// Crashes of the game in the last 14 days, from the Windows event log (Application Error / Windows Error Reporting)
static void SupCrashes(std::wstring& o)
{
    std::wstring exe = SupLower(g_mod->exe);
    const wchar_t* q = L"*[System[(Provider[@Name='Application Error'] or Provider[@Name='Windows Error Reporting'] or "
                       L"Provider[@Name='Application Hang']) and TimeCreated[timediff(@SystemTime) <= 1209600000]]]";
    EVT_HANDLE h = EvtQuery(nullptr, L"Application", q, EvtQueryChannelPath | EvtQueryReverseDirection);
    if (!h) { o += L"  (the event log could not be read)\r\n"; return; }
    int found = 0, seen = 0;
    EVT_HANDLE ev[16];
    DWORD got = 0;
    while (found < 8 && seen < 400 && EvtNext(h, 16, ev, 2000, 0, &got)) {
        for (DWORD i = 0; i < got; i++, seen++) {
            DWORD need = 0, props = 0;
            EvtRender(nullptr, ev[i], EvtRenderEventXml, 0, nullptr, &need, &props);
            std::wstring xml(need / sizeof(wchar_t) + 1, 0);
            if (found < 8 && EvtRender(nullptr, ev[i], EvtRenderEventXml, DWORD(xml.size() * sizeof(wchar_t)), &xml[0], &need, &props)) {
                xml.resize(wcslen(xml.c_str()));
                if (SupLower(xml).find(exe) != std::wstring::npos) {
                    // the <Data> values, one line, and the time
                    std::wstring when, line;
                    size_t t = xml.find(L"SystemTime='");
                    if (t == std::wstring::npos) t = xml.find(L"SystemTime=\"");
                    if (t != std::wstring::npos) when = xml.substr(t + 12, 19);
                    for (size_t a = xml.find(L"<Data"); a != std::wstring::npos; a = xml.find(L"<Data", a + 1)) {
                        size_t gt = xml.find(L'>', a), end = xml.find(L"</Data>", a);
                        if (gt == std::wstring::npos || xml[gt - 1] == L'/') continue;
                        if (end == std::wstring::npos || end < gt) break;
                        std::wstring v = xml.substr(gt + 1, end - gt - 1);
                        for (auto& c : v) if (c == L'\r' || c == L'\n') c = L' ';
                        if (v.size() > 200) v = v.substr(0, 200) + L"...";
                        if (!v.empty()) line += (line.empty() ? L"" : L" | ") + v;
                    }
                    o += L"  " + when + L" UTC  " + line + L"\r\n";
                    found++;
                }
            }
            EvtClose(ev[i]);
        }
    }
    EvtClose(h);
    if (!found) o += L"  none\r\n";
}

static std::wstring SupSystemText(const std::vector<std::wstring>& left)
{
    std::wstring o;
    SYSTEMTIME t;
    GetLocalTime(&t);
    o += Tf(L"GrayHorizon support package, %04u-%02u-%02u %02u:%02u\r\n\r\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    o += Tf(L"Game:                %s%s\r\n", g_mod->game, GameRunning() ? L"  (running)" : L"");
    std::wstring iv = InstalledVersion();
    o += Tf(L"GrayHorizon:         %s\r\n", iv == L"0" ? L"(no version: the mod's DLL is missing or older than 2026-10-16)" : iv.c_str());
    std::wstring sv = gh::FileVersion(g_self);
    o += Tf(L"GrayHorizon Settings %s\r\n", sv.empty() ? L"?" : sv.c_str());
    std::wstring gv = gh::FileVersion(g_dir + g_mod->exe);
    if (!gv.empty()) o += Tf(L"Game exe:            %s\r\n", gv.c_str());
    o += Tf(L"Install:             %s\r\n", g_dir == g_data ? L"files beside the game (Steam or similar)" :
                                            L"files in Documents\\GrayHorizon (Microsoft Store / Game Pass)");
    o += L"Game folder:         " + g_dir + L"\r\nData folder:         " + g_data + L"\r\n\r\n";

    const wchar_t* cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::wstring product = SupReg(HKEY_LOCAL_MACHINE, cv, L"ProductName"), build = SupReg(HKEY_LOCAL_MACHINE, cv, L"CurrentBuild");
    if (_wtoi(build.c_str()) >= 22000 && product.compare(0, 10, L"Windows 10") == 0) product.replace(8, 2, L"11");   // (the registry still says 10)
    o += Tf(L"Windows:             %s %s, build %s.%s\r\n", product.c_str(), SupReg(HKEY_LOCAL_MACHINE, cv, L"DisplayVersion").c_str(),
            build.c_str(), SupReg(HKEY_LOCAL_MACHINE, cv, L"UBR").c_str());
    std::wstring cpu = SupReg(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString");
    while (!cpu.empty() && cpu.back() == L' ') cpu.pop_back();
    o += L"CPU:                 " + cpu + L"\r\n";
    MEMORYSTATUSEX ms{sizeof(ms)};
    if (GlobalMemoryStatusEx(&ms)) o += Tf(L"Memory:              %.1f GB (%.1f GB free)\r\n", ms.ullTotalPhys / 1073741824.0, ms.ullAvailPhys / 1073741824.0);
    IDXGIFactory1* f = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
        IDXGIAdapter1* a = nullptr;
        std::vector<std::wstring> gpus;   // (one line each: the same card can be listed more than once)
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            LARGE_INTEGER drv{};
            std::wstring dv;
            if (SUCCEEDED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &drv)))
                dv = Tf(L"%u.%u.%u.%u", HIWORD(drv.HighPart), LOWORD(drv.HighPart), HIWORD(drv.LowPart), LOWORD(drv.LowPart));
            std::wstring g = Tf(L"%s, %.1f GB, driver %s", d.Description, d.DedicatedVideoMemory / 1073741824.0, dv.c_str());
            if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) && std::find(gpus.begin(), gpus.end(), g) == gpus.end()) gpus.push_back(g);
            a->Release();
        }
        for (auto& g : gpus) o += L"GPU:                 " + g + L"\r\n";
        f->Release();
    }

    o += L"\r\nOpenXR runtime (system): " + GhRtActiveJson() + L"\r\nInstalled runtimes:\r\n";
    for (auto& r : GhListRuntimes()) o += Tf(L"  %s%s  %s\r\n", r.active ? L"* " : L"  ", r.name.c_str(), r.json.c_str());
    o += L"OpenXR API layers (implicit):\r\n";
    SupOpenXrLayers(o, HKEY_LOCAL_MACHINE, L"HKLM");
    SupOpenXrLayers(o, HKEY_CURRENT_USER, L"HKCU");

    o += L"\r\nGame folder files (dll, exe, ini, json, asi):\r\n";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_dir + L"*").c_str(), &fd);
    int n = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring nm = SupLower(fd.cFileName);
            size_t dot = nm.find_last_of(L'.');
            std::wstring ext = dot == std::wstring::npos ? L"" : nm.substr(dot);
            if (ext != L".dll" && ext != L".exe" && ext != L".ini" && ext != L".json" && ext != L".asi") continue;
            if (++n > 250) { o += L"  ...\r\n"; break; }
            o += SupFileLine(g_dir + fd.cFileName, fd);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    o += Tf(L"\r\nCrashes of %s in the last 14 days (Windows event log):\r\n", g_mod->exe);
    SupCrashes(o);

    if (!left.empty()) {
        o += L"\r\nLeft out (too big):\r\n";
        for (auto& l : left) o += L"  " + l + L"\r\n";
    }
    return o;
}

// ---- the package ---------------------------------------------------------------------------------------------------
static std::wstring SupNewestScreenshot(ULONGLONG* size)
{
    std::wstring dir = SupScreenshotDir(), best;
    if (dir.empty()) return best;
    FILETIME bt{};
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return best;
    do {
        std::wstring nm = SupLower(fd.cFileName);
        bool pic = nm.size() > 4 && (nm.compare(nm.size() - 4, 4, L".jpg") == 0 || nm.compare(nm.size() - 4, 4, L".png") == 0);
        if (!pic || nm.find(L"grayhorizon settings") == 0) continue;   // (not our own window pictures)
        if (CompareFileTime(&fd.ftLastWriteTime, &bt) > 0) {
            bt = fd.ftLastWriteTime;
            best = dir + L"\\" + fd.cFileName;
            *size = (ULONGLONG(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return best;
}

// The mod's own files in the data folder: gh5vr.ini, gh5vr_panels.ini, gh5vr.log, gh5vr.prev1.log, gh5vr_stats.txt ...
static void SupDataFiles(std::vector<std::wstring>& files)
{
    std::wstring prefix = IniBase();   // gh5vr
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_data + prefix + L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            std::wstring nm = SupLower(fd.cFileName);
            size_t dot = nm.find_last_of(L'.');
            std::wstring ext = dot == std::wstring::npos ? L"" : nm.substr(dot);
            if (nm.find(L".bak") != std::wstring::npos) continue;   // backup copies
            if (ext == L".ini" || ext == L".log" || ext == L".txt") files.push_back(g_data + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (const wchar_t* rs : {L"ReShade.log", L"ReShade.ini", L"ReShadePreset.ini"}) {
        if (SupExists(g_dir + rs)) files.push_back(g_dir + rs);
        if (g_data != g_dir && SupExists(g_data + rs)) files.push_back(g_data + rs);
    }
}

void SupportPackage()
{
    // the picture first, while nothing covers the window
    std::string png;
    UpdateWindow(g_wnd);
    SupWindowPng(g_wnd, png);

    ULONGLONG shotSize = 0;
    std::wstring shot = SupNewestScreenshot(&shotSize);
    std::wstring shotLine = shot.empty() ? L"" : Tf(L"Add the newest headset screenshot (%s, %.1f MB)", SupFileName(shot).c_str(), shotSize / 1048576.0);
    TASKDIALOG_BUTTON btn[] = {{IDOK, L""}};
    std::wstring make = Tr(L"Make the package");
    btn[0].pszButtonText = make.c_str();
    std::wstring main = Tr(L"Zip up GrayHorizon's settings and logs for a bug report?");
    std::wstring body = Tr(L"The package holds the settings, the logs of this game session and the three before it, the performance summary, "
                           L"the live status, a picture of this window, and a list of your PC's parts, VR runtime, game folder files and recent "
                           L"game crashes.\n\nYour Windows user folder and PC name are blanked out. Nothing is sent anywhere: the zip goes on "
                           L"your desktop, ready to attach to a GitHub issue.");
    TASKDIALOGCONFIG tc{sizeof(tc)};
    tc.hwndParent = g_wnd;
    tc.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    tc.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    tc.pszWindowTitle = L"GrayHorizon Settings";
    tc.pszMainInstruction = main.c_str();
    tc.pszContent = body.c_str();
    tc.cButtons = 1;
    tc.pButtons = btn;
    tc.nDefaultButton = IDOK;
    if (!shot.empty()) tc.pszVerificationText = shotLine.c_str();
    int pressed = 0;
    BOOL addShot = FALSE;
    if (FAILED(TaskDialogIndirect(&tc, &pressed, nullptr, &addShot)))   // (no TaskDialog: a plain question, without the screenshot)
        pressed = MessageBoxW(g_wnd, (main + L"\n\n" + body).c_str(), L"GrayHorizon Settings", MB_OKCANCEL | MB_ICONQUESTION) == IDOK ? IDOK : 0;
    if (pressed != IDOK) return;

    HCURSOR oldCur = SetCursor(LoadCursorW(nullptr, IDC_WAIT));
    Status(L"Making the support package...");
    auto blanks = SupBlanks();
    std::wstring folder = L"GrayHorizon-support-" + SupGame() + L"-" + SupStamp() + L"/";
    SupZip zip;
    std::vector<std::wstring> files, left;
    SupDataFiles(files);
    SupportExtraFiles(files);
    const ULONGLONG kMaxText = 24ull << 20;
    std::vector<std::wstring> done;
    for (auto& p : files) {
        std::wstring key = SupLower(p);
        if (std::find(done.begin(), done.end(), key) != done.end()) continue;
        done.push_back(key);
        std::string bytes;
        FILETIME ft{};
        if (!SupReadFile(p, bytes, &ft, kMaxText)) {
            if (SupExists(p)) left.push_back(SupFileName(p));
            continue;
        }
        SupBlankText(bytes, blanks);
        std::wstring name = SupFileName(p);
        if (p.compare(0, g_dir.size(), g_dir) == 0 && g_dir != g_data) name = L"game folder/" + name;   // (ReShade's, in a Game Pass install)
        zip.Add(folder + name, bytes, &ft);
    }
    if (!g_liveText.empty()) {
        std::string st = g_liveText;
        SupBlankText(st, blanks);
        zip.Add(folder + L"live status.txt", st);
    }
    if (!png.empty()) zip.Add(folder + L"settings window.png", png);
    if (addShot && !shot.empty()) {
        std::string bytes;
        FILETIME ft{};
        if (SupReadFile(shot, bytes, &ft, 64ull << 20)) zip.Add(folder + SupFileName(shot), bytes, &ft);
        else left.push_back(SupFileName(shot));
    }
    {
        std::string sys = SupUtf8(SupSystemText(left));
        SupBlankText(sys, blanks);
        zip.Add(folder + L"system.txt", "\xEF\xBB\xBF" + sys);   // (BOM: Notepad shows the UTF-8 right)
    }
    std::string bytes = zip.Finish();

    std::wstring name = L"GrayHorizon-support-" + SupGame() + L"-" + SupStamp() + L".zip";
    std::wstring desk = SupKnownFolder(FOLDERID_Desktop), path;
    if (!desk.empty() && SupWriteFile(desk + L"\\" + name, bytes)) path = desk + L"\\" + name;
    else if (SupWriteFile(g_data + name, bytes)) path = g_data + name;   // (FH3's sandbox: no desktop - its LocalState folder)
    SetCursor(oldCur);
    if (path.empty()) { Status(L"The support package could not be saved."); return; }
    Status(Tf(L"Support package saved (%.1f MB): %s", bytes.size() / 1048576.0, path.c_str()).c_str());
    SupShowInExplorer(path);
}

// (Save in an accent colour, AccentButtonDraw, moved to ghlook.inc as GhButtonDraw on 2026-12-10: every button is drawn there)

// ---- the Tools page (2026-12-05, GrayHorizon: the Tools menu became a tab of its own, one button per entry) --------------
// Each button is ID_TOOL0 + its T_ number. Needs, from the including .cpp: Mk, Place, BtnW, PG_TOOLS, ID_TOOL0, and
// a note function for the words over each group (passed in, it lives in Build).
enum { T_INI = 0, T_LOG, T_STATS, T_DATA, T_GAME, T_SHOTS, T_RS, T_COPY, T_PIC, T_PKG, T_COUNT };
template <class Note> int SupportToolsPage(int x, int y, int w, Note note)
{
    // (2026-12-10, step 2 of the look: a card per group - icon, title, words - and its buttons in rows under them, each
    // as wide as its words; ghlook.inc draws the cards. x / w: where the controls go; the card reaches 14 points past them.)
    struct Group { wchar_t glyph; const wchar_t* head; const wchar_t* text; std::vector<std::pair<int, const wchar_t*>> btn; };
    std::vector<Group> groups = {
        {0xE8A5, N_(L"Files"), N_(L"The settings file, the mod's log and its performance summary open in Notepad."),
         {{T_INI, N_(L"Open the settings file")}, {T_LOG, N_(L"Open the log")}, {T_STATS, N_(L"Open the performance summary")}}},
        {0xE8B7, N_(L"Folders"), nullptr,
         {{T_DATA, g_data == g_dir ? N_(L"Open the game folder (settings and logs)") : N_(L"Open the folder with the settings and logs")},
          {T_GAME, N_(L"Open the game folder")}, {T_SHOTS, N_(L"Open the screenshots folder")}}},
        // (the ReShade card went 2026-12-13, GrayHorizon: one Set up ReShade button, on the Options page beside its switch)
        {0xE9CE, N_(L"Help"), N_(L"For a GitHub issue: the support package is one zip on the desktop with the settings, the logs, the live "
                                L"status and a picture of this window. Your Windows user name and PC name are blanked out. Nothing is sent anywhere."),
         {{T_COPY, N_(L"Copy the live status")}, {T_PIC, N_(L"Save a picture of this window")}, {T_PKG, N_(L"Make a support package...")}}},
    };
    for (auto& g : groups) {
        int cy = GhCardBegin(PG_TOOLS, x - 14, y, w + 28, g.glyph, g.head, g.text), bx = x;
        if (g.glyph == 0xE9CE) {   // Help: the Safe mode switch first (from the Options page, GrayHorizon 2026-12-13), its words under it
            for (int i = 0; i < kCheckN; i++)
                if (!wcscmp(kChecks[i].key, L"safe_mode")) {
                    Place(Mk(L"BUTTON", kChecks[i].label, BS_AUTOCHECKBOX | WS_TABSTOP, x, cy, w / 2, 20, ID_CHECK0 + i), PG_TOOLS);
                    cy += 22;
                    cy += note(N_(L"Disables custom shaders and extra hooks to troubleshoot crashes"), PG_TOOLS, x + 46, cy, w - 46, g_small) + 12;
                }
        }
        for (auto& b : g.btn) {
            if (b.first == T_GAME && g_data == g_dir) continue;   // (the same folder as the one above)
            int bw = BtnW(b.second, 120);
            if (bw > w) bw = w;
            if (bx > x && bx + bw > x + w) bx = x, cy += 36;   // (no room left on this row: the next)
            Place(Mk(L"BUTTON", b.second, BS_PUSHBUTTON | WS_TABSTOP, bx, cy, bw, 30, ID_TOOL0 + b.first), PG_TOOLS);
            bx += bw + 8;
        }
        y = GhCardEnd(cy + 30);
    }
    return y;
}
// a Tools page button: true when it was one
bool SupportToolCommand(int id)
{
    if (id < ID_TOOL0 || id >= ID_TOOL0 + T_COUNT) return false;
    switch (id - ID_TOOL0) {
    case T_INI: Open(g_mod->ini); break;
    case T_LOG: Open(g_mod->log); break;
    case T_STATS: Open(g_mod->stats); break;
    case T_DATA: SupOpenFolder(g_data); break;
    case T_GAME: SupOpenFolder(g_dir); break;
    case T_SHOTS: SupOpenFolder(SupScreenshotDir()); break;
    case T_COPY: SupportCopyStatus(); break;
    case T_PIC: SupportSavePicture(); break;
    case T_PKG: SupportPackage(); break;
    case T_RS: if (!g_rsBusy) PostMessageW(g_wnd, WM_COMMAND, ID_RSSETUP, 0); break;
    }
    return true;
}
