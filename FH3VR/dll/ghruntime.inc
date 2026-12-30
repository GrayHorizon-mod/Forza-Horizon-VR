// ghruntime.inc - which OpenXR runtime the mod uses (gh?vr.ini [settings] runtime=), shared by all four
// mods and GrayHorizon Settings. Keep the copies identical (FH3VR/dll, FH4VR/dll, FH5VR/vr, FH6VR/vr,
// FHVRSettings).
//
// The OpenXR loader normally takes the system-wide runtime (HKLM\SOFTWARE\Khronos\OpenXR\1 ActiveRuntime),
// but XR_RUNTIME_JSON in the process environment overrides it. So the mod sets that variable in the game's
// own process before openxr_loader.dll loads: per game, for Steam and Game Pass alike (neither can pass
// environment variables to a game), and the system setting is left alone. The headset probe helper is a
// child process (environment inherited), so it asks the same runtime.
//
// runtime= values: blank / default = the system's active runtime (no change); a runtime's name or part of
// it (SteamVR, Pimax, "Virtual Desktop", ...) matched against the installed runtimes; or a full path to a
// runtime .json. A choice that is no longer installed falls back to the system default.
//
// Installed runtimes: HKLM\SOFTWARE\Khronos\OpenXR\1\AvailableRuntimes (value name = the .json path, DWORD
// 0 = enabled), plus the active one in case its installer didn't list it. Names come from the .json's
// runtime.name.
//
// Needs <windows.h>, <string>, <vector>. Everything is static: include it in one .cpp per binary.
#pragma comment(lib, "advapi32.lib")   // registry

struct GhRuntime {
    std::wstring json;   // the manifest path
    std::wstring name;   // runtime.name from it (or the file name)
    bool active = false; // the system-wide default
};

static std::wstring GhRtLower(std::wstring s)
{
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

static bool GhRtFileExists(const std::wstring& p)
{
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// runtime.name from a manifest; a tiny scan, not a JSON parser (the manifests are tiny and flat)
static std::wstring GhRtManifestName(const std::wstring& json)
{
    std::wstring fallback = json.substr(json.find_last_of(L"\\/") + 1);
    HANDLE f = CreateFileW(json.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return fallback;
    char buf[8192];
    DWORD n = 0;
    BOOL ok = ReadFile(f, buf, sizeof(buf) - 1, &n, nullptr);
    CloseHandle(f);
    if (!ok) return fallback;
    buf[n] = 0;
    const char* p = strstr(buf, "\"runtime\"");
    p = p ? strstr(p, "\"name\"") : nullptr;
    p = p ? strchr(p + 6, ':') : nullptr;
    p = p ? strchr(p, '"') : nullptr;
    const char* e = p ? strchr(p + 1, '"') : nullptr;
    if (!e || e - p < 2) return fallback;
    std::string s(p + 1, e);
    int wn = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], wn);
    return w;
}

static std::wstring GhRtActiveJson()
{
    wchar_t v[MAX_PATH * 2] = L"";
    DWORD cb = sizeof(v);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime",
                     RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, v, &cb) != ERROR_SUCCESS)
        return L"";
    return v;
}

// the installed (enabled, file present) 64-bit OpenXR runtimes, the active one first
static std::vector<GhRuntime> GhListRuntimes()
{
    std::vector<GhRuntime> out;
    std::wstring active = GhRtActiveJson();
    auto add = [&](const std::wstring& json) {
        if (json.empty() || !GhRtFileExists(json)) return;
        for (auto& r : out)
            if (GhRtLower(r.json) == GhRtLower(json)) return;
        GhRuntime r;
        r.json = json;
        r.name = GhRtManifestName(json);
        r.active = GhRtLower(json) == GhRtLower(active);
        out.push_back(r);
    };
    add(active);
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1\\AvailableRuntimes", 0,
                      KEY_READ | KEY_WOW64_64KEY, &k) == ERROR_SUCCESS) {
        for (DWORD i = 0;; i++) {
            wchar_t name[MAX_PATH * 2];
            DWORD nlen = MAX_PATH * 2, type = 0, val = 1, vlen = sizeof(val);
            LONG r = RegEnumValueW(k, i, name, &nlen, nullptr, &type, (BYTE*)&val, &vlen);
            if (r == ERROR_NO_MORE_ITEMS) break;
            if (r != ERROR_SUCCESS && r != ERROR_MORE_DATA) break;
            if (r == ERROR_SUCCESS && type == REG_DWORD && val == 0) add(name);
        }
        RegCloseKey(k);
    }
    return out;
}

