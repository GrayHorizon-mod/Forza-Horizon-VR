// GrayHorizon updates - see ghupdate.h.
#define UNICODE
#define _UNICODE
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>
#include <ctype.h>
#include <stdlib.h>
#include <wchar.h>
#include "ghupdate.h"
#include "ghlang.h"   // the progress lines, translated (2026-11-26)
#include "ghupdate_key.h"   // kPubKey: the public half of GrayHorizon's update key (written by gh_sign keygen)

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")

namespace gh {

// gh-update2.txt since 1.3.0 (2026-11-07): releases carry only the zips and this list. gh-update.txt (read by Settings
// before 1.3.0) stays the frozen 1.3.0 list, its single files in the legacy-1.3.0 pre-release, so old Settings update
// to 1.3.0 first and then see the newest release from here.
const wchar_t kUpdateUrl[] = L"https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/latest/download/gh-update2.txt";

namespace {

const wchar_t kTmp[] = L"gh-update.tmp\\";
const wchar_t kOld[] = L".gh-old";

std::wstring Widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
    return w;
}
std::wstring Num(unsigned long long v) { return std::to_wstring(v); }
std::wstring WinErr(const wchar_t* what, DWORD e) { return std::wstring(what) + L" (Windows error " + Num(e) + L")"; }

struct Inet {
    HINTERNET h = nullptr;
    ~Inet() { if (h) WinHttpCloseHandle(h); }
};

bool Unhex(const std::string& s, unsigned char* out, size_t n)
{
    if (s.size() != 2 * n) return false;
    for (size_t i = 0; i < n; i++) {
        int v = 0;
        for (int k = 0; k < 2; k++) {
            char c = s[2 * i + k];
            int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return false;
            v = v * 16 + d;
        }
        out[i] = (unsigned char)v;
    }
    return true;
}
std::string Trim(std::string s)
{
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' || s.back() == '\t')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    return s.substr(i);
}
// a plain file name: no folders, no drive, no "..", not a settings file
bool SafeName(const std::wstring& n)
{
    if (n.empty() || n.size() > 100 || n == L"." || n == L"..") return false;
    for (wchar_t c : n)
        if (c < 32 || wcschr(L"\\/:*?\"<>|", c)) return false;
    if (n.back() == L'.' || n.back() == L' ') return false;
    size_t dot = n.find_last_of(L'.');
    if (dot != std::wstring::npos && !_wcsicmp(n.c_str() + dot, L".ini")) return false;
    return true;
}
bool WriteAll(const std::wstring& path, const std::string& data, DWORD* e)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return *e = GetLastError(), false;
    DWORD w = 0;
    BOOL ok = WriteFile(f, data.data(), DWORD(data.size()), &w, nullptr) && w == data.size();
    *e = ok ? 0 : GetLastError();
    CloseHandle(f);
    return ok != FALSE;
}
bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }

}   // namespace

bool HttpGet(const std::wstring& url, std::string* body, unsigned long long maxBytes, std::wstring* err)
{
    body->clear();
    URL_COMPONENTS uc{sizeof(uc)};
    wchar_t host[256], path[2048], extra[1024];
    uc.lpszHostName = host, uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path, uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra, uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return *err = L"not a web address: " + url, false;
    bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    // plain http only for a test server on this PC
    if (!https && _wcsicmp(host, L"127.0.0.1") && _wcsicmp(host, L"localhost")) return *err = L"not an https address: " + url, false;
    Inet s, c, r;
    s.h = WinHttpOpen(L"GrayHorizon-Settings", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s.h) s.h = WinHttpOpen(L"GrayHorizon-Settings", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s.h) return *err = WinErr(L"no internet access", GetLastError()), false;
    WinHttpSetTimeouts(s.h, 10000, 10000, 20000, 30000);
    if (!(c.h = WinHttpConnect(s.h, host, uc.nPort, 0))) return *err = WinErr(L"could not reach the server", GetLastError()), false;
    // (redirects are followed - GitHub sends the files from another host - but never from https to plain http)
    r.h = WinHttpOpenRequest(c.h, L"GET", (std::wstring(path) + extra).c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                             https ? WINHTTP_FLAG_SECURE : 0);
    if (!r.h || !WinHttpSendRequest(r.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(r.h, nullptr))
        return *err = WinErr(L"no answer from the server", GetLastError()), false;
    DWORD status = 0, sz = sizeof(status);
    WinHttpQueryHeaders(r.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) return *err = L"the server answered " + Num(status) + L" for " + url, false;
    char buf[65536];
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(r.h, buf, sizeof(buf), &got)) return *err = WinErr(L"the download broke off", GetLastError()), false;
        if (!got) break;
        if (body->size() + got > maxBytes) return *err = L"larger than expected: " + url, false;
        body->append(buf, got);
    }
    return true;
}

