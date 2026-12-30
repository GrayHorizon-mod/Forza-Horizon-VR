// ghbind.inc - hotkey bindings as pills (2026-12-10, GrayHorizon's mockups). Each action has its own box: its name, and a pill
// per binding - a key chord (Ctrl+Shift+F6) or a controller button (FANATEC Wheel:B8) - as many as it has, flowing onto
// more lines, then an "Add" pill. Click a pill and press the key or the button to set it (Esc too); its X takes it away;
// a pill waiting for a key has an X to cancel. The boxes are one control per page (gh_bindlist) that scrolls when they
// are taller than the page. Arrow keys and hat directions show as arrows. Shared: FHVRSettings and FH3VR\settings
// include this file from here, after ghlook.inc.
//
// The pills keep no state of their own: each action keeps its hidden box (ID_HOT0 + n) as before, so the ini text,
// Collect, the hotkey check and the mods are unchanged - "F12, FANATEC Wheel:B8".
//
// Needs, from the including .cpp: kHot / kHotN, ID_HOT0, ID_BIND0, Text, Status, Tf, Tr, AutoSaveSoon, Mk, Place,
// g_wnd, g_inst, g_font, g_dpi, S; and from ghlook.inc the colours, kCard, GhIconFont, GhBackBrush. The .cpp's LearnPoll
// asks GhBindCapturingHot which action a controller button goes to, and its LearnAdd hands it to GhBindDeliver.

std::vector<HWND> g_bindLists;   // this build's lists (Menu, Hotkeys)
HWND g_bindCap;                  // the list with a pill waiting for a key or a button (nullptr: none)
int g_bindCapHot, g_bindCapSlot; // ... its action, and the pill (the count: a new one)
HWND g_bindTip;                  // the tooltip with a pill's whole name

struct BindPillBox { int hot, slot; RECT r; bool add; };     // content pixels
struct BindRowBox { int hot; RECT r; };
struct BindUi {
    std::vector<BindRowDef> rows;
    int labelW = 0;                         // pixels
    std::vector<BindRowBox> boxes;
    std::vector<BindPillBox> pills;
    int contentH = 0, scroll = 0;
    int hotPill = -1;                       // index into pills under the mouse
    bool hotX = false, tracking = false;
    bool padOnly = false;                   // controller buttons only (the Wheel pad page: keys would never reach the pad)
};
BindUi* BindUiOf(HWND w) { return reinterpret_cast<BindUi*>(GetWindowLongPtrW(w, GWLP_USERDATA)); }