// the runtime a runtime= value means; nullptr-equivalent (empty json) = the system default
static GhRuntime GhFindRuntime(const std::wstring& want, const std::vector<GhRuntime>& all)
{
    std::wstring w = GhRtLower(want);
    if (w.empty() || w == L"default" || w == L"system") return {};
    if ((w.find(L'\\') != std::wstring::npos || w.find(L'/') != std::wstring::npos) && GhRtFileExists(want)) {
        for (auto& r : all)
            if (GhRtLower(r.json) == w) return r;
        GhRuntime r;
        r.json = want;
        r.name = GhRtManifestName(want);
        return r;
    }
    for (auto& r : all)
        if (GhRtLower(r.name) == w) return r;
    for (auto& r : all)
        if (GhRtLower(r.name).find(w) != std::wstring::npos) return r;
    for (auto& r : all) {
        std::wstring file = GhRtLower(r.json.substr(r.json.find_last_of(L"\\/") + 1));
        if (file.find(w) != std::wstring::npos) return r;
    }
    return {};
}

// Read runtime= from the ini and point this process (and its children) at it. Call before
// openxr_loader.dll loads. 'note' gets one line for the log.
// force: a game that works with one runtime only (FH3: SteamVR, the one runtime that reaches into the Store app
// sandbox) passes its name; the ini's runtime= is then ignored.
static void GhApplyRuntime(const wchar_t* ini, wchar_t* note, size_t noteLen, const wchar_t* force = nullptr)
{
    wchar_t v[MAX_PATH * 2] = L"";
    GetPrivateProfileStringW(L"settings", L"runtime", L"", v, MAX_PATH * 2, ini);
    std::wstring want = force ? force : v;
    while (!want.empty() && iswspace(want.back())) want.pop_back();
    while (!want.empty() && iswspace(want.front())) want.erase(0, 1);
    auto all = GhListRuntimes();
    std::wstring list;
    for (auto& r : all) list += (list.empty() ? L"" : L", ") + r.name + (r.active ? L" (system default)" : L"");
    if (list.empty()) list = L"none found";
    GhRuntime pick = GhFindRuntime(want, all);
    if (!pick.json.empty()) {
        SetEnvironmentVariableW(L"XR_RUNTIME_JSON", pick.json.c_str());
        swprintf_s(note, noteLen, L"runtime%ls=%ls -> %ls (%ls); installed: %ls", force ? L" (forced for this game)" : L"",
                   want.c_str(), pick.name.c_str(), pick.json.c_str(), list.c_str());
        return;
    }
    if (force) {
        swprintf_s(note, noteLen, L"runtime: this game needs %ls, NOT FOUND - install it; trying the system default; installed: %ls",
                   force, list.c_str());
        return;
    }
    wchar_t env[8] = L"";
    bool outside = GetEnvironmentVariableW(L"XR_RUNTIME_JSON", env, 8) > 0;
    if (want.empty() || GhRtLower(want) == L"default" || GhRtLower(want) == L"system")
        swprintf_s(note, noteLen, L"runtime= system default%ls; installed: %ls",
                   outside ? L" (XR_RUNTIME_JSON already set outside the game - left as is)" : L"", list.c_str());
    else
        swprintf_s(note, noteLen, L"runtime=%ls NOT FOUND - using the system default; installed: %ls", want.c_str(),
                   list.c_str());
}