std::string Sha256Hex(const void* p, size_t n)
{
    unsigned char h[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, PUCHAR(p), ULONG(n), h, 32) != 0) return {};
    static const char* hex = "0123456789abcdef";
    std::string s;
    for (unsigned char b : h) s += hex[b >> 4], s += hex[b & 15];
    return s;
}

bool Sha256File(const std::wstring& path, std::string* hex)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(f, &sz);
    std::string d(size_t(sz.QuadPart), '\0');
    DWORD got = 0;
    bool ok = sz.QuadPart < 0x7fffffff && (d.empty() || (ReadFile(f, &d[0], DWORD(d.size()), &got, nullptr) && got == d.size()));
    CloseHandle(f);
    if (ok) *hex = Sha256Hex(d.data(), d.size());
    return ok;
}

bool VerifyList(const std::string& text, std::wstring* err)
{
    size_t at = text.rfind("\nsignature=");
    if (at == std::string::npos) return *err = L"the update list is not signed", false;
    unsigned char sig[64], hash[32];
    if (!Unhex(Trim(text.substr(at + 11)), sig, 64)) return *err = L"the update list's signature is damaged", false;
    std::string signedPart = text.substr(0, at + 1);
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, PUCHAR(signedPart.data()), ULONG(signedPart.size()), hash, 32) != 0)
        return *err = L"SHA-256 is not available", false;
    struct { BCRYPT_ECCKEY_BLOB h; unsigned char xy[64]; } blob{{BCRYPT_ECDSA_PUBLIC_P256_MAGIC, 32}, {}};
    memcpy(blob.xy, kPubKey, 64);
    BCRYPT_KEY_HANDLE key = nullptr;
    NTSTATUS st = BCryptImportKeyPair(BCRYPT_ECDSA_P256_ALG_HANDLE, nullptr, BCRYPT_ECCPUBLIC_BLOB, &key, PUCHAR(&blob), sizeof(blob), 0);
    if (st != 0) return *err = L"the update key could not be loaded", false;
    st = BCryptVerifySignature(key, nullptr, hash, 32, sig, 64, 0);
    BCryptDestroyKey(key);
    if (st != 0) return *err = L"the update list is NOT signed by GrayHorizon - ignored", false;
    return true;
}

bool ParseList(const std::string& text, const char* section, UpdInfo* out, std::wstring* err)
{
    *out = {};
    if (!VerifyList(text, err)) return false;
    std::string body = text.substr(0, text.rfind("\nsignature=") + 1), sec, base;
    bool fmt = false;
    for (size_t i = 0; i < body.size();) {
        size_t e = body.find('\n', i);
        if (e == std::string::npos) e = body.size();
        std::string line = Trim(body.substr(i, e - i));
        i = e + 1;
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') { sec = line.substr(1, line.find(']') - 1); continue; }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (sec.empty()) {
            if (k == "format") {
                if (v != "1") return *err = L"the update list needs a newer GrayHorizon Settings - download it from GitHub", false;
                fmt = true;
            } else if (k == "base") base = v;
            continue;
        }
        if (sec != section) continue;
        if (k == "version") out->version = Widen(v);
        else if (k == "notes") {
            for (char& c : v)
                if (c == '|') c = '\n';
            out->notes = Widen(v);
        } else if (k == "file") {
            std::string f[4];
            size_t p = 0;
            for (int n = 0; n < 4; n++) {
                size_t q = n < 3 ? v.find('|', p) : v.size();
                if (q == std::string::npos) return *err = L"the update list has a broken file line", false;
                f[n] = v.substr(p, q - p), p = q + 1;
            }
            UpdFile u;
            u.name = u.target = Widen(f[0]);
            u.url = f[1].rfind("https://", 0) == 0 || f[1].rfind("http://", 0) == 0 ? Widen(f[1]) : Widen(base + f[1]);
            u.size = _strtoui64(f[2].c_str(), nullptr, 10);
            u.sha256 = f[3];
            for (char& c : u.sha256) c = char(tolower(c));
            if (!SafeName(u.target) || u.sha256.size() != 64 || !u.size) return *err = L"the update list names a file it may not change: " + u.target, false;
            out->files.push_back(u);
        } else if (k == "zip") {
            size_t a = v.find('|'), b = a == std::string::npos ? a : v.find('|', a + 1);
            if (b == std::string::npos) return *err = L"the update list has a broken zip line", false;
            std::string z = v.substr(0, a);
            out->zipUrl = z.rfind("https://", 0) == 0 || z.rfind("http://", 0) == 0 ? Widen(z) : Widen(base + z);
            out->zipSize = _strtoui64(v.substr(a + 1, b - a - 1).c_str(), nullptr, 10);
            out->zipSha256 = v.substr(b + 1);
            for (char& c : out->zipSha256) c = char(tolower(c));
            if (out->zipSha256.size() != 64 || !out->zipSize) return *err = L"the update list has a broken zip line", false;
        }
    }
    if (!fmt) return *err = L"the update list has no format line", false;
    if (out->version.empty() || out->files.empty()) return *err = L"the update list has nothing for " + Widen(section), false;
    return true;
}

