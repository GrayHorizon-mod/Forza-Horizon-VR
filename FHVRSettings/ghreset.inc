// "Reset to defaults" (Options page, 2026-10-30): puts the ticked parts back to how a new install has them.
// Shared by GrayHorizon Settings (FHVRSettings) and FH3's copy (FH3VR\settings), included after GameRunning() and Status().
//
// The parts, each its own files and ini sections:
//   0 settings and hotkeys - the ini itself (the shipped one, kept in this program as resource 200 + the game's number)
//   1 seat positions       - [seats], <prefix>_seat.ini
//   2 HUD layouts          - [car_panels], <prefix>_panels.ini, <prefix>_car_hud.ini
//   3 learned picture size - what learning mode and the headset probe wrote: [tune], [resolutions*], [headsets],
//                            [full_sizes], [suggest*], [probe], [headset_*] and a few [settings] keys
// A part that is not ticked keeps its old values, also when the ini itself is replaced. Everything touched is copied
// into "GrayHorizon backup <date> <time>" next to the files first. Only with the game closed: the mod reads these files
// when it starts and writes some of them while it runs. Test: --ini <file> --reset-test 1110 (the parts, 0 / 1 each).

const wchar_t* const kLearnSections[] = {L"tune", L"resolutions", L"resolutions_canted", L"resolutions_half",
                                         L"resolutions_canted_half", L"headsets", L"full_sizes", L"suggest",
                                         L"suggest_half", L"probe"};
const wchar_t* const kLearnKeys[] = {L"auto_detected", L"headset", L"gpu_card", L"gpu_factor", L"resolution", L"half_rate_auto"};

std::vector<std::wstring> IniSectionNames(const std::wstring& file)
{
    std::vector<wchar_t> buf(65536);
    DWORD n = GetPrivateProfileSectionNamesW(buf.data(), DWORD(buf.size()), file.c_str());
    std::vector<std::wstring> out;
    for (const wchar_t* p = buf.data(); n && *p; p += wcslen(p) + 1) out.push_back(p);
    return out;
}

bool HasSection(const std::vector<std::wstring>& names, const wchar_t* sec)
{
    for (auto& s : names)
        if (!lstrcmpiW(s.c_str(), sec)) return true;
    return false;
}

// the section as src has it (gone from dst when src has none; an empty header stays empty)
void CopySection(const wchar_t* sec, const std::wstring& src, const std::vector<std::wstring>& srcNames, const std::wstring& dst)
{
    if (!HasSection(srcNames, sec)) {
        WritePrivateProfileStringW(sec, nullptr, nullptr, dst.c_str());
        return;
    }
    std::vector<wchar_t> buf(65536);
    DWORD n = GetPrivateProfileSectionW(sec, buf.data(), DWORD(buf.size()), src.c_str());
    if (!n) buf[0] = buf[1] = 0;
    WritePrivateProfileSectionW(sec, buf.data(), dst.c_str());
}

void CopyKey(const wchar_t* sec, const wchar_t* key, const std::wstring& src, const std::wstring& dst)
{
    wchar_t v[1024];
    GetPrivateProfileStringW(sec, key, L"\x01", v, 1024, src.c_str());
    WritePrivateProfileStringW(sec, key, v[0] == 1 ? nullptr : v, dst.c_str());
}

// the shipped ini for this game, as this program carries it
bool DefaultIni(std::string* out)
{
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(200 + (g_mod->ini[2] - L'0')), MAKEINTRESOURCEW(10));   // RT_RCDATA
    HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
    const char* p = h ? static_cast<const char*>(LockResource(h)) : nullptr;
    if (!p) return false;
    out->assign(p, SizeofResource(nullptr, r));
    return !out->empty();
}