std::vector<std::wstring> BindList(int hot)
{
    std::vector<std::wstring> v;
    std::wstring t = Text(ID_HOT0 + hot);
    size_t pos = 0;
    for (;;) {
        size_t comma = t.find(L',', pos);
        std::wstring one = Trim(t.substr(pos, comma == std::wstring::npos ? std::wstring::npos : comma - pos));
        if (!one.empty() && lstrcmpiW(one.c_str(), L"none")) v.push_back(one);
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
    return v;
}
std::wstring BindNorm(const std::wstring& s)
{
    std::wstring n;
    for (wchar_t c : s)
        if (!iswspace(c)) n += towlower(c);
    return n;
}
// another action with the same binding (-1: none)
int BindClash(int hot, const std::wstring& b)
{
    std::wstring nb = BindNorm(b);
    for (int j = 0; j < kHotN; j++) {
        if (j == hot || !GetDlgItem(g_wnd, ID_HOT0 + j)) continue;
        // a menu move and a pad button may share one (FH6 wheel pad): the menu has it while open, the pad otherwise
        // (the wheel pad's moves, mode_*, act only while the drone / photo mode / Forzavista is up: they clash only with each other)
        bool padA = !wcsncmp(kHot[hot].key, L"pad_", 4), padB = !wcsncmp(kHot[j].key, L"pad_", 4);
        bool modeA = !wcsncmp(kHot[hot].key, L"mode_", 5), modeB = !wcsncmp(kHot[j].key, L"mode_", 5);
        if ((padA && !wcsncmp(kHot[j].key, L"menu_", 5)) || (padB && !wcsncmp(kHot[hot].key, L"menu_", 5))) continue;
        if (modeA != modeB) continue;   // (a mode_* and a pad_* on one button is meant: the mode has it while up - acdcffb)
        for (auto& o : BindList(j))
            if (BindNorm(o) == nb) return j;
    }
    return -1;
}
void BindRelayout(HWND w);
void GhBindsRefresh()
{
    for (HWND c : g_bindLists)
        if (IsWindow(c)) BindRelayout(c), InvalidateRect(c, nullptr, FALSE);
}
void BindSet(int hot, const std::vector<std::wstring>& v)
{
    std::wstring t;
    for (auto& b : v) t += (t.empty() ? L"" : L", ") + b;
    SetDlgItemTextW(g_wnd, ID_HOT0 + hot, t.c_str());   // (its EN_CHANGE refreshes the pills)
    GhBindsRefresh();
    AutoSaveSoon(150);   // (saved at once: a pill is not typing)
}
// what a pill shows: a controller's name shortened ("Controller (XBOX 360 For Windows):B5" -> "XBOX 360:B5")
std::wstring BindShort(const std::wstring& b)
{
    size_t colon = b.rfind(L':');
    if (colon == std::wstring::npos) return b;
    std::wstring dev = Trim(b.substr(0, colon)), what = Trim(b.substr(colon + 1));
    size_t p = dev.find(L'('), q = dev.rfind(L')');
    if (p != std::wstring::npos && q != std::wstring::npos && q > p + 1) dev = Trim(dev.substr(p + 1, q - p - 1));
    size_t fw = dev.size() > 12 ? dev.rfind(L" For Windows") : std::wstring::npos;
    if (fw != std::wstring::npos && fw + 12 == dev.size()) dev = Trim(dev.substr(0, fw));
    size_t sp = dev.find(L' ');   // still long: its first word ("FANATEC Wheel:HatUp" -> "FANATEC:HatUp"; the tooltip has all)
    if (dev.size() + what.size() > 15 && sp != std::wstring::npos && sp >= 3) dev = dev.substr(0, sp);
    if (dev.size() > 14) dev = dev.substr(0, 13) + L"\x2026";
    return dev + L":" + what;
}
bool BindIsPad(const std::wstring& b) { return b.find(L':') != std::wstring::npos; }

// a key's name as the hotkey grammar has it (ComboOk; the mods' ParseCombo); empty: not one it knows
std::wstring BindVkName(UINT vk)
{
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::wstring(1, wchar_t(vk));
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return L"Num" + std::to_wstring(vk - VK_NUMPAD0);
    switch (vk) {
    case VK_ESCAPE: return L"Esc";
    case VK_SPACE: return L"Space";
    case VK_TAB: return L"Tab";
    case VK_RETURN: return L"Enter";
    case VK_BACK: return L"Backspace";
    case VK_INSERT: return L"Insert";
    case VK_DELETE: return L"Delete";
    case VK_HOME: return L"Home";
    case VK_END: return L"End";
    case VK_PRIOR: return L"PgUp";
    case VK_NEXT: return L"PgDn";
    case VK_UP: return L"Up";
    case VK_DOWN: return L"Down";
    case VK_LEFT: return L"Left";
    case VK_RIGHT: return L"Right";
    case VK_PAUSE: return L"Pause";
    case VK_SCROLL: return L"ScrollLock";
    case VK_OEM_MINUS: return L"Minus";
    case VK_OEM_PLUS: return L"Equals";
    case VK_ADD: return L"NumPlus";
    case VK_SUBTRACT: return L"NumMinus";
    case VK_MULTIPLY: return L"NumMul";
    case VK_DIVIDE: return L"NumDiv";
    case VK_DECIMAL: return L"NumDot";
    }
    return L"";
}


// ---- a pill's text as runs: words, and arrows (an icon) for Up / Down / Left / Right and a hat's direction
struct BindRun { std::wstring t; bool icon; };
wchar_t BindArrow(const std::wstring& k)
{
    if (!lstrcmpiW(k.c_str(), L"Up")) return 0xE74A;
    if (!lstrcmpiW(k.c_str(), L"Down")) return 0xE74B;
    if (!lstrcmpiW(k.c_str(), L"Left")) return 0xE72B;
    if (!lstrcmpiW(k.c_str(), L"Right")) return 0xE72A;
    return 0;
}
std::vector<BindRun> BindRuns(const std::wstring& b)
{
    std::vector<BindRun> r;
    std::wstring s = BindShort(b);
    if (BindIsPad(b)) {
        size_t colon = s.rfind(L':');
        std::wstring what = s.substr(colon + 1);
        if (what.size() > 3 && !_wcsnicmp(what.c_str(), L"Hat", 3) && BindArrow(what.substr(3))) {
            r.push_back({s.substr(0, colon + 1) + L"Hat", false});
            r.push_back({std::wstring(1, BindArrow(what.substr(3))), true});
            return r;
        }
        r.push_back({s, false});
        return r;
    }
    size_t plus = s.rfind(L'+');
    std::wstring last = Trim(plus == std::wstring::npos ? s : s.substr(plus + 1));
    if (wchar_t a = BindArrow(last)) {
        if (plus != std::wstring::npos) r.push_back({s.substr(0, plus + 1), false});
        r.push_back({std::wstring(1, a), true});
        return r;
    }
    r.push_back({s, false});
    return r;
}
int BindRunsW(HDC dc, const std::vector<BindRun>& runs)
{
    int w = 0;
    for (auto& r : runs) {
        SelectObject(dc, r.icon ? GhIconFont() : g_font);
        SIZE sz{};
        GetTextExtentPoint32W(dc, r.t.c_str(), int(r.t.size()), &sz);
        w += sz.cx + (r.icon ? S(6) : 0);
    }
    return w;
}
void BindRunsDraw(HDC dc, const std::vector<BindRun>& runs, int x, int right, int top, int bottom)
{
    for (auto& r : runs) {
        if (x >= right) break;
        SelectObject(dc, r.icon ? GhIconFont() : g_font);
        SIZE sz{};
        GetTextExtentPoint32W(dc, r.t.c_str(), int(r.t.size()), &sz);
        RECT tr{x + (r.icon ? S(3) : 0), top, right, bottom};
        DrawTextW(dc, r.t.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        x += sz.cx + (r.icon ? S(6) : 0);
    }
}

// ---- the icon in a key cap beside an action's name (GrayHorizon, 2026-12-10: "an up arrow in a box" - what the row is for)
wchar_t BindRowGlyph(const wchar_t* key)
{
    static const struct { const wchar_t* key; wchar_t g; } kMap[] = {
        {L"vr_toggle", 0xE7E8},   {L"recenter", 0xE81D},      {L"flat_view", 0xE7F4},   {L"console", 0xE8A7},
        {L"seat_forward", 0xE72A}, {L"seat_back", 0xE72B},    {L"seat_up", 0xE74A},     {L"seat_down", 0xE74B},
        {L"per_eye", 0xE7B3},     {L"foveated", 0xE71E},      {L"anti_aliasing", 0xE790}, {L"taa_sharper", 0xE706},
        {L"taa_softer", 0xE793},  {L"panels", 0xEC4A},        {L"hide_hud", 0xED1A},    {L"calibration", 0xE7AD},
        {L"hud_save_default", 0xE74E}, {L"fps", 0xE916},      {L"performance", 0xE9D2}, {L"frame_capture", 0xE9D9},
        {L"screenshot", 0xE722},  {L"menu", 0xE700},          {L"menu_up", 0xE74A},     {L"menu_down", 0xE74B},
        {L"menu_left", 0xE72B},   {L"menu_right", 0xE72A},    {L"menu_enter", 0xE751},  {L"menu_back", 0xE7A7},
    };
    for (auto& m : kMap)
        if (!lstrcmpW(m.key, key)) return m.g;
    if (!wcsncmp(key, L"pad_", 4)) return 0xE7FC;   // (the wheel's pad buttons, FH6)
    static const struct { const wchar_t* key; wchar_t g; } kMode[] = {   // (its moves)
        {L"mode_up", 0xE74A}, {L"mode_down", 0xE74B}, {L"mode_left", 0xE72B}, {L"mode_right", 0xE72A}, {L"mode_rise", 0xE70E}, {L"mode_lower", 0xE70D},
        {L"mode_hide_ui", 0xED1A}, {L"mode_lb", 0xE72C}, {L"mode_rb", 0xE945}};
    for (auto& m : kMode)
        if (!lstrcmpW(m.key, key)) return m.g;
    return 0;
}
const int kCapW = 28;   // the key cap (points), and the name starts after it

// the wheel pad's Xbox buttons as the pad shows them (GrayHorizon, 2026-12-10): A green, B red, X blue, Y yellow as round badges;
// the bumpers, triggers and stick clicks as their letters on a key cap; View and Menu as their marks, the d-pad as arrows. False: not one of them.
bool BindDrawPadCap(HDC dc, int x, int top, const wchar_t* key)
{
    if (wcsncmp(key, L"pad_", 4)) return false;
    const wchar_t* k = key + 4;
    int d = S(kCapW), y = top + (S(30) - d) / 2;   // (30: kPillH, below)
    RECT kc{x, y, x + d, y + d};
    struct Face { const wchar_t* key; const wchar_t* t; COLORREF fill; COLORREF fg; };
    static const Face kFaces[] = {{L"a", L"A", RGB(84, 168, 52), RGB(255, 255, 255)},   {L"b", L"B", RGB(214, 58, 52), RGB(255, 255, 255)},
                                  {L"x", L"X", RGB(36, 118, 214), RGB(255, 255, 255)},  {L"y", L"Y", RGB(232, 178, 30), RGB(30, 30, 30)}};
    for (auto& f : kFaces)
        if (!lstrcmpW(k, f.key)) {   // a round badge
            HBRUSH b = CreateSolidBrush(f.fill);
            HPEN p = CreatePen(PS_SOLID, 1, f.fill);
            HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
            Ellipse(dc, kc.left + S(1), kc.top + S(1), kc.right - S(1), kc.bottom - S(1));
            DeleteObject(SelectObject(dc, ob));
            DeleteObject(SelectObject(dc, op));
            SelectObject(dc, g_bold);
            SetTextColor(dc, f.fg);
            DrawTextW(dc, f.t, -1, &kc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, g_font);
            SetTextColor(dc, kFg);
            return true;
        }
    // the rest on a key cap like the other rows
    HBRUSH kb = CreateSolidBrush(RGB(22, 28, 36));
    HPEN kp = CreatePen(PS_SOLID, 1, RGB(70, 84, 102));
    HGDIOBJ ob = SelectObject(dc, kb), op = SelectObject(dc, kp);
    RoundRect(dc, kc.left, kc.top, kc.right, kc.bottom, S(7), S(7));
    DeleteObject(SelectObject(dc, ob));
    DeleteObject(SelectObject(dc, op));
    SetTextColor(dc, RGB(96, 170, 235));
    struct Lbl { const wchar_t* key; const wchar_t* t; };
    static const Lbl kLbls[] = {{L"lb", L"LB"}, {L"rb", L"RB"}, {L"lt", L"LT"}, {L"rt", L"RT"}, {L"ls", L"LS"}, {L"rs", L"RS"}};
    bool done = false;
    for (auto& l : kLbls)
        if (!lstrcmpW(k, l.key)) {
            SelectObject(dc, g_bold);
            DrawTextW(dc, l.t, -1, &kc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            done = true;
        }
    if (!done && !lstrcmpW(k, L"back")) {   // View: two overlapping windows
        HPEN vp = CreatePen(PS_SOLID, 1, RGB(96, 170, 235));
        HGDIOBJ o1 = SelectObject(dc, vp), o2 = SelectObject(dc, GetStockObject(NULL_BRUSH));
        int u = d / 7;
        Rectangle(dc, kc.left + 2 * u, kc.top + 2 * u, kc.left + 5 * u, kc.top + 4 * u + u / 2);
        Rectangle(dc, kc.left + 3 * u - u / 2 + u, kc.top + 3 * u, kc.left + 5 * u + u, kc.top + 5 * u + u / 2);
        SelectObject(dc, o1);
        SelectObject(dc, o2);
        DeleteObject(vp);
        done = true;
    }
    if (!done) {   // Menu: three lines; the d-pad (2026-12-21): an arrow; anything else: the controller
        wchar_t g = !lstrcmpW(k, L"start") ? 0xE700 : !lstrcmpW(k, L"up") ? 0xE70E : !lstrcmpW(k, L"down") ? 0xE70D
                  : !lstrcmpW(k, L"left") ? 0xE76B : !lstrcmpW(k, L"right") ? 0xE76C : 0xE7FC;
        SelectObject(dc, GhIconFont());
        DrawTextW(dc, &g, 1, &kc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    SelectObject(dc, g_font);
    SetTextColor(dc, kFg);
    return true;
}

// ---- layout: a box per action; in it, the pills flow from labelW on, wrapping onto new lines
const int kPillH = 30, kPillGap = 6, kBoxPad = 7, kBoxGap = 6;
bool BindCapIs(HWND w, int hot, int slot) { return g_bindCap == w && g_bindCapHot == hot && g_bindCapSlot == slot; }
void BindLayoutAt(HWND w, BindUi* u, int width)
{
    u->boxes.clear();
    u->pills.clear();
    HDC dc = GetDC(w);
    HGDIOBJ of = SelectObject(dc, g_font);
    int y = 0, ph = S(kPillH), gap = S(kPillGap), pad = S(kBoxPad);
    int left = u->labelW, right = width - pad;
    for (auto& row : u->rows) {
        std::vector<std::wstring> v = BindList(row.hot);
        int x = left, ly = y + pad, n = int(v.size());
        bool capNew = BindCapIs(w, row.hot, n);
        for (int k = 0; k <= n; k++) {
            bool add = k == n;
            int pw;
            if (BindCapIs(w, row.hot, k)) {
                SIZE sz{};
                std::wstring t = Tr(L"Press a key or button");
                GetTextExtentPoint32W(dc, t.c_str(), int(t.size()), &sz);
                pw = S(12) + sz.cx + S(30);
            } else if (add) {
                SIZE sz{};
                std::wstring t = Tr(L"Add");
                GetTextExtentPoint32W(dc, t.c_str(), int(t.size()), &sz);
                pw = S(9) + S(22) + sz.cx + S(14);
            } else {
                pw = S(9) + S(22) + BindRunsW(dc, BindRuns(v[k])) + S(30);
            }
            SelectObject(dc, g_font);
            if (pw < S(add ? 70 : 110)) pw = S(add ? 70 : 110);   // (long pills: there is room now, GrayHorizon 2026-12-10)
            if (pw > right - left) pw = right - left;
            if (x > left && x + pw > right) x = left, ly += ph + gap;   // a new line
            u->pills.push_back({row.hot, k, RECT{x, ly, x + pw, ly + ph}, add && !capNew});
            x += pw + gap;
        }
        int h = ly + ph + pad - y;
        u->boxes.push_back({row.hot, RECT{0, y, width, y + h}});
        y += h + S(kBoxGap);
    }
    u->contentH = y > 0 ? y - S(kBoxGap) : 0;
    SelectObject(dc, of);
    ReleaseDC(w, dc);
}
void BindRelayout(HWND w)
{
    BindUi* u = BindUiOf(w);
    if (!u) return;
    RECT rc;
    GetClientRect(w, &rc);
    LONG_PTR st = GetWindowLongPtrW(w, GWL_STYLE);
    int sbw = GetSystemMetrics(SM_CXVSCROLL);
    int full = rc.right + ((st & WS_VSCROLL) ? sbw : 0);   // the width without a scroll bar
    BindLayoutAt(w, u, full);
    bool need = u->contentH > rc.bottom;
    if (need) BindLayoutAt(w, u, full - sbw - S(4));
    if (need != bool(st & WS_VSCROLL)) ShowScrollBar(w, SB_VERT, need);
    GetClientRect(w, &rc);
    int maxS = u->contentH - rc.bottom;
    if (maxS < 0) maxS = 0;
    if (u->scroll > maxS) u->scroll = maxS;
    if (u->scroll < 0) u->scroll = 0;
    SCROLLINFO si{sizeof(si), SIF_ALL | SIF_DISABLENOSCROLL, 0, u->contentH - 1, UINT(rc.bottom), u->scroll, 0};
    if (need) SetScrollInfo(w, SB_VERT, &si, TRUE);
}
// the pill under a point of the client (-1: none), and whether it is on the pill's X
int BindHit(HWND w, POINT p, bool* onX)
{
    BindUi* u = BindUiOf(w);
    if (!u) return -1;
    p.y += u->scroll;
    for (size_t i = 0; i < u->pills.size(); i++)
        if (PtInRect(&u->pills[i].r, p)) {
            if (onX) *onX = p.x >= u->pills[i].r.right - S(28);
            return int(i);
        }
    return -1;
}

#pragma comment(lib, "msimg32.lib")   // (AlphaBlend: a disabled list drawn dimmed)
void BindPaintRaw(HWND w, HDC dc);
void BindPaint(HWND w, HDC dc)
{
    BindPaintRaw(w, dc);
    if (IsWindowEnabled(w)) return;
    RECT rc;   // (switched off - the Drone tab: its rows greyed out under a veil of the card's colour)
    GetClientRect(w, &rc);
    HDC v = CreateCompatibleDC(dc);
    HBITMAP vb = CreateCompatibleBitmap(dc, 1, 1);
    HGDIOBJ ov = SelectObject(v, vb);
    SetPixel(v, 0, 0, kCard);
    BLENDFUNCTION bf{AC_SRC_OVER, 0, 170, 0};
    AlphaBlend(dc, 0, 0, rc.right, rc.bottom, v, 0, 0, 1, 1, bf);
    SelectObject(v, ov);
    DeleteObject(vb);
    DeleteDC(v);
}
void BindPaintRaw(HWND w, HDC dc)
{
    BindUi* u = BindUiOf(w);
    RECT rc;
    GetClientRect(w, &rc);
    FillRect(dc, &rc, GhBackBrush(w));
    if (!u) return;
    SetBkMode(dc, TRANSPARENT);
    int sy = u->scroll;
    HGDIOBJ of = SelectObject(dc, g_font);
    for (auto& bx : u->boxes) {   // the action's box and its name
        RECT r = bx.r;
        OffsetRect(&r, 0, -sy);
        if (r.bottom < 0 || r.top > rc.bottom) continue;
        HBRUSH br = CreateSolidBrush(RGB(31, 38, 49));
        HPEN pen = CreatePen(PS_SOLID, 1, kLine);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, S(10), S(10));
        DeleteObject(SelectObject(dc, ob));
        DeleteObject(SelectObject(dc, op));
        for (auto& row : u->rows)
            if (row.hot == bx.hot) {
                SelectObject(dc, g_font);
                SetTextColor(dc, kFg);
                int top = r.top + S(kBoxPad), cx = r.left + S(12);
                if (BindDrawPadCap(dc, cx, top, kHot[row.hot].key)) {   // (an Xbox button: its own badge)
                } else if (wchar_t g = BindRowGlyph(kHot[row.hot].key)) {   // the key cap
                    RECT kc{cx, top + (S(kPillH) - S(kCapW)) / 2, cx + S(kCapW), top + (S(kPillH) + S(kCapW)) / 2};
                    HBRUSH kb = CreateSolidBrush(RGB(22, 28, 36));
                    HPEN kp = CreatePen(PS_SOLID, 1, RGB(70, 84, 102));
                    HGDIOBJ ob2 = SelectObject(dc, kb), op2 = SelectObject(dc, kp);
                    RoundRect(dc, kc.left, kc.top, kc.right, kc.bottom, S(7), S(7));
                    DeleteObject(SelectObject(dc, ob2));
                    DeleteObject(SelectObject(dc, op2));
                    SelectObject(dc, GhIconFont());
                    SetTextColor(dc, RGB(96, 170, 235));
                    DrawTextW(dc, &g, 1, &kc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    SelectObject(dc, g_font);
                    SetTextColor(dc, kFg);
                }
                cx += S(kCapW + 10);
                RECT lr{cx, top, r.left + u->labelW - S(8), top + S(kPillH)}, cr = lr;   // (a long name: two lines)
                DrawTextW(dc, row.caption.c_str(), -1, &cr, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
                int th = cr.bottom - cr.top;
                if (th <= lr.bottom - lr.top) {
                    DrawTextW(dc, row.caption.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
                } else {
                    lr.top = top + (S(kPillH) - th) / 2;
                    if (lr.top < r.top + S(2)) lr.top = r.top + S(2);
                    lr.bottom = lr.top + th;
                    DrawTextW(dc, row.caption.c_str(), -1, &lr, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
                }
            }
    }
    for (size_t i = 0; i < u->pills.size(); i++) {
        BindPillBox& pb = u->pills[i];
        RECT r = pb.r;
        OffsetRect(&r, 0, -sy);
        if (r.bottom < 0 || r.top > rc.bottom) continue;
        std::vector<std::wstring> v = BindList(pb.hot);
        bool cap = BindCapIs(w, pb.hot, pb.slot), hot = u->hotPill == int(i), add = pb.add;
        int clash = !cap && !add && pb.slot < int(v.size()) ? BindClash(pb.hot, v[pb.slot]) : -1;
        COLORREF fill = cap ? RGB(0, 103, 192) : add ? (hot ? kBtnFill : RGB(31, 38, 49)) : hot ? kBtnHot : kBtnFill;
        COLORREF edge = cap ? RGB(96, 170, 235) : clash >= 0 ? RGB(215, 150, 50) : hot ? kBtnHotEdge : add ? kLine : kBtnEdge;
        HBRUSH br = CreateSolidBrush(fill);
        HPEN pen = CreatePen(add && !hot ? PS_DOT : PS_SOLID, 1, edge);
        HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
        RoundRect(dc, r.left, r.top, r.right, r.bottom, S(8), S(8));
        DeleteObject(SelectObject(dc, ob));
        DeleteObject(SelectObject(dc, op));
        int x = r.left + S(9), right = r.right - S(8);
        if (!cap) {   // the icon: add / a controller / a keyboard
            wchar_t g = add ? 0xE710 : BindIsPad(v[pb.slot]) ? 0xE7FC : 0xE765;
            SelectObject(dc, GhIconFont());
            SetTextColor(dc, clash >= 0 ? RGB(230, 170, 70) : kDimFg);
            RECT gr{x, r.top, x + S(18), r.bottom};
            DrawTextW(dc, &g, 1, &gr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            x += S(22);
        } else {
            x += S(3);
        }
        if (!add) {   // the X (waiting: it cancels)
            wchar_t xg = 0xE711;
            SelectObject(dc, GhIconFont());
            SetTextColor(dc, cap ? RGB(255, 255, 255) : hot && u->hotX ? kFg : kDimFg);
            RECT xr{r.right - S(26), r.top, r.right - S(6), r.bottom};
            DrawTextW(dc, &xg, 1, &xr, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            right = r.right - S(28);
        }
        SetTextColor(dc, cap ? RGB(255, 255, 255) : add ? kDimFg : kFg);
        if (cap || add) {
            SelectObject(dc, g_font);
            RECT tr{x, r.top, right, r.bottom};
            DrawTextW(dc, cap ? Tr(L"Press a key or button") : Tr(L"Add"), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        } else {
            BindRunsDraw(dc, BindRuns(v[pb.slot]), x, right, r.top, r.bottom);
        }
    }
    SelectObject(dc, of);
}

void BindEndCapture()
{
    HWND w = g_bindCap;
    g_bindCap = nullptr;
    if (w) BindRelayout(w), InvalidateRect(w, nullptr, FALSE);
}
void GhBindCancel() { BindEndCapture(); }
int GhBindCapturingHot() { return g_bindCap ? g_bindCapHot : -1; }
// a binding for the pill waiting for one (a key from its own window, a controller button from LearnPoll); false: none waits
bool GhBindDeliver(const std::wstring& b)
{
    if (!g_bindCap) return false;
    int hot = g_bindCapHot, slot = g_bindCapSlot;
    BindUi* cu = BindUiOf(g_bindCap);
    bool padHat = cu && !wcsncmp(kHot[hot].key, L"pad_", 4) && BindIsPad(b) && b.find(L":Hat") != std::wstring::npos;
    BindEndCapture();
    std::vector<std::wstring> v = BindList(hot);
    for (size_t k = 0; k < v.size(); k++)
        if (BindNorm(v[k]) == BindNorm(b)) {
            Status(Tf(L"%s is already set for this.", b.c_str()).c_str());
            return true;
        }
    if (slot < int(v.size())) v[slot] = b;
    else v.push_back(b);
    BindSet(hot, v);
    int cl = BindClash(hot, b);
    if (padHat)   // (the wheel's d-pad is the right stick in those modes: a hat here moves it and presses this at once)
        Status(Tf(L"Set %s - but the wheel's d-pad already moves the right stick in the drone, photo mode and Forzavista, so it "
                  L"does both. A spare button is better.", b.c_str()).c_str());
    else
        Status(cl >= 0 ? Tf(L"Set %s - it is also set for \"%s\".", b.c_str(), Tr(kHot[cl].label)).c_str() : Tf(L"Set %s.", b.c_str()).c_str());
    return true;
}
void BindStartCapture(HWND w, int hot, int slot)
{
    if (g_bindCap && g_bindCap != w) BindEndCapture();
    g_bindCap = w, g_bindCapHot = hot, g_bindCapSlot = slot;
    SetFocus(w);
    BindRelayout(w);
    InvalidateRect(w, nullptr, FALSE);
    Status(L"Press the key (with Ctrl / Shift / Alt if you like), or the button on your wheel or controller. Click the pill's X to cancel.");
}
void BindRemove(int hot, int slot)
{
    std::vector<std::wstring> v = BindList(hot);
    if (slot < 0 || slot >= int(v.size())) return;
    std::wstring gone = v[slot];
    if (g_bindCap && g_bindCapHot == hot) BindEndCapture();
    v.erase(v.begin() + slot);
    BindSet(hot, v);
    Status(Tf(L"Removed %s.", gone.c_str()).c_str());
}
void BindScrollTo(HWND w, int pos)
{
    BindUi* u = BindUiOf(w);
    if (!u) return;
    RECT rc;
    GetClientRect(w, &rc);
    int maxS = u->contentH - rc.bottom;
    if (pos > maxS) pos = maxS;
    if (pos < 0) pos = 0;
    if (pos == u->scroll) return;
    u->scroll = pos;
    SetScrollPos(w, SB_VERT, pos, TRUE);
    InvalidateRect(w, nullptr, FALSE);
}

LRESULT CALLBACK BindProc(HWND w, UINT m, WPARAM wp, LPARAM lp)
{
    BindUi* u = BindUiOf(w);
    switch (m) {
    case WM_NCDESTROY:
        if (g_bindCap == w) g_bindCap = nullptr;
        delete u;
        SetWindowLongPtrW(w, GWLP_USERDATA, 0);
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT rc;
        GetClientRect(w, &rc);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bmp);
        BindPaint(w, mem);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_VSCROLL: {
        if (!u) break;
        RECT rc;
        GetClientRect(w, &rc);
        int pos = u->scroll, line = S(36);
        switch (LOWORD(wp)) {
        case SB_LINEUP: pos -= line; break;
        case SB_LINEDOWN: pos += line; break;
        case SB_PAGEUP: pos -= rc.bottom - line; break;
        case SB_PAGEDOWN: pos += rc.bottom - line; break;
        case SB_TOP: pos = 0; break;
        case SB_BOTTOM: pos = u->contentH; break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: {
            SCROLLINFO si{sizeof(si), SIF_TRACKPOS};
            GetScrollInfo(w, SB_VERT, &si);
            pos = si.nTrackPos;
            break;
        }
        }
        BindScrollTo(w, pos);
        return 0;
    }
    case WM_MOUSEWHEEL:
        if (u) BindScrollTo(w, u->scroll - GET_WHEEL_DELTA_WPARAM(wp) * S(72) / WHEEL_DELTA);
        return 0;
    case WM_MOUSEMOVE: {
        if (!u) break;
        bool onX = false;
        int k = BindHit(w, POINT{int(short(LOWORD(lp))), int(short(HIWORD(lp)))}, &onX);
        if (!u->tracking) {
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, w, 0};
            TrackMouseEvent(&t);
            u->tracking = true;
        }
        if (k != u->hotPill || onX != u->hotX) {
            if (k != u->hotPill && g_bindTip) SendMessageW(g_bindTip, TTM_POP, 0, 0);   // (the next pill's own name)
            u->hotPill = k, u->hotX = onX;
            InvalidateRect(w, nullptr, FALSE);
        }
        break;
    }
    case WM_MOUSELEAVE:
        if (u) u->hotPill = -1, u->hotX = false, u->tracking = false, InvalidateRect(w, nullptr, FALSE);
        break;
    case WM_LBUTTONDOWN: {
        if (!u) break;
        bool onX = false;
        int k = BindHit(w, POINT{int(short(LOWORD(lp))), int(short(HIWORD(lp)))}, &onX);
        if (k < 0) {   // beside the pills: stop waiting
            if (g_bindCap) BindEndCapture(), Status(L"");
            return 0;
        }
        BindPillBox pb = u->pills[k];
        if (BindCapIs(w, pb.hot, pb.slot)) {   // the waiting pill again (or its X): cancel
            BindEndCapture();
            Status(L"");
        } else if (!pb.add && onX) {
            BindRemove(pb.hot, pb.slot);
        } else {
            BindStartCapture(w, pb.hot, pb.slot);   // a set pill: replace it; Add: a new one
        }
        return 0;
    }
    case WM_RBUTTONUP: {   // a set pill: Remove
        if (!u) break;
        int k = BindHit(w, POINT{int(short(LOWORD(lp))), int(short(HIWORD(lp)))}, nullptr);
        if (k < 0 || u->pills[k].add || BindCapIs(w, u->pills[k].hot, u->pills[k].slot)) break;
        BindPillBox pb = u->pills[k];
        HMENU mu = CreatePopupMenu();
        AppendMenuW(mu, MF_STRING, 2, Tr(L"Remove"));
        POINT p{int(short(LOWORD(lp))), int(short(HIWORD(lp)))};
        ClientToScreen(w, &p);
        int cmd = TrackPopupMenuEx(mu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, w, nullptr);
        DestroyMenu(mu);
        if (cmd == 2) BindRemove(pb.hot, pb.slot);
        return 0;
    }
    case WM_GETDLGCODE:   // while waiting: every key is the one being set (Tab, Enter, Esc too - not the dialog's)
        return g_bindCap == w ? DLGC_WANTALLKEYS | DLGC_WANTMESSAGE | DLGC_WANTCHARS : 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        if (g_bindCap != w) break;
        UINT vk = UINT(wp);
        if (vk == VK_CONTROL || vk == VK_SHIFT || vk == VK_MENU || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_LSHIFT ||
            vk == VK_RSHIFT || vk == VK_LMENU || vk == VK_RMENU || vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL || vk == VK_NUMLOCK)
            return 0;   // (a modifier on its own: wait for the key)
        if (u && u->padOnly) {   // (a key here would never reach the virtual pad: the mod ignores it)
            Status(L"Only a button on the wheel or a controller can be set here (the pill's X cancels).");
            return 0;
        }
        std::wstring name = BindVkName(vk);
        if (name.empty()) {
            Status(L"That key can't be used for a hotkey - try another (the pill's X cancels).");
            return 0;
        }
        std::wstring combo;
        if (GetKeyState(VK_CONTROL) < 0) combo += L"Ctrl+";
        if (GetKeyState(VK_SHIFT) < 0) combo += L"Shift+";
        if (GetKeyState(VK_MENU) < 0) combo += L"Alt+";
        GhBindDeliver(combo + name);
        return 0;
    }
    case WM_CHAR:
    case WM_SYSCHAR:
    case WM_SYSKEYUP:
    case WM_KEYUP:
        if (g_bindCap == w || m == WM_SYSCHAR) return 0;   // (no beeps, no system menu from Alt)
        break;
    case WM_KILLFOCUS:
        if (g_bindCap == w) BindEndCapture(), Status(L"");
        break;
    case WM_SHOWWINDOW:
        if (!wp && g_bindCap == w) BindEndCapture();
        break;
    case WM_ENABLE:
        if (!wp && g_bindCap == w) BindEndCapture();
        InvalidateRect(w, nullptr, FALSE);
        break;
    case WM_NOTIFY: {   // the tooltip: the pill's whole name, and what else has it
        auto* nh = reinterpret_cast<NMHDR*>(lp);
        if (nh->code == TTN_GETDISPINFOW && u) {
            static std::wstring tip;
            tip.clear();
            if (u->hotPill >= 0 && u->hotPill < int(u->pills.size()) && !u->pills[u->hotPill].add) {
                BindPillBox& pb = u->pills[u->hotPill];
                std::vector<std::wstring> v = BindList(pb.hot);
                if (pb.slot < int(v.size())) {
                    tip = v[pb.slot];
                    int cl = BindClash(pb.hot, v[pb.slot]);
                    if (cl >= 0) tip += L"\n" + Tf(L"Also set for \"%s\".", Tr(kHot[cl].label));
                }
            }
            reinterpret_cast<NMTTDISPINFOW*>(lp)->lpszText = tip.empty() ? const_cast<wchar_t*>(L"") : tip.data();
            return 0;
        }
        break;
    }
    }
    return DefWindowProcW(w, m, wp, lp);
}

// Build: the hidden boxes that hold the actions' text, and one list of boxes (points). Returns it; GhBindListNatural
// says how tall its boxes are, and the caller sizes it (it scrolls when shorter).
HWND GhBindList(const std::vector<BindRowDef>& rows, int x, int y, int w, int h, int labelW, int page)
{
    static bool reg;
    if (!reg) {
        WNDCLASSW bc{};
        bc.lpfnWndProc = BindProc;
        bc.hInstance = g_inst;
        bc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        bc.lpszClassName = L"gh_bindlist";
        RegisterClassW(&bc);
        reg = true;
    }
    for (auto& r : rows) ShowWindow(Mk(L"EDIT", L"", ES_AUTOHSCROLL, x, y, w, 22, ID_HOT0 + r.hot), SW_HIDE);   // (never shown)
    HWND c = CreateWindowExW(0, L"gh_bindlist", L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP, S(x), S(y), S(w), S(h), g_wnd,
                             HMENU(INT_PTR(ID_BIND0 + page)), g_inst, nullptr);
    SetWindowTheme(c, L"DarkMode_Explorer", nullptr);   // (a dark scroll bar)
    BindUi* u = new BindUi;
    for (auto& r : rows) u->rows.push_back({r.hot, Tr(r.caption.c_str())});
    u->labelW = S(labelW);
    SetWindowLongPtrW(c, GWLP_USERDATA, LONG_PTR(u));
    Place(c, page);
    g_bindLists.push_back(c);
    BindRelayout(c);
    if (!g_bindTip) {
        g_bindTip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
                                    CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, g_wnd, nullptr, g_inst, nullptr);
        SendMessageW(g_bindTip, TTM_SETMAXTIPWIDTH, 0, S(420));
    }
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_SUBCLASS;
    ti.hwnd = c;
    ti.uId = 1;
    SetRect(&ti.rect, 0, 0, 30000, 30000);
    ti.lpszText = LPSTR_TEXTCALLBACKW;
    SendMessageW(g_bindTip, TTM_ADDTOOLW, 0, LPARAM(&ti));
    return c;
}
// the boxes' whole height, in points (as laid out at the list's width, without a scroll bar)
int GhBindListNatural(HWND c)
{
    BindUi* u = BindUiOf(c);
    if (!u) return 0;
    RECT rc;
    GetWindowRect(c, &rc);
    BindLayoutAt(c, u, rc.right - rc.left);
    return MulDiv(u->contentH, 96, g_dpi) + 1;
}
void GhBindListSize(HWND c, int hPt)
{
    RECT rc;
    GetWindowRect(c, &rc);
    SetWindowPos(c, nullptr, 0, 0, rc.right - rc.left, S(hPt), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    BindRelayout(c);
}
void GhBindPadOnly(HWND c)
{
    if (BindUi* u = BindUiOf(c)) u->padOnly = true;
}
// Build starts again (a new scale): no pill waits, a new tooltip
void GhBindsClear()
{
    g_bindCap = nullptr;
    g_bindLists.clear();
    if (g_bindTip) DestroyWindow(g_bindTip), g_bindTip = nullptr;
}
