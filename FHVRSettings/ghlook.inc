// ghlook.inc - the look of GrayHorizon Settings (2026-12-10, GrayHorizon: "beautify" after his mockup): icons from Windows'
// own icon font, buttons drawn with an icon and rounded corners, the tab strip with an icon per tab, and a footer bar
// with the game's state, the age of the live status and the version.
// Shared: FHVRSettings (FH4 / FH5 / FH6) and FH3VR\settings include this file from here.
//
// The icons are characters of "Segoe Fluent Icons" (Windows 11) or "Segoe MDL2 Assets" (Windows 10), the fonts
// Windows draws its own icons with: sharp at any scale, nothing to ship.
//
// Needs, from the including .cpp: g_wnd, g_inst, g_font, g_small, g_bold, g_dpi, S, kBg / kFg / kDimFg / kAccent,
// g_bgBrush, g_tabPage, g_page, g_liveSeenMs, g_installed, GameRunning, Tr, Tf, and PageGlyph(page) / ButtonGlyphOwn(id)
// (the .cpp's own pages and buttons). Include it after those (beside ghsupport.inc); Build and WndProc call TabProc,
// GhButtonDraw, GhFooterCreate and GhFooterTick - declare the first and third before Build.

// ---- colours of the look's own parts (the window's are kBg & co. in the .cpp)
const COLORREF kBtnFill = RGB(30, 37, 47), kBtnHot = RGB(39, 48, 61), kBtnDown = RGB(24, 30, 38), kBtnEdge = RGB(55, 66, 82),
               kBtnHotEdge = RGB(86, 104, 128), kLine = RGB(44, 52, 64), kFootBg = RGB(15, 19, 25);

// the icon font at the current scale (made again when the scale changes)
HFONT GhIconFont(bool big = false)
{
    static HFONT f[2];
    static int dpi[2];
    int k = big ? 1 : 0;
    if (f[k] && dpi[k] == g_dpi) return f[k];
    if (f[k]) DeleteObject(f[k]);
    dpi[k] = g_dpi;
    int px = S(big ? 20 : 15);
    f[k] = CreateFontW(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH, L"Segoe Fluent Icons");
    HDC dc = GetDC(nullptr);
    HGDIOBJ of = SelectObject(dc, f[k]);
    wchar_t face[64] = L"";
    GetTextFaceW(dc, 64, face);
    SelectObject(dc, of);
    ReleaseDC(nullptr, dc);
    if (lstrcmpiW(face, L"Segoe Fluent Icons")) {   // (Windows 10)
        DeleteObject(f[k]);
        f[k] = CreateFontW(-px, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                           DEFAULT_PITCH, L"Segoe MDL2 Assets");
    }
    return f[k];
}

// ---- the icon of each button (0: none)
wchar_t ButtonGlyphOwn(int id);   // (the .cpp: buttons only it has)
wchar_t ButtonGlyph(int id)
{
    if (wchar_t g = ButtonGlyphOwn(id)) return g;
    if (id >= ID_TOOL0 && id < ID_TOOL0 + 10) {   // the Tools page, in ghsupport.inc's T_ order
        static const wchar_t tools[10] = {0xF000, 0xE8A5, 0xE9F9, 0xE8B7, 0xE838, 0xE91B, 0xE9E9, 0xE8C8, 0xE722, 0xE7B8};
        return tools[id - ID_TOOL0];
    }
    switch (id) {
    case ID_UPDATE: return 0xE896;
    case ID_RESET: return 0xE777;
    case ID_RESTORE: return 0xE81C;   // (History)
    case ID_RSSETUP: return 0xE9E9;
    }
    return 0;
}