// The reset itself. bak: the backup folder to create (full path, ending in \). false + *err: what stopped it (nothing
// was changed unless *err says so).
bool ResetFiles(const bool part[4], const std::wstring& bak, std::wstring* err)
{
    std::string def;   // (without it, a ticked part other than the settings is just emptied)
    if (!DefaultIni(&def) && part[0]) {
        *err = Tr(L"This copy of GrayHorizon Settings does not carry the default settings for this game.");
        return false;
    }
    wchar_t prefix[8];
    wcsncpy_s(prefix, g_mod->ini, 5);   // "gh4vr"
    std::wstring pre = prefix;
    const std::wstring files[4] = {g_mod->ini, pre + L"_seat.ini", pre + L"_panels.ini", pre + L"_car_hud.ini"};
    if (!CreateDirectoryW(bak.c_str(), nullptr)) {
        *err = Tf(L"Could not create the backup folder %s - nothing was changed.", bak.c_str());
        return false;
    }
    for (auto& f : files)
        if (GetFileAttributesW((g_data + f).c_str()) != INVALID_FILE_ATTRIBUTES &&
            !CopyFileW((g_data + f).c_str(), (bak + f).c_str(), FALSE)) {
            *err = Tf(L"Could not back up %s - nothing was changed.", f.c_str());
            return false;
        }

    // old: the backup copy; dflt: the shipped ini written out next to it. The ini becomes the base (shipped or old),
    // then each other part is taken from the shipped one (ticked) or the old one (not ticked).
    std::wstring old = bak + g_mod->ini, dflt = bak + L"default " + g_mod->ini;
    bool haveOld = GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (!def.empty()) {
        FILE* f = nullptr;
        if (!_wfopen_s(&f, dflt.c_str(), L"wb") && f) fwrite(def.data(), 1, def.size(), f), fclose(f);
    }
    bool haveDef = GetFileAttributesW(dflt.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (part[0] && !CopyFileW(dflt.c_str(), g_ini.c_str(), FALSE)) {
        *err = Tf(L"Could not write %s - the backup is in %s", g_ini.c_str(), bak.c_str());
        return false;
    }
    auto oldNames = haveOld ? IniSectionNames(old) : std::vector<std::wstring>();
    auto defNames = haveDef ? IniSectionNames(dflt) : std::vector<std::wstring>();
    auto take = [&](int p, const wchar_t* sec) {   // the section from where part p says
        if (!part[0] && !part[p]) return;          // the old ini is the base: nothing to bring back
        CopySection(sec, part[p] ? dflt : old, part[p] ? defNames : oldNames, g_ini);
    };
    take(1, L"seats");
    take(2, L"car_panels");
    for (const wchar_t* s : kLearnSections) take(3, s);
    {   // [headset_*]: every one either file has
        std::vector<std::wstring> hs;
        for (auto* names : {&oldNames, &defNames})
            for (auto& s : *names)
                if (!_wcsnicmp(s.c_str(), L"headset_", 8) && !HasSection(hs, s.c_str())) hs.push_back(s);
        for (auto& s : hs) take(3, s.c_str());
    }
    if (part[0] != part[3])
        for (const wchar_t* k : kLearnKeys) CopyKey(L"settings", k, part[3] ? dflt : old, g_ini);
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, g_ini.c_str());
    if (part[1]) DeleteFileW((g_data + files[1]).c_str());
    if (part[2]) DeleteFileW((g_data + files[2]).c_str()), DeleteFileW((g_data + files[3]).c_str());
    return true;
}

std::wstring BackupFolderName()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L"GrayHorizon backup %04u-%02u-%02u %02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return stamp;
}