bool FetchList(const std::wstring& url, const char* section, UpdInfo* out, std::wstring* err)
{
    std::string text;
    return HttpGet(url, &text, 1 << 20, err) && ParseList(text, section, out, err);
}

int CompareVersions(const std::wstring& a, const std::wstring& b)
{
    const wchar_t *p = a.c_str(), *q = b.c_str();
    for (int i = 0; i < 4; i++) {
        unsigned long x = wcstoul(p, const_cast<wchar_t**>(&p), 10), y = wcstoul(q, const_cast<wchar_t**>(&q), 10);
        if (x != y) return x < y ? -1 : 1;
        if (*p == L'.') p++;
        if (*q == L'.') q++;
    }
    return 0;
}

std::wstring FileVersion(const std::wstring& path)
{
    DWORD dummy = 0, n = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (!n) return {};
    std::vector<char> d(n);
    VS_FIXEDFILEINFO* fi = nullptr;
    UINT len = 0;
    if (!GetFileVersionInfoW(path.c_str(), 0, n, d.data()) || !VerQueryValueW(d.data(), L"\\", (void**)&fi, &len) || !fi || !fi->dwFileVersionMS)
        return {};
    return Num(HIWORD(fi->dwFileVersionMS)) + L"." + Num(LOWORD(fi->dwFileVersionMS)) + L"." + Num(HIWORD(fi->dwFileVersionLS));
}

std::vector<UpdFile> Changed(const std::wstring& dir, const UpdInfo& u)
{
    std::vector<UpdFile> r;
    for (auto& f : u.files) {
        std::string h;
        if (!Sha256File(dir + f.target, &h) || h != f.sha256) r.push_back(f);
    }
    return r;
}

