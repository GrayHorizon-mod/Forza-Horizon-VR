// ghlang.h - translations for GrayHorizon: the mods' headset menu and messages, and GrayHorizon Settings (2026-11-26).
// Shared: the source of truth is FHVRSettings\ghlang.h; each mod folder has a copy (like ghjoy.inc), and every copy
// builds in the same language files, FHVRSettings\lang\<code>.txt (the .rc files name them).
//
// The English text in the code is the key: GhTr("Recenter") gives the translation, or the English when there is none.
// Strings in tables that are filled before the language is known are marked N_("...") and translated where they are
// used. tools: FHVRSettings\lang\extract_strings.py lists every marked string, and which language files lack it.
//
// Language files (UTF-8): an English line, then its translation on the next line after "= ". A line starting with #
// is a comment. \n stands for a line break, \t for a tab, \\ for a backslash. Spaces at either end count. A missing or
// empty translation shows the English.
// Formats (the toasts, menu values, Settings' lines with numbers in them): the translation must have the same %
// conversions as the English, in the same order - or numbered (%1$s, %2$d) in any order, as Japanese often needs.
// A line that does not is dropped and the English is shown, so a bad line can never crash the game.
//
// [settings] language= in the game's ini: auto (Windows' display language; also when there is no line), en, de, fr,
// es, ja, zh, ru. lang\<code>.txt beside the ini wins over the built-in file, and any other code works when such a file
// is there - a player can fix or add a language without a new build.
#pragma once
#include <windows.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

// N_: a string to translate where it is used (the extractor finds it); nothing at run time
#ifndef N_
#define N_(s) s
#endif

struct GhLangInfo { const char* code; const wchar_t* name; };
// the drop-down in Settings, in this order (names in their own language)
inline const GhLangInfo kGhLangs[] = {
    {"en", L"English"},
    {"de", L"Deutsch"},
    {"fr", L"Fran\x00E7" L"ais"},
    {"es", L"Espa\x00F1" L"ol"},
    {"ja", L"\x65E5\x672C\x8A9E"},
    {"zh", L"\x7B80\x4F53\x4E2D\x6587"},
    {"ru", L"\x0420\x0443\x0441\x0441\x043A\x0438\x0439"},
};
inline const int kGhLangN = int(sizeof(kGhLangs) / sizeof(kGhLangs[0]));

struct GhLangTable {
    std::string code = "en";
    std::unordered_map<std::string, std::string> a;     // UTF-8
    std::unordered_map<std::wstring, std::wstring> w;   // the same, wide (Settings)
};
inline GhLangTable* volatile g_ghLang;   // published once, complete; never freed (read from any thread)

inline std::wstring GhWiden(const std::string& s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), &w[0], n);
    return w;
}
inline std::string GhNarrow(const std::wstring& w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// The % conversions of a printf format, in argument order ("i", "li", "f", "s" ...: the size each takes). false: it is
// not a format this file understands (a lone %, a * width).
inline bool GhFmtSig(const std::string& f, std::vector<std::string>& sig)
{
    sig.clear();
    std::vector<std::pair<int, std::string>> numbered;
    bool plain = false;
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] != '%') continue;
        if (++i >= f.size()) return false;
        if (f[i] == '%') continue;
        int n = 0;
        size_t j = i;
        while (j < f.size() && f[j] >= '0' && f[j] <= '9') n = n * 10 + (f[j++] - '0');
        if (j > i && j < f.size() && f[j] == '$') i = j + 1;
        else n = 0;
        while (i < f.size() && strchr("-+#0", f[i])) i++;   // (no space flag: "100% is" is words, not a conversion)
        if (i < f.size() && f[i] == '*') return false;
        while (i < f.size() && f[i] >= '0' && f[i] <= '9') i++;
        if (i < f.size() && f[i] == '.') {
            i++;
            if (i < f.size() && f[i] == '*') return false;
            while (i < f.size() && f[i] >= '0' && f[i] <= '9') i++;
        }
        std::string len;
        while (i < f.size() && strchr("hlLzjtwI", f[i])) {
            len += f[i++];
            if (len.back() == 'I')
                while (i < f.size() && f[i] >= '0' && f[i] <= '9') len += f[i++];
        }
        if (i >= f.size() || !strchr("diouxXcCeEfFgGaAsSp", f[i])) return false;
        char c = f[i];
        std::string t = len + (strchr("diouxXcC", c) ? "i" : strchr("eEfFgGaA", c) ? "f" : c == 'p' ? "p" : "s");
        if (n) numbered.push_back({n, t});
        else plain = true, sig.push_back(t);
    }
    if (numbered.empty()) return true;
    if (plain) return false;   // numbered and plain mixed
    std::sort(numbered.begin(), numbered.end());
    for (size_t k = 0; k < numbered.size(); k++) {
        if (numbered[k].first != int(k) + 1) return false;   // each of 1..n once
        sig.push_back(numbered[k].second);
    }
    return true;
}
// a translation may stand in for the English: the same conversions (plain text: the same number of % signs)
inline bool GhFmtSame(const std::string& en, const std::string& tr)
{
    std::vector<std::string> a, b;
    if (!GhFmtSig(en, a)) return std::count(en.begin(), en.end(), '%') == std::count(tr.begin(), tr.end(), '%');
    return GhFmtSig(tr, b) && a == b;
}