// the Reset to defaults button
void ResetDefaults()
{
    bool part[4];
    for (int i = 0; i < 4; i++) part[i] = IsDlgButtonChecked(g_wnd, ID_RST_SET + i) == BST_CHECKED;
    if (!part[0] && !part[1] && !part[2] && !part[3]) {
        MessageBoxW(g_wnd, Tr(L"Tick what to reset first."), Tr(L"Reset to defaults"), MB_ICONINFORMATION);
        return;
    }
    if (GameRunning()) {
        MessageBoxW(g_wnd, Tf(L"Close %s first: the mod reads these files when the game starts and writes some of them while it runs.",
                              g_mod->game).c_str(), Tr(L"Reset to defaults"), MB_ICONINFORMATION);
        return;
    }
    static const wchar_t* const kWhat[4] = {N_(L"the settings and hotkeys"), N_(L"the seat positions"), N_(L"the HUD layouts"),
                                            N_(L"the learned picture size (learning mode starts over)")};
    std::wstring list, stamp = BackupFolderName();
    for (int i = 0; i < 4; i++)
        if (part[i]) list += L"\n  - " + std::wstring(Tr(kWhat[i]));
    if (MessageBoxW(g_wnd, (Tr(L"Put these back to how a new install has them?") + list + L"\n\n" +
                            Tf(L"Your current files are copied into \"%s\" in %s first.", stamp.c_str(), g_data.c_str())).c_str(),
                    Tr(L"Reset to defaults"), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    std::wstring bak = g_data + stamp + L"\\", err;
    if (!ResetFiles(part, bak, &err)) {
        MessageBoxW(g_wnd, err.c_str(), Tr(L"Reset to defaults"), MB_ICONWARNING);
        return;
    }
    MessageBoxW(g_wnd, Tf(L"Done. The old files are in\n%s\n\nGrayHorizon Settings opens again with the new values.", bak.c_str()).c_str(),
                Tr(L"Reset to defaults"), MB_ICONINFORMATION);
    // open again without asking to save: what the form holds is the old state
    if (g_instanceMutex) CloseHandle(g_instanceMutex), g_instanceMutex = nullptr;
    ShellExecuteW(nullptr, L"open", g_self.c_str(), nullptr, g_dir.c_str(), SW_SHOWNORMAL);
    DestroyWindow(g_wnd);
}

// --reset-test 1110: the reset without questions (the parts as 0 / 1), for testing. Exit code 0 = done.
int ResetTest(const wchar_t* bits)
{
    bool part[4] = {};
    for (int i = 0; i < 4 && bits[i]; i++) part[i] = bits[i] == L'1';
    std::wstring err;
    return ResetFiles(part, g_data + BackupFolderName() + L"\\", &err) ? 0 : 2;
}

// ---- Restore a backup (2026-12-13, GrayHorizon): one of the "GrayHorizon backup ..." folders back in place. The backups come from
// Reset to defaults (with "default <ini>" beside the old files) and from the headset's update page ("... before update":
// the ini taken before setup ran again). The files the backup holds go back; the others stay as they are. What is there now
// is copied into a new backup first, so a restore can be undone the same way.
struct BackupDir { std::wstring name, label; };
std::vector<BackupDir> BackupList()
{
    std::vector<BackupDir> out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_data + L"GrayHorizon backup *").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        std::wstring n = fd.cFileName, dir = g_data + n + L"\\";
        bool any = false;
        wchar_t prefix[8];
        wcsncpy_s(prefix, g_mod->ini, 5);
        for (const std::wstring& f : {std::wstring(g_mod->ini), std::wstring(prefix) + L"_seat.ini", std::wstring(prefix) + L"_panels.ini",
                                      std::wstring(prefix) + L"_car_hud.ini"})
            if (GetFileAttributesW((dir + f).c_str()) != INVALID_FILE_ATTRIBUTES) any = true;
        if (!any) continue;
        unsigned Y, M, D, hms;   // "GrayHorizon backup 2026-12-13 140501[ before update]"
        std::wstring label = n.substr(19);
        if (swscanf_s(n.c_str() + 19, L"%u-%u-%u %u", &Y, &M, &D, &hms) == 4) {
            wchar_t t[64];
            swprintf_s(t, L"%04u-%02u-%02u  %02u:%02u", Y, M, D, hms / 10000, hms / 100 % 100);
            label = t;
            if (n.find(L"before update") != std::wstring::npos) label += std::wstring(L"  -  ") + Tr(L"before the update's setup");
            else if (n.find(L"before restore") != std::wstring::npos) label += std::wstring(L"  -  ") + Tr(L"before a restore");
            else if (GetFileAttributesW((dir + L"default " + g_mod->ini).c_str()) != INVALID_FILE_ATTRIBUTES)
                label += std::wstring(L"  -  ") + Tr(L"before a reset to defaults");
        }
        out.push_back({n, label});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const BackupDir& a, const BackupDir& b) { return a.name.substr(19) > b.name.substr(19); });   // newest first
    return out;
}