namespace {
// the download folder and whatever is left in it
void RemoveTmp(const std::wstring& dir)
{
    std::wstring tmp = dir + kTmp;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((tmp + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((tmp + fd.cFileName).c_str());
    while (FindNextFileW(h, &fd));
    FindClose(h);
    RemoveDirectoryW(tmp.c_str());
}
bool InstallInner(const std::wstring& dir, const UpdInfo& u, const std::wstring& self, bool* selfReplaced, bool* denied,
                  std::wstring* err, SayFn say, void* ctx);
}   // namespace

bool Install(const std::wstring& dir, const UpdInfo& u, const std::wstring& self, bool* selfReplaced, bool* denied,
             std::wstring* err, SayFn say, void* ctx)
{
    bool ok = InstallInner(dir, u, self, selfReplaced, denied, err, say, ctx);
    RemoveTmp(dir);   // failed or not: the folder keeps no half-finished download
    return ok;
}

namespace {
// The changed files out of the game's zip into tmp, each checked against the list. Windows' own tar.exe (Windows 10
// 1803 and later) unpacks them: the zip is GrayHorizon-FH<n>.zip (with the version in the name before 1.3.0), files at the top. false + *err:
// not done, and the update stops there (2026-11-29: releases have had no single files since 1.3.0, so the one-by-one
// fallback could only end in a 404 that hid the real reason - e.g. an antivirus removing a file right after unpacking).
bool FromZip(const std::wstring& tmp, const UpdInfo& u, const std::vector<UpdFile>& todo, std::wstring* err, SayFn say, void* ctx)
{
    say(ctx, GhFmtW(L"Downloading the update (%s MB) ...", Num((u.zipSize + 524288) >> 20).c_str()));
    std::string data;
    if (!HttpGet(u.zipUrl, &data, u.zipSize, err)) return false;
    if (data.size() != u.zipSize || Sha256Hex(data.data(), data.size()) != u.zipSha256)
        return *err = L"the zip did not arrive intact (size or SHA-256 differs from the update list)", false;
    std::wstring zip = tmp + L"gh-update.zip";
    DWORD e = 0;
    if (!WriteAll(zip, data, &e)) return *err = WinErr((L"could not write " + zip).c_str(), e), false;
    data.clear();
    say(ctx, GhTrW(L"Unpacking ..."));
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = std::wstring(sys) + L"\\tar.exe", cmd = L"\"" + tar + L"\" -xf \"" + zip + L"\" -C \"" + tmp.substr(0, tmp.size() - 1) + L"\"";
    for (auto& f : todo) cmd += L" \"" + f.name + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(tar.c_str(), &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return *err = WinErr(L"could not start tar.exe", GetLastError()), false;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    DeleteFileW(zip.c_str());
    if (code) return *err = L"tar.exe could not unpack the zip (exit code " + Num(code) + L"; an antivirus blocking one of the files can cause this)", false;
    for (auto& f : todo) {
        if (GetFileAttributesW((tmp + f.name).c_str()) == INVALID_FILE_ATTRIBUTES)
            return *err = f.name + L" was removed right after it was unpacked, most likely by Windows Security or another antivirus. "
                                   L"That is a false alarm: the file is part of GrayHorizon. Allow it under Windows Security > Virus & threat "
                                   L"protection > Protection history, then update again", false;
        if (f.name != f.target && !MoveFileExW((tmp + f.name).c_str(), (tmp + f.target).c_str(), MOVEFILE_REPLACE_EXISTING))
            return *err = WinErr((L"could not rename " + f.name).c_str(), GetLastError()), false;
        std::string h;
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (!GetFileAttributesExW((tmp + f.target).c_str(), GetFileExInfoStandard, &fa) ||
            ((unsigned long long)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) != f.size || !Sha256File(tmp + f.target, &h) || h != f.sha256)
            return *err = f.name + L" in the zip does not match the update list", false;
    }
    return true;
}

bool InstallInner(const std::wstring& dir, const UpdInfo& u, const std::wstring& self, bool* selfReplaced, bool* denied,
                  std::wstring* err, SayFn say, void* ctx)
{
    *selfReplaced = *denied = false;
    std::vector<UpdFile> todo = Changed(dir, u);
    if (todo.empty()) return true;
    std::wstring tmp = dir + kTmp;
    CreateDirectoryW(tmp.c_str(), nullptr);
    DWORD e = 0;
    // 1. everything downloaded and checked before the game folder changes: out of the zip (one by one only for a list
    //    without a zip line, from before 1.2.1)
    std::wstring zipErr;
    bool zipped = !u.zipUrl.empty() && FromZip(tmp, u, todo, &zipErr, say, ctx);
    if (!u.zipUrl.empty() && !zipped) return *err = zipErr + L"\n\nNothing was changed.", false;   // no single files to fall back on
    for (size_t i = 0; i < todo.size() && !zipped; i++) {
        auto& f = todo[i];
        say(ctx, GhFmtW(L"Downloading %s (%s of %s, %s MB) ...", f.target.c_str(), Num(i + 1).c_str(), Num(todo.size()).c_str(),
                    Num((f.size + 524288) >> 20).c_str()));
        std::string data;
        if (!HttpGet(f.url, &data, f.size, err)) return false;
        if (data.size() != f.size || Sha256Hex(data.data(), data.size()) != f.sha256)
            return *err = f.target + L" did not arrive intact (size or SHA-256 differs from the update list) - nothing was changed", false;
        if (!WriteAll(tmp + f.target, data, &e)) {
            *denied = e == ERROR_ACCESS_DENIED;
            return *err = WinErr((L"could not write " + tmp + f.target).c_str(), e), false;
        }
    }
    // 2. the swap: each old file becomes *.gh-old (renaming works even for this running program), the new one
    //    takes its place; on any failure the files already swapped go back
    say(ctx, GhTrW(L"Installing ..."));
    std::vector<std::pair<std::wstring, bool>> done;   // target, had an old file
    bool ok = true;
    for (auto& f : todo) {
        std::wstring t = dir + f.target, old = t + kOld;
        bool had = Exists(t);
        if (had && !MoveFileExW(t.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            e = GetLastError(), ok = false;
            *err = WinErr((f.target + L" is in use or protected").c_str(), e);
            break;
        }
        if (!MoveFileExW((tmp + f.target).c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            e = GetLastError(), ok = false;
            if (had) MoveFileExW(old.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING);
            *err = WinErr((L"could not put " + f.target + L" in place").c_str(), e);
            break;
        }
        done.push_back({t, had});
    }
    if (!ok) {
        *denied = e == ERROR_ACCESS_DENIED;
        for (auto it = done.rbegin(); it != done.rend(); ++it) {
            if (it->second) MoveFileExW((it->first + kOld).c_str(), it->first.c_str(), MOVEFILE_REPLACE_EXISTING);
            else DeleteFileW(it->first.c_str());
        }
        *err += L" - the old files are back in place";
        return false;
    }
    for (auto& d : done) {
        if (!_wcsicmp(d.first.c_str(), self.c_str())) *selfReplaced = true;
        DeleteFileW((d.first + kOld).c_str());   // fails for this running program's old copy: CleanOld at the next start
    }
    return true;
}
}   // namespace

void CleanOld(const std::wstring& dir)
{
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"*" + kOld).c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do DeleteFileW((dir + fd.cFileName).c_str());
        while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveTmp(dir);
}

}   // namespace gh