inline std::string GhUnescape(const std::string& s)
{
    std::string o;
    o.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[i + 1];
            if (c == 'n') { o += '\n'; i++; continue; }
            if (c == 't') { o += '\t'; i++; continue; }
            if (c == '\\') { o += '\\'; i++; continue; }
        }
        o += s[i];
    }
    return o;
}

// a language file into t; returns the number of lines used, *dropped the ones whose formats did not match
inline int GhLangParse(const std::string& text, GhLangTable& t, int* dropped)
{
    size_t p = text.size() >= 3 && !memcmp(text.data(), "\xEF\xBB\xBF", 3) ? 3 : 0;
    std::string en;
    bool haveEn = false;
    int used = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p);
        std::string line = text.substr(p, e == std::string::npos ? std::string::npos : e - p);
        p = e == std::string::npos ? text.size() : e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '=') {
            if (!haveEn) continue;
            haveEn = false;
            std::string tr = GhUnescape(line.substr(line.size() > 1 && line[1] == ' ' ? 2 : 1));
            if (tr.empty()) continue;
            if (!GhFmtSame(en, tr)) {
                if (dropped) ++*dropped;
                continue;
            }
            t.w[GhWiden(en)] = GhWiden(tr);
            t.a[en] = std::move(tr);
            used++;
            continue;
        }
        en = GhUnescape(line);
        haveEn = true;
    }
    return used;
}

// the language the ini asks for (lower case); auto = Windows' display language
inline std::string GhLangPick(const wchar_t* ini)
{
    wchar_t v[32] = L"";
    if (ini && *ini) GetPrivateProfileStringW(L"settings", L"language", L"auto", v, 32, ini);
    std::string c;
    for (wchar_t* q = v; *q; q++)
        if (*q != L' ' && *q != L'\t') c += char(*q < 128 ? tolower(int(*q)) : '?');
    if (!c.empty() && c != "auto") return c;
    switch (PRIMARYLANGID(GetUserDefaultUILanguage())) {
    case LANG_GERMAN: return "de";
    case LANG_FRENCH: return "fr";
    case LANG_SPANISH: return "es";
    case LANG_JAPANESE: return "ja";
    case LANG_CHINESE: return "zh";
    case LANG_RUSSIAN: return "ru";
    default: return "en";
    }
}

