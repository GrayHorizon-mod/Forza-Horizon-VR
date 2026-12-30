// GrayHorizon updates: the signed update list on GitHub, downloads checked against it, and the swap of the files in
// the game folder. Used by GrayHorizon Settings; gh_sign.exe makes and signs the list.
//
// The update list (gh-update.txt, UTF-8, attached to every GitHub release):
//     format=1
//     base=https://github.com/GrayHorizon-mod/Forza-Horizon-VR/releases/download/<tag>/
//     [fh6]
//     version=1.0.1
//     notes=First line|second line
//     file=<name in the game folder>|<asset name or https address>|<size>|<sha256>
//     ...
//     zip=<asset name or https address of the game's zip>|<size>|<sha256>      (since 1.2.1)
//     signature=<128 hex digits: ECDSA P-256 over SHA-256 of everything before this line>
// Only lists signed with GrayHorizon's private key are used; every file must match its size and SHA-256 before
// anything in the game folder changes. *.ini names are refused, so the player's settings are never replaced.
// With a zip line, the changed files are taken out of the game's zip (one download, the same zip people install by
// hand), each still checked against its file line; without one, or if that fails, each file is fetched on its own.
// (Settings before 1.2.1 skip the zip line: releases keep the single files while players still update from those.)
#pragma once
#include <string>
#include <vector>

namespace gh {

// The list of the latest release ("latest" on GitHub = the newest release that is not marked pre-release).
extern const wchar_t kUpdateUrl[];

struct UpdFile {
    std::wstring name;          // its name in the update list and the zip
    std::wstring target;        // file name in the game folder (Game Pass: xinput1_3.dll goes in as xinput1_4.dll)
    std::wstring url;
    unsigned long long size = 0;
    std::string sha256;         // lower-case hex
};
struct UpdInfo {
    std::wstring version, notes;   // notes: '|' already turned into line breaks
    std::vector<UpdFile> files;
    std::wstring zipUrl;        // the game's zip ("" = none in the list)
    unsigned long long zipSize = 0;
    std::string zipSha256;
};

typedef void (*SayFn)(void* ctx, const std::wstring& text);

bool HttpGet(const std::wstring& url, std::string* body, unsigned long long maxBytes, std::wstring* err);
// the signature line checked; false + *err when the list is not signed by GrayHorizon's key
bool VerifyList(const std::string& text, std::wstring* err);
// VerifyList, then this game's section ("fh4" / "fh5" / "fh6")
bool ParseList(const std::string& text, const char* section, UpdInfo* out, std::wstring* err);
bool FetchList(const std::wstring& url, const char* section, UpdInfo* out, std::wstring* err);

std::string Sha256Hex(const void* p, size_t n);
bool Sha256File(const std::wstring& path, std::string* hex);
int CompareVersions(const std::wstring& a, const std::wstring& b);   // <0, 0, >0
std::wstring FileVersion(const std::wstring& path);                   // "1.0.0" from the version resource, or ""

// The files of `u` that differ from the ones in `dir` (missing or another SHA-256).
std::vector<UpdFile> Changed(const std::wstring& dir, const UpdInfo& u);
// Downloads and checks every changed file into dir\gh-update.tmp\, then swaps them in (the old ones become
// *.gh-old, and go back if a swap fails). *selfReplaced: `self` (this program) was one of them - it keeps running
// as *.gh-old until it is restarted. *denied: Windows refused a write in the folder (needs administrator).
bool Install(const std::wstring& dir, const UpdInfo& u, const std::wstring& self, bool* selfReplaced, bool* denied,
             std::wstring* err, SayFn say, void* ctx);
// *.gh-old leftovers of an earlier update (this program's own old copy can only go once it has stopped)
void CleanOld(const std::wstring& dir);

}   // namespace gh