void RestoreBackup()
{
    const wchar_t* title = Tr(L"Restore a backup");
    auto list = BackupList();
    if (list.empty()) {
        MessageBoxW(g_wnd, Tr(L"There are no backups yet. Reset to defaults makes one, and so does running setup again after an update."),
                    title, MB_ICONINFORMATION);
        return;
    }
    // the backups as a menu under the button, newest first
    HMENU m = CreatePopupMenu();
    for (size_t i = 0; i < list.size() && i < 30; i++) AppendMenuW(m, MF_STRING, UINT_PTR(i + 1), list[i].label.c_str());
    RECT br{};
    GetWindowRect(GetDlgItem(g_wnd, ID_RESTORE), &br);
    int pick = int(TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_NONOTIFY, br.left, br.bottom, 0, g_wnd, nullptr));
    DestroyMenu(m);
    if (pick <= 0) return;
    const BackupDir& b = list[size_t(pick - 1)];
    if (GameRunning()) {
        MessageBoxW(g_wnd, Tf(L"Close %s first: the mod reads these files when the game starts and writes some of them while it runs.",
                              g_mod->game).c_str(), title, MB_ICONINFORMATION);
        return;
    }
    wchar_t prefix[8];
    wcsncpy_s(prefix, g_mod->ini, 5);
    std::wstring pre = prefix, src = g_data + b.name + L"\\";
    const std::wstring files[4] = {g_mod->ini, pre + L"_seat.ini", pre + L"_panels.ini", pre + L"_car_hud.ini"};
    std::wstring now = BackupFolderName() + L" before restore";
    if (MessageBoxW(g_wnd, (Tf(L"Put back the settings saved %s?", b.label.c_str()) + L"\n\n" +
                            Tf(L"Your current files are copied into \"%s\" in %s first.", now.c_str(), g_data.c_str())).c_str(),
                    title, MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return;
    std::wstring bak = g_data + now + L"\\";
    if (!CreateDirectoryW(bak.c_str(), nullptr)) {
        MessageBoxW(g_wnd, Tf(L"Could not create the backup folder %s - nothing was changed.", bak.c_str()).c_str(), title, MB_ICONWARNING);
        return;
    }
    for (auto& f : files)
        if (GetFileAttributesW((src + f).c_str()) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW((g_data + f).c_str()) != INVALID_FILE_ATTRIBUTES &&
            !CopyFileW((g_data + f).c_str(), (bak + f).c_str(), FALSE)) {
            MessageBoxW(g_wnd, Tf(L"Could not back up %s - nothing was changed.", f.c_str()).c_str(), title, MB_ICONWARNING);
            return;
        }
    for (auto& f : files)
        if (GetFileAttributesW((src + f).c_str()) != INVALID_FILE_ATTRIBUTES && !CopyFileW((src + f).c_str(), (g_data + f).c_str(), FALSE)) {
            MessageBoxW(g_wnd, Tf(L"Could not write %s - the files from before are in %s", f.c_str(), bak.c_str()).c_str(), title, MB_ICONWARNING);
            return;
        }
    MessageBoxW(g_wnd, Tf(L"Done. The files from before the restore are in\n%s\n\nGrayHorizon Settings opens again with the restored values.",
                          bak.c_str()).c_str(), title, MB_ICONINFORMATION);
    if (g_instanceMutex) CloseHandle(g_instanceMutex), g_instanceMutex = nullptr;
    ShellExecuteW(nullptr, L"open", g_self.c_str(), nullptr, g_dir.c_str(), SW_SHOWNORMAL);
    DestroyWindow(g_wnd);
}