// Load the language for this ini (once, at start: before any thread asks for a string; until then, and for English,
// the English is shown). Returns the language used ("en" when no file was found). *info: one line for the log.
inline std::string GhLangInit(const wchar_t* ini, std::string* info = nullptr)
{
    std::string code = GhLangPick(ini);
    if (info) info->clear();
    if (code == "en") return code;
    std::string text, from;
    if (ini && *ini) {   // lang\<code>.txt beside the ini
        std::wstring path = ini;
        size_t sl = path.find_last_of(L"\\/");
        path = (sl == std::wstring::npos ? std::wstring() : path.substr(0, sl + 1)) + L"lang\\" + GhWiden(code) + L".txt";
        HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD sz = GetFileSize(f, nullptr), got = 0;
            if (sz != INVALID_FILE_SIZE && sz < (8u << 20)) {
                text.resize(sz);
                if (!sz || !ReadFile(f, &text[0], sz, &got, nullptr) || got != sz) text.clear();
            }
            CloseHandle(f);
            if (!text.empty()) from = "lang\\" + code + ".txt";
        }
    }
    if (text.empty()) {   // built in: RCDATA GHLANG_<CODE>
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&GhLangPick), &self);
        std::wstring name = L"GHLANG_";
        for (char ch : code) name += wchar_t(toupper(ch));
        if (HRSRC r = FindResourceW(self, name.c_str(), MAKEINTRESOURCEW(10) /* RT_RCDATA */))
            if (HGLOBAL g = LoadResource(self, r))
                if (const void* d = LockResource(g)) text.assign(static_cast<const char*>(d), SizeofResource(self, r)), from = "built in";
    }
    if (text.empty()) {
        if (info) *info = "language " + code + ": no translation found, English is used";
        return "en";
    }
    auto* t = new GhLangTable;
    t->code = code;
    int dropped = 0, used = GhLangParse(text, *t, &dropped);
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&g_ghLang), t);
    if (info) {
        char b[160];
        sprintf_s(b, "language %s (%s): %d lines, %d dropped (their %% formats differ from the English)", code.c_str(),
                  from.c_str(), used, dropped);
        *info = b;
    }
    return code;
}

inline const char* GhLangCode() { GhLangTable* t = g_ghLang; return t ? t->code.c_str() : "en"; }
// The font for the UI text: Segoe UI takes CJK characters from its linked fonts, Japanese first, so Simplified Chinese
// came out in two fonts (the characters Japanese does not have from another one, heavier). Chinese names its own.
inline const wchar_t* GhLangFontFace(const wchar_t* def) { return !strcmp(GhLangCode(), "zh") ? L"Microsoft YaHei UI" : def; }

// the translation of an English string (UTF-8), or the string itself
inline const char* GhTr(const char* en)
{
    GhLangTable* t = g_ghLang;
    if (!t || !en || !*en) return en;
    auto it = t->a.find(en);
    return it == t->a.end() ? en : it->second.c_str();
}
inline const wchar_t* GhTrW(const wchar_t* en)
{
    GhLangTable* t = g_ghLang;
    if (!t || !en || !*en) return en;
    auto it = t->w.find(en);
    return it == t->w.end() ? en : it->second.c_str();
}

// printf with the translated format (numbered arguments allowed) into buf; the English when the translation does not fit
inline int GhVFmt(char* buf, size_t n, const char* fmt, va_list ap)
{
    if (!n) return -1;
    const char* t = GhTr(fmt);
    if (t != fmt) {
        va_list c;
        va_copy(c, ap);
        int need = _vscprintf_p(t, c);
        va_end(c);
        if (need >= 0 && size_t(need) < n) {
            va_copy(c, ap);
            _vsprintf_p(buf, n, t, c);
            va_end(c);
            return need;
        }
    }
    int r = vsnprintf(buf, n, fmt, ap);
    buf[n - 1] = 0;
    return r;
}
inline int GhFmt(char* buf, size_t n, const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = GhVFmt(buf, n, fmt, ap);
    va_end(ap);
    return r;
}
template <size_t N> int GhFmt(char (&buf)[N], const char* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = GhVFmt(buf, N, fmt, ap);
    va_end(ap);
    return r;
}

// the wide form, as a string (Settings)
inline std::wstring GhVFmtW(const wchar_t* fmt, va_list ap)
{
    const wchar_t* t = GhTrW(fmt);
    va_list c;
    va_copy(c, ap);
    int need = _vscwprintf_p(t, c);
    va_end(c);
    if (need < 0 && t != fmt) {   // (cannot happen with a checked translation: the English then)
        t = fmt;
        va_copy(c, ap);
        need = _vscwprintf_p(t, c);
        va_end(c);
    }
    if (need < 0) return fmt;
    std::wstring s(size_t(need) + 1, L'\0');
    va_copy(c, ap);
    _vswprintf_p(&s[0], s.size(), t, c);
    va_end(c);
    s.resize(size_t(need));
    return s;
}
inline std::wstring GhFmtW(const wchar_t* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    std::wstring s = GhVFmtW(fmt, ap);
    va_end(ap);
    return s;
}