HBRUSH GhBackBrush(HWND c);   // (below, with the cards)
// Text with **bold** parts and \n line breaks (2026-12-10, GrayHorizon's wording), word-wrapped in r. Draws when draw is set;
// returns the height in pixels either way. The bold parts in the bright label colour.
HFONT GhBoldOf(HFONT f)
{
    if (f == g_font && g_bold) return g_bold;
    static HFONT from[4], made[4];
    for (int i = 0; i < 4; i++) if (from[i] == f) return made[i];
    LOGFONTW lf{};
    GetObjectW(f, sizeof(lf), &lf);
    lf.lfWeight = FW_BOLD;
    for (int i = 0; i < 4; i++) if (!from[i]) return from[i] = f, made[i] = CreateFontIndirectW(&lf);
    return f;
}
int GhRich(HDC dc, const wchar_t* t, RECT r, HFONT f, COLORREF fg, bool draw)
{
    HFONT fb = GhBoldOf(f);
    HGDIOBJ of = SelectObject(dc, f);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    int lh = tm.tmHeight, x = r.left, y = r.top;
    bool bold = false, space = false;
    if (draw) SetBkMode(dc, TRANSPARENT);
    for (const wchar_t* p = t; *p;) {
        if (*p == L'\n') { x = r.left, y += lh, space = false, p++; continue; }
        if (p[0] == L'*' && p[1] == L'*') { bold = !bold, p += 2; continue; }
        if (*p == L' ') { space = true, p++; continue; }
        const wchar_t* q = p;
        while (*q && *q != L' ' && *q != L'\n' && !(q[0] == L'*' && q[1] == L'*')) q++;
        SelectObject(dc, bold ? fb : f);
        SIZE ws{}, ss{};
        GetTextExtentPoint32W(dc, p, int(q - p), &ws);
        GetTextExtentPoint32W(dc, L" ", 1, &ss);
        int sp = space && x > r.left ? ss.cx : 0;
        if (space && x > r.left && x + sp + ws.cx > r.right) x = r.left, y += lh, sp = 0;   // (breaks only at spaces)
        x += sp;
        if (draw) {
            SetTextColor(dc, bold ? kFg : fg);
            TextOutW(dc, x, y, p, int(q - p));
        }
        x += ws.cx, space = false, p = q;
    }
    SelectObject(dc, of);
    return y + lh - r.top;
}
LRESULT CALLBACK RichProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
    switch (m) {
    case WM_SETFONT: SetPropW(h, L"ghf", HANDLE(wp)); return 0;
    case WM_GETFONT: return LRESULT(GetPropW(h, L"ghf"));
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        RECT rc;
        GetClientRect(h, &rc);
        FillRect(dc, &rc, GhBackBrush(h));
        int n = GetWindowTextLengthW(h);
        std::wstring t(size_t(n) + 1, L'\0');
        GetWindowTextW(h, t.data(), n + 1);
        HFONT f = HFONT(GetPropW(h, L"ghf"));
        GhRich(dc, t.c_str(), rc, f ? f : g_font, kNoteFg, true);
        EndPaint(h, &ps);
        return 0;
    }
    }
    return DefWindowProcW(h, m, wp, lp);
}
// a note with bold parts: the window class (registered on first use); the height in points for nw points of width
const wchar_t* GhRichClass()
{
    static bool reg;
    if (!reg) {
        WNDCLASSW rc{};
        rc.lpfnWndProc = RichProc;
        rc.hInstance = g_inst;
        rc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        rc.lpszClassName = L"gh_rich";
        RegisterClassW(&rc);
        reg = true;
    }
    return L"gh_rich";
}
int GhRichHeight(const wchar_t* t, int nw, HFONT f)
{
    HDC dc = GetDC(g_wnd);
    int h = GhRich(dc, t, RECT{0, 0, S(nw), 0}, f, 0, false);
    ReleaseDC(g_wnd, dc);
    return MulDiv(h, 96, g_dpi) + 2;
}
// ---- a push button: rounded, an icon before the words; accent = the blue one (Save with changes, Update)
int g_footLaunchId;   // the footer's green Launch button (0: none; GhFooterLaunch, below)
LRESULT GhButtonDraw(NMCUSTOMDRAW* cd, bool accent)
{
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND b = cd->hdr.hwndFrom;
    HDC dc = cd->hdc;
    bool off = !IsWindowEnabled(b), hot = (cd->uItemState & CDIS_HOT) != 0, down = (cd->uItemState & CDIS_SELECTED) != 0;
    COLORREF fill, edge, text;
    if (g_footLaunchId && GetDlgCtrlID(b) == g_footLaunchId && !off) {   // the Launch button: green
        fill = down ? RGB(12, 96, 12) : hot ? RGB(30, 150, 40) : RGB(16, 124, 16);
        edge = hot && !down ? RGB(110, 200, 110) : RGB(40, 140, 40);
        text = RGB(255, 255, 255);
    } else if (accent && !off) {
        fill = down ? RGB(0, 84, 153) : hot ? RGB(26, 128, 214) : RGB(0, 103, 192);
        edge = hot && !down ? RGB(96, 170, 235) : RGB(30, 120, 205);
        text = RGB(255, 255, 255);
    } else {
        fill = off ? kBtnDown : down ? kBtnDown : hot ? kBtnHot : kBtnFill;
        edge = off ? kLine : hot && !down ? kBtnHotEdge : kBtnEdge;
        text = off ? kDimFg : kFg;
    }
    RECT rc = cd->rc;
    FillRect(dc, &rc, GhBackBrush(b));   // (the rounded corners: the card's colour or the window's)
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, edge);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, S(8), S(8));
    SelectObject(dc, ob);
    SelectObject(dc, op);
    DeleteObject(br);
    DeleteObject(pen);

    wchar_t t[160];
    GetWindowTextW(b, t, 160);
    wchar_t g = ButtonGlyph(GetDlgCtrlID(b));
    HFONT tf = HFONT(SendMessageW(b, WM_GETFONT, 0, 0)), icf = GhIconFont();
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, text);
    // the icon and the words as one group, centred; words too wide for the button end in "..."
    HGDIOBJ of = SelectObject(dc, tf);
    SIZE ts{};
    GetTextExtentPoint32W(dc, t, lstrlenW(t), &ts);
    int gw = 0, gap = S(8);
    if (g) {
        SelectObject(dc, icf);
        SIZE gs{};
        GetTextExtentPoint32W(dc, &g, 1, &gs);
        gw = gs.cx;
    }
    int pad = S(10), room = (rc.right - rc.left) - 2 * pad, groupW = gw + (g && t[0] ? gap : 0) + ts.cx;
    if (groupW > room) groupW = room;
    int x = rc.left + ((rc.right - rc.left) - groupW) / 2;
    if (g) {
        SelectObject(dc, icf);
        RECT gr{x, rc.top, x + gw, rc.bottom};
        DrawTextW(dc, &g, 1, &gr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        x += gw + gap;
    }
    SelectObject(dc, tf);
    RECT tr{x, rc.top, rc.left + pad + room, rc.bottom};
    DrawTextW(dc, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(dc, of);
    if ((cd->uItemState & CDIS_FOCUS) && !(SendMessageW(b, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) {
        RECT f = rc;
        InflateRect(&f, -S(3), -S(3));
        DrawFocusRect(dc, &f);
    }
    return CDRF_SKIPDEFAULT;
}

// ---- the tab strip: an icon and the name per tab, all tabs as wide; the chosen one in the accent colour, underlined.
// The tab control still does the clicks and the keys, this only paints it.
wchar_t PageGlyph(int page);   // (the .cpp: its pages)
// a quadcopter, drawn (no font has one; GrayHorizon 2026-12-10: "a 4 prop drone - it's what the game uses"): PageGlyph / a card
// returns kGlyphDrone for it
const wchar_t kGlyphDrone = 0x0001;
void GhDrawDrone(HDC dc, RECT r, COLORREF c)
{
    int w = r.right - r.left, h = r.bottom - r.top, d = w < h ? w : h;
    int cx = r.left + w / 2, cy = r.top + h / 2;
    int arm = d * 30 / 100, rot = d * 17 / 100, body = d * 13 / 100;   // centre to rotor, rotor radius, half the body
    int pw = d >= S(20) ? 2 : 1;
    HPEN pen = CreatePen(PS_SOLID, pw, c);
    HBRUSH fill = CreateSolidBrush(c);
    HGDIOBJ op = SelectObject(dc, pen), ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    for (int k = 0; k < 4; k++) {
        int sx = k & 1 ? 1 : -1, sy = k & 2 ? 1 : -1, rx = cx + sx * arm, ry = cy + sy * arm;
        MoveToEx(dc, cx, cy, nullptr);
        LineTo(dc, rx, ry);   // the arm
        Ellipse(dc, rx - rot, ry - rot, rx + rot + 1, ry + rot + 1);   // the rotor
    }
    SelectObject(dc, fill);
    RoundRect(dc, cx - body, cy - body, cx + body + 1, cy + body + 1, body, body);   // the body
    SelectObject(dc, op);
    SelectObject(dc, ob);
    DeleteObject(pen);
    DeleteObject(fill);
}
LRESULT CALLBACK TabProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR)
{
    if (m == WM_ERASEBKGND) return 1;
    if (m != WM_PAINT) return DefSubclassProc(h, m, w, l);
    InvalidateRect(h, nullptr, FALSE);   // all of it: the control repaints only the tabs, and the underline sits below them
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    FillRect(dc, &rc, g_bgBrush);
    SetBkMode(dc, TRANSPARENT);
    HBRUSH line = CreateSolidBrush(kLine), accent = CreateSolidBrush(kAccent);
    RECT base{rc.left, rc.bottom - 1, rc.right, rc.bottom};
    FillRect(dc, &base, line);
    int n = int(SendMessageW(h, TCM_GETITEMCOUNT, 0, 0)), cur = int(SendMessageW(h, TCM_GETCURSEL, 0, 0));
    HFONT icf = GhIconFont();
    bool icons = true;   // (2026-12-10: with many tabs - FH3 has eight - a word that would not fit drops every tab's icon)
    {
        HGDIOBJ of0 = SelectObject(dc, g_font);
        for (int i = 0; i < n && icons; i++) {
            RECT r;
            SendMessageW(h, TCM_GETITEMRECT, WPARAM(i), LPARAM(&r));
            wchar_t t[64] = L"";
            TCITEMW it{};
            it.mask = TCIF_TEXT, it.pszText = t, it.cchTextMax = 64;
            SendMessageW(h, TCM_GETITEMW, WPARAM(i), LPARAM(&it));
            SIZE ts{};
            GetTextExtentPoint32W(dc, t, lstrlenW(t), &ts);
            if (ts.cx + S(16) + S(6) + S(6) > r.right - r.left) icons = false;   // (icon, gap, 3 each side: 2026-12-13, translations)
        }
        SelectObject(dc, of0);
    }
    for (int i = 0; i < n; i++) {
        RECT r;
        SendMessageW(h, TCM_GETITEMRECT, WPARAM(i), LPARAM(&r));
        wchar_t t[64] = L"";
        TCITEMW it{};
        it.mask = TCIF_TEXT, it.pszText = t, it.cchTextMax = 64;
        SendMessageW(h, TCM_GETITEMW, WPARAM(i), LPARAM(&it));
        wchar_t g = icons && i < int(g_tabPage.size()) ? PageGlyph(g_tabPage[i]) : 0;
        bool sel = i == cur;
        if (sel) {
            RECT u{r.left + S(6), rc.bottom - S(3), r.right - S(6), rc.bottom};
            FillRect(dc, &u, accent);
        }
        SetTextColor(dc, sel ? kAccent : kDimFg);
        HGDIOBJ of = SelectObject(dc, g_font);
        SIZE ts{}, gs{};
        GetTextExtentPoint32W(dc, t, lstrlenW(t), &ts);
        if (g == kGlyphDrone) {
            gs.cx = S(20);
        } else if (g) {
            SelectObject(dc, icf);
            GetTextExtentPoint32W(dc, &g, 1, &gs);
        }
        int gap = g ? S(6) : 0, groupW = gs.cx + gap + ts.cx, x = r.left + ((r.right - r.left) - groupW) / 2;
        if (x < r.left + S(3)) x = r.left + S(3);
        if (g == kGlyphDrone) {
            int my = (rc.top + rc.bottom - S(2)) / 2;
            GhDrawDrone(dc, RECT{x, my - S(10), x + S(20), my + S(10)}, sel ? kAccent : kDimFg);
        } else if (g) {
            RECT gr{x, rc.top, x + gs.cx, rc.bottom - S(2)};
            DrawTextW(dc, &g, 1, &gr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(dc, g_font);
        SetTextColor(dc, sel ? kFg : kDimFg);
        RECT tr{x + gs.cx + gap, rc.top, r.right - S(3), rc.bottom - S(2)};
        DrawTextW(dc, t, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, of);
    }
    DeleteObject(line);
    DeleteObject(accent);
    EndPaint(h, &ps);
    return 0;
}
// all tabs as wide: the strip's width shared out (after the tabs are in)
void GhTabsFit(HWND tab, int widthPt, int heightPt)
{
    int n = int(SendMessageW(tab, TCM_GETITEMCOUNT, 0, 0));
    if (n <= 0) return;
    SetWindowLongPtrW(tab, GWL_STYLE, GetWindowLongPtrW(tab, GWL_STYLE) | TCS_FIXEDWIDTH);
    SendMessageW(tab, TCM_SETITEMSIZE, 0, MAKELPARAM(S(widthPt) / n - 1, S(heightPt)));
}

// ---- the footer bar: a dot and whether the game runs, how old the live status is, the version
HWND g_footer, g_footBtn;      // g_footBtn: the Update button when it sits in the bar (FH4 / FH5 / FH6, 2026-12-10)
HWND g_footLaunch;             // the green Launch button over the left of the bar while the game is not running (FH4/5/6)
int g_footY;                   // ... the bar's top (points); g_footLaunchId: its id, up with GhButtonDraw
ULONGLONG g_footLaunchMs;      // when it was pressed (greyed out for a while: the game takes time to show)
bool g_footLaunchHold;         // the .cpp holds it greyed out (FH3: the SteamVR folder fix is running)
bool g_footGame;               // the game was running at the last look (looked at every 2 s)
ULONGLONG g_footGameMs;
extern HWND g_bindCap;        // (ghbind.inc, included after this file)
LRESULT CALLBACK FooterProc(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (m == WM_ERASEBKGND) return 1;
    if (m != WM_PAINT) return DefWindowProcW(h, m, w, l);
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ oldBmp = SelectObject(mem, bmp);
    HBRUSH bg = CreateSolidBrush(kFootBg), line = CreateSolidBrush(kLine);
    FillRect(mem, &rc, bg);
    RECT top{0, 0, rc.right, 1};
    FillRect(mem, &top, line);
    SetBkMode(mem, TRANSPARENT);
    ULONGLONG now = GetTickCount64();
    bool live = g_liveSeenMs && now - g_liveSeenMs < 4000;
    // the dot: green while the status arrives, amber with the game running and no status, grey without the game
    COLORREF dotCol = live ? RGB(70, 200, 110) : g_footGame ? RGB(240, 170, 60) : RGB(110, 118, 130);
    int pad = S(14), cy = rc.bottom / 2, d = S(9), x = pad;
    HBRUSH db = CreateSolidBrush(dotCol);
    HPEN np = CreatePen(PS_SOLID, 1, dotCol);
    HGDIOBJ ob = SelectObject(mem, db), op = SelectObject(mem, np);
    Ellipse(mem, x, cy - d / 2, x + d, cy - d / 2 + d);
    SelectObject(mem, ob);
    SelectObject(mem, op);
    DeleteObject(db);
    DeleteObject(np);
    x += d + S(8);
    HGDIOBJ of = SelectObject(mem, g_font);
    auto text = [&](const wchar_t* s, COLORREF c) {
        SetTextColor(mem, c);
        SIZE sz{};
        GetTextExtentPoint32W(mem, s, lstrlenW(s), &sz);
        RECT r{x, 0, x + sz.cx + 2, rc.bottom};
        DrawTextW(mem, s, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        x += sz.cx;
    };
    auto sep = [&]() {
        x += S(14);
        RECT s{x, cy - S(9), x + 1, cy + S(9)};
        FillRect(mem, &s, line);
        x += S(14);
    };
    // (2026-12-10, GrayHorizon: whether the game runs is enough - the live status's age went; while the game is not running the
    // Launch button covers this place where there is one)
    if (!(g_footLaunch && IsWindowVisible(g_footLaunch))) text(Tr(live || g_footGame ? L"Game running" : L"Game not running"), kFg);
    (void)sep;
    // right: the version (or, while it shows, the Update button over that place)
    if (g_installed != L"0" && !g_installed.empty() && !(g_footBtn && IsWindowVisible(g_footBtn))) {
        std::wstring v = Tf(L"GrayHorizon %s", g_installed.c_str());
        SIZE sz{};
        GetTextExtentPoint32W(mem, v.c_str(), int(v.size()), &sz);
        SetTextColor(mem, kDimFg);
        RECT r{rc.right - pad - sz.cx, 0, rc.right - pad, rc.bottom};
        DrawTextW(mem, v.c_str(), -1, &r, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    }
    SelectObject(mem, of);
    DeleteObject(bg);
    DeleteObject(line);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, oldBmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(h, &ps);
    return 0;
}
// Build: the bar across the window's foot (points); returns its height. withUpdate: the Update button lives at its right
// end (hidden until an update exists), in place of the version.
int GhFooterCreate(int y, int widthPt, bool withUpdate)
{
    static bool reg;
    if (!reg) {
        WNDCLASSW fc{};
        fc.lpfnWndProc = FooterProc;
        fc.hInstance = g_inst;
        fc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        fc.lpszClassName = L"gh_footer";
        RegisterClassW(&fc);
        reg = true;
    }
    const int h = 34;
    g_footY = y, g_footLaunch = nullptr, g_footLaunchId = 0;
    g_footer = CreateWindowExW(0, L"gh_footer", L"", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, 0, S(y), S(widthPt), S(h), g_wnd, nullptr,
                               g_inst, nullptr);
    g_footBtn = nullptr;
    if (withUpdate) {
        int uw = 220;
        g_footBtn = Mk(L"BUTTON", L"", BS_PUSHBUTTON | WS_TABSTOP, widthPt - 12 - uw, y + 3, uw, 28, ID_UPDATE, g_bold);
        ShowWindow(g_footBtn, SW_HIDE);   // (when an update exists)
        SetWindowPos(g_footBtn, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    return h;
}
// after GhFooterCreate: the green Launch button (id; FH4 / FH5 / FH6), shown while the game is not running
void GhFooterLaunch(int id, const wchar_t* text)
{
    g_footLaunchId = id;
    g_footLaunch = Mk(L"BUTTON", text, BS_PUSHBUTTON | WS_TABSTOP, 12, g_footY + 3, 260, 28, id, g_bold);
    ShowWindow(g_footLaunch, SW_HIDE);
    SetWindowPos(g_footLaunch, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
void GhFooterLaunched() { g_footLaunchMs = GetTickCount64(); if (g_footLaunch) EnableWindow(g_footLaunch, FALSE); }
// the live timer (twice a second): the game looked for every 2 s, the bar repainted
void GhFooterTick()
{
    ULONGLONG now = GetTickCount64();
    if (!g_footGameMs || now - g_footGameMs >= 2000) g_footGame = GameRunning(), g_footGameMs = now;
    if (g_footLaunch) {
        bool live = g_liveSeenMs && now - g_liveSeenMs < 4000, show = !g_footGame && !live;
        if (show != bool(IsWindowVisible(g_footLaunch))) ShowWindow(g_footLaunch, show ? SW_SHOWNA : SW_HIDE);
        bool en = !g_footLaunchHold && (!g_footLaunchMs || now - g_footLaunchMs > 30000);   // (30 s for the game to appear)
        if (en != bool(IsWindowEnabled(g_footLaunch))) EnableWindow(g_footLaunch, en);
    }
    // the line at the bottom (Status, in the .cpp): cleared once stale - the game started or stopped since, or 30 s went by
    // (not while a hotkey waits for its key, an update installs or FH3's SteamVR folder fix runs: those lines are live)
    bool running = g_footGame || (g_liveSeenMs && now - g_liveSeenMs < 4000);
    bool busy = g_bindCap || g_updBusy || g_footLaunchHold;
    if (g_statusMs) {
        if (g_statusGame < 0) g_statusGame = running;
        if (!busy && (int(running) != g_statusGame || (!g_statusKeep && now - g_statusMs > 30000))) g_statusMs = 0;
    }
    if (!g_statusMs && !busy) {   // idle: a word while the game runs, else nothing
        const wchar_t* want = running ? GhTrW(L"The game is running: changes apply the next time it starts.") : L"";
        wchar_t cur[1024];
        GetDlgItemTextW(g_wnd, ID_STATUS, cur, 1024);
        if (lstrcmpW(cur, want)) SetDlgItemTextW(g_wnd, ID_STATUS, want);
    }
    if (g_footer && !IsIconic(g_wnd)) InvalidateRect(g_footer, nullptr, FALSE);
}

// the title bar in the window's own colour (Windows 11; Windows 10 keeps its dark one)
void GhCaptionColour(HWND w)
{
    COLORREF c = kBg;
    DwmSetWindowAttribute(w, 35 /* DWMWA_CAPTION_COLOR */, &c, sizeof(c));
}

// ---- cards (step 2, 2026-12-10): a rounded panel per group on a page - an icon, a title and a line or two of words at
// its top, the group's controls under them. Build lays them out (GhCardBegin / GhCardEnd, in points); the window paints
// them (GhCardsPaint, WM_PAINT), and the controls on a card take its colour (GhBackBrush).
const COLORREF kCard = RGB(25, 31, 40);
const int kCardTextX = 44, kCardGap = 10;
struct GhCard { int page, x, y, w, h; wchar_t glyph; std::wstring title, desc; int descH; };
std::vector<GhCard> g_cards;
void GhCardsClear() { g_cards.clear(); }
// a card from y (x, w: its own edges); returns where its controls start
int GhCardBegin(int page, int x, int y, int w, wchar_t glyph, const wchar_t* title, const wchar_t* desc)
{
    GhCard c{page, x, y, w, 0, glyph, GhTrW(title), desc ? GhTrW(desc) : L"", 0};
    if (!c.desc.empty()) {
        c.descH = GhRichHeight(c.desc.c_str(), w - kCardTextX - 14, g_small);   // (**bold** parts)
    }
    g_cards.push_back(c);
    return y + 12 + 22 + (c.descH ? c.descH + 2 : 0) + 10;
}
// the last card ends under its controls (y: the bottom of the last one); returns where the next card starts
int GhCardEnd(int y)
{
    if (g_cards.empty()) return y;
    GhCard& c = g_cards.back();
    c.h = y + 12 - c.y;
    return c.y + c.h + kCardGap;
}
// (2026-12-10) the cards so far, and a card's bottom set after the fact (the hotkey lists size themselves last)
size_t GhCardCount() { return g_cards.size(); }
int GhCardSetBottom(size_t idx, int y)
{
    if (idx >= g_cards.size()) return y;
    GhCard& c = g_cards[idx];
    c.h = y + 12 - c.y;
    return c.y + c.h + kCardGap;
}
HBRUSH GhCardBrush()
{
    static HBRUSH b = CreateSolidBrush(kCard);
    return b;
}
// a control's background: its card's colour, or the window's
HBRUSH GhBackBrush(HWND c)
{
    RECT r;
    if (!GetWindowRect(c, &r)) return g_bgBrush;
    MapWindowPoints(nullptr, g_wnd, reinterpret_cast<POINT*>(&r), 2);
    POINT p{(r.left + r.right) / 2, (r.top + r.bottom) / 2};
    if (g_footer) {   // (the Update button in the footer bar)
        RECT fr;
        GetWindowRect(g_footer, &fr);
        MapWindowPoints(nullptr, g_wnd, reinterpret_cast<POINT*>(&fr), 2);
        static HBRUSH foot = CreateSolidBrush(kFootBg);
        if (PtInRect(&fr, p)) return foot;
    }
    for (auto& k : g_cards) {
        if (k.page != g_page) continue;
        RECT kr{S(k.x), S(k.y), S(k.x + k.w), S(k.y + k.h)};
        if (PtInRect(&kr, p)) return GhCardBrush();
    }
    return g_bgBrush;
}
void GhCardsPaint(HDC dc)
{
    HBRUSH fill = GhCardBrush();
    HPEN edge = CreatePen(PS_SOLID, 1, kLine);
    HGDIOBJ ob = SelectObject(dc, fill), op = SelectObject(dc, edge), of = SelectObject(dc, g_font);
    SetBkMode(dc, TRANSPARENT);
    for (auto& k : g_cards) {
        if (k.page != g_page) continue;
        int x = S(k.x), y = S(k.y);
        RoundRect(dc, x, y, S(k.x + k.w), S(k.y + k.h), S(10), S(10));
        if (k.glyph == kGlyphDrone) {
            GhDrawDrone(dc, RECT{x + S(13), y + S(11), x + S(13 + 23), y + S(11 + 23)}, kAccent);
            SelectObject(dc, edge);   // (back to the card's pen and brush)
            SelectObject(dc, fill);
        } else if (k.glyph) {
            SelectObject(dc, GhIconFont(true));
            SetTextColor(dc, kAccent);
            RECT gr{x + S(14), y + S(12), x + S(kCardTextX), y + S(12 + 24)};
            DrawTextW(dc, &k.glyph, 1, &gr, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
        }
        SelectObject(dc, g_bold);
        SetTextColor(dc, kFg);
        RECT tr{x + S(kCardTextX), y + S(12), S(k.x + k.w - 14), y + S(12 + 22)};
        DrawTextW(dc, k.title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        if (!k.desc.empty()) {
            RECT dr{x + S(kCardTextX), y + S(12 + 22), S(k.x + k.w - 14), y + S(12 + 22 + k.descH + 2)};
            GhRich(dc, k.desc.c_str(), dr, g_small, kDimFg, true);
        }
    }
    SelectObject(dc, ob);
    SelectObject(dc, op);
    SelectObject(dc, of);
    DeleteObject(edge);
}

// ---- on / off switches (2026-12-10, GrayHorizon: the GrayHorizon card's boxes as switches): a checkbox drawn as a pill with a
// knob - blue with the knob right when on, dark with it left when off - and its words after it. The checkbox still does
// the clicks and the keys.
LRESULT GhSwitchDraw(NMCUSTOMDRAW* cd)
{
    if (cd->dwDrawStage != CDDS_PREPAINT) return CDRF_DODEFAULT;
    HWND b = cd->hdr.hwndFrom;
    HDC dc = cd->hdc;
    bool on = SendMessageW(b, BM_GETCHECK, 0, 0) == BST_CHECKED, off = !IsWindowEnabled(b), hot = (cd->uItemState & CDIS_HOT) != 0;
    RECT rc = cd->rc;
    FillRect(dc, &rc, GhBackBrush(b));
    int tw = S(36), th = S(18), ty = (rc.top + rc.bottom - th) / 2;
    RECT tr{rc.left, ty, rc.left + tw, ty + th};
    COLORREF fill = on ? (off ? RGB(40, 70, 105) : hot ? RGB(96, 176, 255) : kAccent) : (hot && !off ? kBtnHot : kBtnFill);
    COLORREF edge = on ? fill : off ? kLine : hot ? kBtnHotEdge : RGB(100, 112, 130);
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, edge);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    RoundRect(dc, tr.left, tr.top, tr.right, tr.bottom, th, th);
    DeleteObject(SelectObject(dc, ob));
    DeleteObject(SelectObject(dc, op));
    int kd = th - S(6), kx = on ? tr.right - S(3) - kd : tr.left + S(3), ky = ty + S(3);
    COLORREF knob = on ? RGB(255, 255, 255) : off ? RGB(80, 88, 100) : RGB(170, 180, 195);
    br = CreateSolidBrush(knob);
    pen = CreatePen(PS_SOLID, 1, knob);
    ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    Ellipse(dc, kx, ky, kx + kd, ky + kd);
    DeleteObject(SelectObject(dc, ob));
    DeleteObject(SelectObject(dc, op));
    wchar_t t[256];
    GetWindowTextW(b, t, 256);
    HGDIOBJ of = SelectObject(dc, HFONT(SendMessageW(b, WM_GETFONT, 0, 0)));
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, off ? kDimFg : kFg);
    RECT xr{tr.right + S(10), rc.top, rc.right, rc.bottom};
    DrawTextW(dc, t, -1, &xr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if ((cd->uItemState & CDIS_FOCUS) && !(SendMessageW(b, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) {
        RECT fr = xr;
        DrawTextW(dc, t, -1, &fr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_CALCRECT);
        fr.top = rc.top + 1, fr.bottom = rc.bottom - 1, fr.left -= 1, fr.right += 2;
        DrawFocusRect(dc, &fr);
    }
    SelectObject(dc, of);
    return CDRF_SKIPDEFAULT;
}
