// ghmenudraw.inc - the look of the in-headset menu (2026-12-11, GrayHorizon: "update the in headset menu with the new look the
// settings program has", after his mockup): the Settings' navy palette, the rows on a card, the chosen row lit in the
// accent blue, on / off values as switches, "<  x  >" values as a chooser with chevrons, a page link as a chevron, the
// hints in a footer bar. Shared: the source of truth is FHVRSettings\ghmenudraw.inc; each mod folder has a copy (like
// ghjoy.inc), and xrhook's MenuDraw calls GhMenuDraw. FHVRSettings\menupreview draws the pages to PNG files with it.
//
// The menu's text is what ghmenu.inc's MenuShow builds, one line each:
//   line 1      the title ("GrayHorizon FH6-1.0.8" on the main page, then " - Update Available" when there is one)
//   ">" / " "   a row, chosen or not; "\a" after it greys the row; "label\tvalue"
//   "~"         a hint (the footer)
//   "|"         words, wrapped ("|" alone: a small gap)
// Nothing about the pages is known here: the look comes from the text alone, so the menu's logic is unchanged.
//
// Shapes are drawn into the picture's pixels with soft edges (no GDI shapes: those have jagged edges, which shimmer in a
// headset); the words with GDI on top of them. Needs <windows.h>, <string>, <vector>, <algorithm>, <cmath> and ghlang.h;
// includes ghmenuicon.h (the Settings icon as pixels: gen_menuicon.py).
//
// In words ('|' lines) **like this** is bold (2026-12-11, the learning mode summary).

#include "ghmenuicon.h"

namespace ghmd {

const COLORREF kBg = RGB(19, 24, 31), kCard = RGB(25, 31, 40), kLine = RGB(44, 52, 64), kFootBg = RGB(14, 18, 24),
               kAccent = RGB(64, 156, 255), kFg = RGB(236, 240, 245), kRowFg = RGB(214, 220, 228), kDimFg = RGB(142, 152, 168),
               kGreyFg = RGB(92, 100, 112), kSelFill = RGB(27, 52, 84), kBtnFill = RGB(34, 42, 54), kSwitchEdge = RGB(100, 112, 130),
               kKnobOff = RGB(170, 180, 195), kWarm = RGB(240, 170, 60);

struct Canvas {
    uint32_t* px;   // 0x00RRGGBB (the DIB)
    int w, h;
};

inline uint32_t Mix(uint32_t d, COLORREF c, float a)
{
    if (a <= 0.f) return d;
    if (a > 1.f) a = 1.f;
    int dr = d >> 16 & 255, dg = d >> 8 & 255, db = d & 255;
    dr += int((int(GetRValue(c)) - dr) * a + (GetRValue(c) >= dr ? 0.5f : -0.5f));
    dg += int((int(GetGValue(c)) - dg) * a + (GetGValue(c) >= dg ? 0.5f : -0.5f));
    db += int((int(GetBValue(c)) - db) * a + (GetBValue(c) >= db ? 0.5f : -0.5f));
    return uint32_t(dr) << 16 | uint32_t(dg) << 8 | uint32_t(db);
}

// how much of pixel (px, py) the rounded rectangle covers (0..1), soft over one pixel at its edge
inline float Cover(float x0, float y0, float x1, float y1, float r, int px, int py)
{
    float cx = px + 0.5f, cy = py + 0.5f;
    if (x1 - x0 <= 0.f || y1 - y0 <= 0.f) return 0.f;
    r = (std::min)({r, (x1 - x0) * 0.5f, (y1 - y0) * 0.5f});
    float qx = (std::max)({x0 + r - cx, 0.f, cx - (x1 - r)}), qy = (std::max)({y0 + r - cy, 0.f, cy - (y1 - r)});
    float d = sqrtf(qx * qx + qy * qy);
    float c = r + 0.5f - d;   // (r = 0: a plain rectangle, soft by half a pixel)
    return c <= 0.f ? 0.f : c >= 1.f ? 1.f : c;
}

inline void FillRound(Canvas& cv, float x0, float y0, float x1, float y1, float r, COLORREF c, float a = 1.f)
{
    int ix0 = (std::max)(0, int(floorf(x0))), iy0 = (std::max)(0, int(floorf(y0)));
    int ix1 = (std::min)(cv.w, int(ceilf(x1))), iy1 = (std::min)(cv.h, int(ceilf(y1)));
    for (int y = iy0; y < iy1; y++)
        for (int x = ix0; x < ix1; x++) {
            float k = Cover(x0, y0, x1, y1, r, x, y);
            if (k > 0.f) cv.px[y * cv.w + x] = Mix(cv.px[y * cv.w + x], c, k * a);
        }
}

// the edge of a rounded rectangle, w pixels wide, inside it
inline void RingRound(Canvas& cv, float x0, float y0, float x1, float y1, float r, float w, COLORREF c, float a = 1.f)
{
    int ix0 = (std::max)(0, int(floorf(x0))), iy0 = (std::max)(0, int(floorf(y0)));
    int ix1 = (std::min)(cv.w, int(ceilf(x1))), iy1 = (std::min)(cv.h, int(ceilf(y1)));
    for (int y = iy0; y < iy1; y++)
        for (int x = ix0; x < ix1; x++) {
            float k = Cover(x0, y0, x1, y1, r, x, y) - Cover(x0 + w, y0 + w, x1 - w, y1 - w, (std::max)(0.f, r - w), x, y);
            if (k > 0.f) cv.px[y * cv.w + x] = Mix(cv.px[y * cv.w + x], c, k * a);
        }
}

inline void Circle(Canvas& cv, float cx, float cy, float r, COLORREF c, float a = 1.f)
{
    FillRound(cv, cx - r, cy - r, cx + r, cy + r, r, c, a);
}

// The GrayHorizon Settings icon (ghmenuicon.h), its top left at (x, y)
inline void Icon(Canvas& cv, int x, int y)
{
    for (int j = 0; j < kGhMenuIconN; j++)
        for (int i = 0; i < kGhMenuIconN; i++) {
            int px = x + i, py = y + j;
            if (px < 0 || py < 0 || px >= cv.w || py >= cv.h) continue;
            unsigned int c = kGhMenuIcon[j * kGhMenuIconN + i];
            float a = (c >> 24) / 255.f;
            if (a > 0.f) cv.px[py * cv.w + px] = Mix(cv.px[py * cv.w + px], RGB(c >> 16 & 255, c >> 8 & 255, c & 255), a);
        }
}

// (unused since the icon, 2026-12-11) The mark: a sun on the horizon, with the horizon's lines under it (Settings' title has no mark: this one is the menu's)
inline void Logo(Canvas& cv, float x, float cy)
{
    const float w = 46.f, sunR = 13.f, base = cy + 3.f;
    // the sun: a disc, its lower half under the horizon
    int ix0 = int(x + w / 2 - sunR - 1), ix1 = int(x + w / 2 + sunR + 2), iy0 = int(base - sunR - 1), iy1 = int(base);
    for (int yy = (std::max)(0, iy0); yy < (std::min)(cv.h, iy1); yy++)
        for (int xx = (std::max)(0, ix0); xx < (std::min)(cv.w, ix1); xx++) {
            float dx = xx + 0.5f - (x + w / 2), dy = yy + 0.5f - base;
            float k = sunR + 0.5f - sqrtf(dx * dx + dy * dy);
            k = k <= 0.f ? 0.f : k >= 1.f ? 1.f : k;
            float under = base - (yy + 0.5f);   // soft against the horizon too
            if (under < 0.5f) k *= under + 0.5f;
            if (k > 0.f) cv.px[yy * cv.w + xx] = Mix(cv.px[yy * cv.w + xx], kAccent, k);
        }
    FillRound(cv, x, base + 3.f, x + w, base + 7.f, 2.f, kAccent);
    FillRound(cv, x + 7.f, base + 11.f, x + w - 7.f, base + 15.f, 2.f, kAccent, 0.7f);
    FillRound(cv, x + 14.f, base + 19.f, x + w - 14.f, base + 23.f, 2.f, kAccent, 0.45f);
}

inline HFONT Font(int px, int weight, const wchar_t* face = nullptr)
{
    return CreateFontW(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                       DEFAULT_PITCH, face ? face : GhLangFontFace(L"Segoe UI"));
}

// Windows' icon font: Segoe Fluent Icons (Windows 11), else Segoe MDL2 Assets (Windows 10)
inline HFONT IconFont(HDC dc, int px)
{
    HFONT f = Font(px, FW_NORMAL, L"Segoe Fluent Icons");
    HGDIOBJ old = SelectObject(dc, f);
    wchar_t face[64] = L"";
    GetTextFaceW(dc, 64, face);
    SelectObject(dc, old);
    if (lstrcmpiW(face, L"Segoe Fluent Icons")) {
        DeleteObject(f);
        f = Font(px, FW_NORMAL, L"Segoe MDL2 Assets");
    }
    return f;
}

inline int TextW(HDC dc, HFONT f, const std::wstring& s)
{
    SelectObject(dc, f);
    SIZE sz{};
    GetTextExtentPoint32W(dc, s.c_str(), int(s.size()), &sz);
    return sz.cx;
}

inline void Text(HDC dc, HFONT f, COLORREF c, const std::wstring& s, int x0, int y0, int x1, int y1, UINT fl)
{
    SelectObject(dc, f);
    SetTextColor(dc, c);
    RECT r{x0, y0, x1, y1};
    DrawTextW(dc, s.c_str(), int(s.size()), &r, fl | DT_NOPREFIX);
}

inline std::wstring Trim(const std::wstring& s)
{
    size_t a = s.find_first_not_of(L' '), b = s.find_last_not_of(L' ');
    return a == std::wstring::npos ? std::wstring() : s.substr(a, b - a + 1);
}

inline std::wstring Wide(const char* s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
    return w;
}

// A paragraph with **bold** parts, wrapped at the spaces into width; drawn at (x, y) when draw. Its height.
// Without "**", or with a word wider than the line (Chinese and Japanese have no spaces), GDI wraps it as before.
inline int Para(HDC dc, HFONT fn, HFONT fb, const std::wstring& t, int x, int y, int width, COLORREF cn, COLORREF cb, bool draw)
{
    std::wstring plain;
    struct Word { std::wstring s; bool bold; int w; };
    std::vector<Word> words;
    bool bold = false, rich = t.find(L"**") != std::wstring::npos;
    for (size_t i = 0; i < t.size();) {
        if (t.compare(i, 2, L"**") == 0) { bold = !bold; i += 2; continue; }
        if (t[i] == L' ') { plain += L' '; words.push_back({L" ", bold, 0}); i++; continue; }
        size_t j = i;
        while (j < t.size() && t[j] != L' ' && t.compare(j, 2, L"**") != 0) j++;
        words.push_back({t.substr(i, j - i), bold, 0});
        plain += t.substr(i, j - i);
        i = j;
    }
    for (Word& wd : words) {
        wd.w = TextW(dc, wd.bold ? fb : fn, wd.s);
        if (wd.s != L" " && wd.w > width) rich = false;
    }
    TEXTMETRICW tm{};
    SelectObject(dc, fn);
    GetTextMetricsW(dc, &tm);
    if (!rich) {
        SelectObject(dc, fn);
        RECT r{x, y, x + width, y};
        DrawTextW(dc, plain.c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        if (draw) {
            SetTextColor(dc, cn);
            DrawTextW(dc, plain.c_str(), -1, &r, DT_WORDBREAK | DT_NOPREFIX);
        }
        return int(r.bottom - r.top);
    }
    int lineH = tm.tmHeight, cx = 0, cy = 0;
    for (size_t i = 0; i < words.size(); i++) {
        const Word& wd = words[i];
        if (wd.s == L" ") {
            if (cx) cx += wd.w;   // (none at a line's start)
            continue;
        }
        if (cx && cx + wd.w > width) {   // to the next line (the space before it is dropped)
            cx = 0, cy += lineH;
        }
        if (draw) {
            SelectObject(dc, wd.bold ? fb : fn);
            SetTextColor(dc, wd.bold ? cb : cn);
            TextOutW(dc, x + cx, y + cy, wd.s.c_str(), int(wd.s.size()));
        }
        cx += wd.w;
    }
    return cy + lineH;
}

enum Kind { K_TEXT, K_SWITCH, K_CHOOSE, K_LINK, K_SLIDE };
struct Row {
    bool sel = false, grey = false;
    std::wstring label, value;
    Kind kind = K_TEXT;
    bool on = false;            // K_SWITCH
    std::wstring inner, extra;  // K_CHOOSE: "<  inner  >  extra"; K_LINK: extra before the chevron; K_SLIDE: inner = its text
    float frac = 0.f;           // K_SLIDE: where the knob is, 0..1
};
enum BlockType { B_ROW, B_WORDS, B_GAP };
struct Line {
    BlockType type;
    int row;            // B_ROW: into rows
    std::wstring text;  // B_WORDS
    int h;
};

// one row line (">" / " ", "\a", "label\tvalue") read into a Row: what kind of value it has
inline Row ParseRow(const std::wstring& l, const std::wstring& onW, const std::wstring& offW)
{
    Row r;
    r.sel = !l.empty() && l[0] == L'>';
    std::wstring b = l.empty() ? l : l.substr(1);
    if (!b.empty() && b[0] == L'\a') r.grey = true, b.erase(0, 1);
    size_t tab = b.find(L'\t');
    r.label = tab == std::wstring::npos ? b : b.substr(0, tab);
    std::wstring v = Trim(tab == std::wstring::npos ? L"" : b.substr(tab + 1));
    size_t gt = v.rfind(L'>');
    if (!v.empty() && v[0] == L'\x01') {   // a slider: "\x01" 0..1 "\x01" its text
        size_t k = v.find(L'\x01', 1);
        r.kind = K_SLIDE;
        r.frac = float(_wtof(v.substr(1, k == std::wstring::npos ? std::wstring::npos : k - 1).c_str()));
        r.frac = r.frac < 0.f ? 0.f : r.frac > 1.f ? 1.f : r.frac;
        r.inner = k == std::wstring::npos ? L"" : Trim(v.substr(k + 1));
    } else if (v == onW || v == offW)
        r.kind = K_SWITCH, r.on = v == onW;
    else if (!v.empty() && v[0] == L'<' && gt != std::wstring::npos && gt > 0) {
        r.kind = K_CHOOSE;
        r.inner = Trim(v.substr(1, gt - 1));
        r.extra = Trim(v.substr(gt + 1));
    } else if (!v.empty() && v.back() == L'\x203A') {
        r.kind = K_LINK;
        r.extra = Trim(v.substr(0, v.size() - 1));
    }
    r.value = v;
    return r;
}

}   // namespace ghmd

// The sidebar layout (2026-12-11, GrayHorizon's second mockup; preview only so far): categories down the left, the chosen
// one's rows on the right as tiles under section titles, a footer across. Used when the text has category lines:
//   "=" state glyph name   a category; state '>' = the sidebar has the focus here, '*' = open (the rows have the focus),
//                          ' ' = another; glyph = a character of Windows' icon font
//   "^" text               the car chip under the title
//   "#" text               a section title over the rows that follow
//   value "\x01" f "\x01" t   a slider at f (0..1), t beside it
// The rows scroll when they do not fit: the chosen one is kept in sight.
bool GhMenuDrawSide(HDC dc, ghmd::Canvas& cv, const std::wstring& all, uint8_t* dst, int pitch, bool rgba)
{
    using namespace ghmd;
    const int w = cv.w, h = cv.h;
    static HFONT fBrand, fVer, fChip, fCat, fCatIcon, fSect, fRow, fRowSmall, fValue, fExtra, fBody, fBodyB, fHint, fHintSmall, fIcon, fArrow;
    if (!fBrand) {
        fBrand = Font(38, FW_BOLD);
        fVer = Font(27, FW_SEMIBOLD);
        fChip = Font(24, FW_SEMIBOLD);
        fCat = Font(32, FW_BOLD);
        fCatIcon = IconFont(dc, 28);
        fSect = Font(27, FW_BOLD);
        fRow = Font(36, FW_SEMIBOLD);
        fRowSmall = Font(30, FW_SEMIBOLD);
        fValue = Font(34, FW_NORMAL);
        fExtra = Font(27, FW_NORMAL);
        fBody = Font(29, FW_NORMAL);
        fBodyB = Font(29, FW_BOLD);
        fHint = Font(27, FW_NORMAL);
        fHintSmall = Font(23, FW_NORMAL);
        fIcon = IconFont(dc, 25);
        fArrow = IconFont(dc, 20);
    }
    // ---- read
    std::vector<std::wstring> lines;
    for (size_t p = 0;;) {
        size_t nl = all.find(L'\n', p);
        lines.push_back(all.substr(p, nl == std::wstring::npos ? std::wstring::npos : nl - p));
        if (nl == std::wstring::npos) break;
        p = nl + 1;
    }
    std::wstring title = lines.empty() ? L"" : lines[0], car;
    const std::wstring onW = Wide(GhTr("on")), offW = Wide(GhTr("off"));
    struct Cat { wchar_t state, glyph; std::wstring name; };
    enum { I_ROW, I_SECT, I_WORDS, I_GAP };
    struct Item { int type; Row row; std::wstring text; int h, top; };
    std::vector<Cat> cats;
    std::vector<Item> items;
    std::vector<std::wstring> hints;
    bool contentFocus = false;
    for (size_t i = 1; i < lines.size(); i++) {
        const std::wstring& l = lines[i];
        wchar_t c = l.empty() ? 0 : l[0];
        if (c == L'~') hints.push_back(l.substr(1));
        else if (c == L'^') car = l.substr(1);
        else if (c == L'=') {
            Cat k{l.size() > 1 ? l[1] : L' ', l.size() > 2 ? l[2] : L' ', l.size() > 3 ? l.substr(3) : L""};
            if (k.state == L'*') contentFocus = true;
            cats.push_back(k);
        } else if (c == L'#') items.push_back({I_SECT, Row(), l.substr(1), 0, 0});
        else if (c == L'|') items.push_back({l.size() == 1 ? I_GAP : I_WORDS, Row(), l.substr(1), 0, 0});
        else items.push_back({I_ROW, ParseRow(l, onW, offW), L"", 0, 0});
    }
    std::wstring upd = Wide(GhTr(" - Update Available")), brand = L"GrayHorizon ", badge, version;
    if (title.size() > upd.size() && title.compare(title.size() - upd.size(), upd.size(), upd) == 0) {
        badge = Trim(upd);
        if (badge.size() > 2 && badge[0] == L'-') badge = Trim(badge.substr(1));
        title.erase(title.size() - upd.size());
    }
    if (title.compare(0, brand.size(), brand) == 0) version = Trim(title.substr(brand.size())), title = Trim(brand);

    // ---- layout
    const int kPad = 26, kSideX0 = kPad, kSideX1 = kPad + 318, kDivX = kSideX1 + 22, kCX0 = kDivX + 24, kCX1 = w - kPad;
    const int kFootH = hints.empty() ? 0 : 60, kTileH = 60, kTileGap = 10, kSectH = 50, kCatH = 60, kCatGap = 10;
    const int kTop = 24;
    int contentW = kCX1 - kCX0;
    int total = 0;
    for (Item& it : items) {
        it.top = total;
        if (it.type == I_ROW) it.h = kTileH + kTileGap;
        else if (it.type == I_SECT) it.h = kSectH + (it.top ? 8 : 0);
        else if (it.type == I_GAP) it.h = 12;
        else it.h = Para(dc, fBody, fBodyB, it.text, 0, 0, contentW - 8, 0, 0, false) + 10;
        total += it.h;
    }
    int headH = 112 + (car.empty() ? 0 : 46) + (badge.empty() ? 0 : 46);
    int sideNeed = headH + int(cats.size()) * (kCatH + kCatGap) + 12;
    int bodyH = (std::min)(h - kFootH - kTop - 16, (std::max)(sideNeed, total + 8));
    int panelH = kTop + bodyH + 16 + kFootH;
    int y0 = (h - panelH) / 2, y1 = y0 + panelH;
    int cy0 = y0 + kTop, cy1 = cy0 + bodyH;   // the rows' area
    // scroll: only as far as needed to show the chosen row and the one after it, whole items only
    int off = 0, sel = -1;
    for (size_t i = 0; i < items.size(); i++)
        if (items[i].type == I_ROW && items[i].row.sel) sel = int(i);
    if (total > bodyH && sel >= 0) {
        int want = items[sel].top + items[sel].h + (sel + 1 < int(items.size()) ? items[sel + 1].h : 0);
        off = (std::max)(0, (std::min)(want - bodyH, total - bodyH));
        for (size_t i = 0; i < items.size(); i++)   // start at an item's top: the next one, so the chosen row stays whole
            if (items[i].top < off && items[i].top + items[i].h > off) { off = items[i].top + items[i].h; break; }
    }
    auto shown = [&](const Item& it) { return it.top - off >= 0 && it.top - off + it.h - (it.type == I_ROW ? kTileGap : 0) <= bodyH; };
    bool moreUp = false, moreDown = false;
    for (const Item& it : items)
        if (!shown(it)) (it.top < off ? moreUp : moreDown) = true;

    // ---- shapes
    for (int i = 0; i < w * h; i++) cv.px[i] = 0;
    FillRound(cv, 0.f, float(y0), float(w), float(y1), 0.f, kBg);
    FillRound(cv, float(kDivX - 1), float(cy0 + 6), float(kDivX + 1), float(cy1 - 6), 0.f, kLine);
    if (kFootH) {
        FillRound(cv, 0.f, float(y1 - kFootH), float(w), float(y1), 0.f, kFootBg);
        FillRound(cv, 0.f, float(y1 - kFootH), float(w), float(y1 - kFootH + 2), 0.f, kLine);
    }
    Icon(cv, kSideX0, cy0 + 6);
    int sy = cy0 + 84;
    auto chip = [&](const std::wstring& t, COLORREF fill, COLORREF edge, int y) {
        int cw = TextW(dc, fChip, t) + 28;
        FillRound(cv, float(kSideX0), float(y), float(kSideX0 + cw), float(y + 36), 8.f, fill);
        RingRound(cv, float(kSideX0), float(y), float(kSideX0 + cw), float(y + 36), 8.f, 1.5f, edge);
    };
    int carY = -1, badgeY = -1;
    if (!car.empty()) carY = sy, chip(car, kCard, kLine, sy), sy += 46;
    if (!badge.empty()) badgeY = sy, chip(badge, RGB(58, 44, 22), kWarm, sy), sy += 46;
    sy += 18;
    std::vector<int> catY(cats.size());
    for (size_t i = 0; i < cats.size(); i++) {
        const Cat& k = cats[i];
        catY[i] = sy;
        float x0 = float(kSideX0), x1 = float(kSideX1), t = float(sy), b = float(sy + kCatH);
        if (k.state == L'>') {
            RingRound(cv, x0 - 4, t - 4, x1 + 4, b + 4, 16.f, 4.f, kAccent, 0.25f);   // a soft glow
            FillRound(cv, x0, t, x1, b, 12.f, kSelFill);
            RingRound(cv, x0, t, x1, b, 12.f, 2.f, kAccent);
        } else if (k.state == L'*') {
            FillRound(cv, x0, t, x1, b, 12.f, kSelFill);
            RingRound(cv, x0, t, x1, b, 12.f, 2.f, kAccent, 0.45f);
            FillRound(cv, x0 + 6, t + 14, x0 + 12, b - 14, 3.f, kAccent);
        } else {
            FillRound(cv, x0, t, x1, b, 12.f, kCard);
            RingRound(cv, x0, t, x1, b, 12.f, 1.5f, kLine);
        }
        sy += kCatH + kCatGap;
    }
    const wchar_t kChevL[] = {wchar_t(0xE76B), 0}, kChevR[] = {wchar_t(0xE76C), 0};
    int chevW = TextW(dc, fIcon, kChevL);
    struct Place { int y, valX0, chooseX0, chooseX1, trackX0; };
    std::vector<Place> place(items.size());
    for (size_t i = 0; i < items.size(); i++) {
        Item& it = items[i];
        if (it.type != I_ROW || !shown(it)) continue;
        Row& r = it.row;
        Place& p = place[i];
        int y = cy0 + it.top - off, cy = y + kTileH / 2, xr = kCX1 - 22;
        p.y = y;
        bool lit = r.sel && contentFocus;   // (a greyed row too: Apply greys out while it is the chosen one)
        if (lit) {
            RingRound(cv, float(kCX0 - 4), float(y - 4), float(kCX1 + 4), float(y + kTileH + 4), 16.f, 4.f, kAccent, 0.25f);
            FillRound(cv, float(kCX0), float(y), float(kCX1), float(y + kTileH), 12.f, kSelFill);
            RingRound(cv, float(kCX0), float(y), float(kCX1), float(y + kTileH), 12.f, 2.f, kAccent);
        } else {
            FillRound(cv, float(kCX0), float(y), float(kCX1), float(y + kTileH), 12.f, kCard);
            RingRound(cv, float(kCX0), float(y), float(kCX1), float(y + kTileH), 12.f, 1.5f, kLine);
        }
        p.valX0 = xr;
        switch (r.kind) {
        case K_SWITCH: {
            const float sw = 70.f, sh = 36.f, x1 = float(xr), x0 = x1 - sw, t = cy - sh / 2;
            if (r.on && !r.grey) FillRound(cv, x0, t, x1, t + sh, sh / 2, kAccent);
            else {
                FillRound(cv, x0, t, x1, t + sh, sh / 2, kBtnFill);
                RingRound(cv, x0, t, x1, t + sh, sh / 2, 2.f, r.grey ? kLine : kSwitchEdge);
            }
            Circle(cv, r.on ? x1 - sh / 2 : x0 + sh / 2, float(cy), 13.f, r.grey ? kGreyFg : r.on ? RGB(255, 255, 255) : kKnobOff);
            p.valX0 = int(x0);
            break;
        }
        case K_SLIDE: {
            const int tw = 210;
            float x0 = float(xr - tw), x1 = float(xr), kx = x0 + 11 + (x1 - x0 - 22) * r.frac;
            FillRound(cv, x0, cy - 4.f, x1, cy + 4.f, 4.f, kBtnFill);
            FillRound(cv, x0, cy - 4.f, kx, cy + 4.f, 4.f, r.grey ? kGreyFg : kAccent);
            if (lit) Circle(cv, kx, float(cy), 17.f, kAccent, 0.25f);
            Circle(cv, kx, float(cy), 12.f, r.grey ? kGreyFg : RGB(255, 255, 255));
            p.trackX0 = int(x0);
            size_t sp = r.inner.find(L"  ");   // "67%  1344x1482": the second part smaller, dimmer
            std::wstring a = sp == std::wstring::npos ? r.inner : r.inner.substr(0, sp), b = sp == std::wstring::npos ? L"" : Trim(r.inner.substr(sp));
            p.valX0 = int(x0) - 18 - TextW(dc, fValue, a) - (b.empty() ? 0 : 14 + TextW(dc, fExtra, b));
            break;
        }
        case K_CHOOSE: {
            int iw = TextW(dc, fValue, r.inner);
            p.chooseX1 = xr;
            p.chooseX0 = xr - (chevW + 14 + iw + 14 + chevW);
            p.valX0 = p.chooseX0;
            break;
        }
        default: break;
        }
    }

    // ---- words
    GdiFlush();
    Text(dc, fBrand, kFg, title, kSideX0 + kGhMenuIconN + 14, cy0 + 2, kSideX1, cy0 + 46, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    if (!version.empty()) Text(dc, fVer, kAccent, version, kSideX0 + kGhMenuIconN + 14, cy0 + 42, kSideX1, cy0 + 72, DT_SINGLELINE | DT_VCENTER);
    if (carY >= 0) Text(dc, fChip, kDimFg, car, kSideX0 + 14, carY, kSideX1, carY + 36, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    if (badgeY >= 0) Text(dc, fChip, RGB(255, 205, 120), badge, kSideX0 + 14, badgeY, kSideX1, badgeY + 36, DT_SINGLELINE | DT_VCENTER);
    for (size_t i = 0; i < cats.size(); i++) {
        const Cat& k = cats[i];
        int t = catY[i], b = t + kCatH;
        COLORREF c = k.state == L'>' ? RGB(255, 255, 255) : k.state == L'*' ? RGB(150, 200, 255) : kDimFg;
        wchar_t g[2] = {k.glyph, 0};
        Text(dc, fCatIcon, k.state == L' ' ? kDimFg : kAccent, g, kSideX0 + 20, t, kSideX0 + 60, b, DT_SINGLELINE | DT_VCENTER);
        Text(dc, fCat, c, k.name, kSideX0 + 64, t, kSideX1 - 40, b, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        if (k.state != L' ') Text(dc, fIcon, k.state == L'>' ? kAccent : kDimFg, kChevR, kSideX1 - 38, t, kSideX1 - 10, b, DT_SINGLELINE | DT_VCENTER);
    }
    for (size_t i = 0; i < items.size(); i++) {
        Item& it = items[i];
        if (!shown(it)) continue;
        int y = cy0 + it.top - off;
        if (it.type == I_SECT) {
            std::wstring up = it.text;
            if (!up.empty()) CharUpperBuffW(&up[0], DWORD(up.size()));
            Text(dc, fSect, RGB(170, 182, 200), up, kCX0 + 4, y + it.h - kSectH, kCX1, y + it.h - 8, DT_SINGLELINE | DT_BOTTOM | DT_END_ELLIPSIS);
            continue;
        }
        if (it.type == I_WORDS) {
            Para(dc, fBody, fBodyB, it.text, kCX0 + 4, y, contentW - 8, kRowFg, RGB(255, 255, 255), true);
            continue;
        }
        if (it.type != I_ROW) continue;
        Row& r = it.row;
        Place& p = place[i];
        int ry0 = p.y, ry1 = p.y + kTileH, xr = kCX1 - 22;
        bool lit = r.sel && contentFocus;
        int labelX1 = p.valX0 - 20;
        COLORREF valC = r.grey ? kGreyFg : lit ? RGB(255, 255, 255) : RGB(200, 208, 220);
        switch (r.kind) {
        case K_CHOOSE: {
            COLORREF chev = r.grey ? kGreyFg : lit ? kAccent : RGB(110, 122, 140);
            Text(dc, fIcon, chev, kChevL, p.chooseX0, ry0, p.chooseX0 + chevW, ry1, DT_SINGLELINE | DT_VCENTER);
            Text(dc, fValue, valC, r.inner, p.chooseX0 + chevW + 14, ry0, p.chooseX1 - chevW - 14, ry1, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
            Text(dc, fIcon, chev, kChevR, p.chooseX1 - chevW, ry0, p.chooseX1, ry1, DT_SINGLELINE | DT_VCENTER);
            if (!r.extra.empty()) {
                int ew = TextW(dc, fExtra, r.extra);
                Text(dc, fExtra, r.grey ? kGreyFg : kDimFg, r.extra, p.valX0 - 16 - ew, ry0, p.valX0 - 16, ry1, DT_SINGLELINE | DT_VCENTER);
                labelX1 = p.valX0 - 16 - ew - 20;
            }
            break;
        }
        case K_SLIDE: {
            size_t sp = r.inner.find(L"  ");
            std::wstring a = sp == std::wstring::npos ? r.inner : r.inner.substr(0, sp), b = sp == std::wstring::npos ? L"" : Trim(r.inner.substr(sp));
            int x = p.trackX0 - 18;
            if (!b.empty()) {
                int bw = TextW(dc, fExtra, b);
                Text(dc, fExtra, r.grey ? kGreyFg : kDimFg, b, x - bw, ry0, x, ry1, DT_SINGLELINE | DT_VCENTER);
                x -= bw + 14;
            }
            Text(dc, fValue, valC, a, p.valX0, ry0, x, ry1, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
            break;
        }
        case K_LINK: {
            int x1 = xr;
            Text(dc, fIcon, r.grey ? kGreyFg : lit ? kAccent : kDimFg, kChevR, x1 - chevW, ry0, x1, ry1, DT_SINGLELINE | DT_VCENTER);
            x1 -= chevW + 12;
            if (!r.extra.empty()) {
                int ew = TextW(dc, fExtra, r.extra);
                Text(dc, fExtra, r.grey ? kGreyFg : kDimFg, r.extra, x1 - ew, ry0, x1, ry1, DT_SINGLELINE | DT_VCENTER);
                x1 -= ew;
            }
            labelX1 = x1 - 20;
            break;
        }
        case K_TEXT:
            if (!r.value.empty()) {
                HFONT f = fValue;
                int lw = (std::min)(TextW(dc, fRow, r.label), contentW * 45 / 100);
                int vw = TextW(dc, f, r.value), room = contentW - 44 - lw - 28;
                if (vw > room || vw > contentW / 3) f = fExtra, vw = TextW(dc, f, r.value);
                vw = (std::min)(vw, (std::max)(room, contentW / 3));
                Text(dc, f, valC, r.value, xr - vw, ry0, xr, ry1, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS);
                labelX1 = xr - vw - 20;
            }
            break;
        default: break;
        }
        COLORREF lab = r.grey ? (lit ? RGB(140, 148, 160) : kGreyFg) : lit ? RGB(255, 255, 255) : kRowFg;
        HFONT lf = TextW(dc, fRow, r.label) > labelX1 - (kCX0 + 22) ? fRowSmall : fRow;
        Text(dc, lf, lab, r.label, kCX0 + 22, ry0, labelX1, ry1, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    const wchar_t up[] = {wchar_t(0xE70E), 0}, down[] = {wchar_t(0xE70D), 0};
    if (moreUp) Text(dc, fArrow, kDimFg, up, kCX0, cy0 - 24, kCX1, cy0, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    if (moreDown) Text(dc, fArrow, kDimFg, down, kCX0, cy1 - 2, kCX1, cy1 + 18, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    if (kFootH) {
        std::wstring hl;
        for (const std::wstring& t : hints) hl += (hl.empty() ? L"" : L"   \x2022   ") + t;
        for (size_t at; (at = hl.find(L"  -  ")) != std::wstring::npos;) hl.replace(at, 5, L"   \x2022   ");
        HFONT f = TextW(dc, fHint, hl) > w - 2 * kPad ? fHintSmall : fHint;
        Text(dc, f, RGB(150, 160, 175), hl, kPad, y1 - kFootH, w - kPad, y1, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
    }
    GdiFlush();
    const float R = 28.f;
    const int kAlpha = 240;
    for (int yy = 0; yy < h; yy++) {
        uint32_t* out = (uint32_t*)(dst + size_t(yy) * pitch);
        if (yy < y0 || yy >= y1) {
            memset(out, 0, size_t(w) * 4);
            continue;
        }
        for (int x = 0; x < w; x++) {
            int a = int(kAlpha * Cover(0.f, float(y0), float(w), float(y1), R, x, yy) + 0.5f);
            if (!a) {
                out[x] = 0;
                continue;
            }
            uint32_t p = cv.px[yy * w + x];
            uint32_t r = (p >> 16 & 0xFF) * a / 255, g = (p >> 8 & 0xFF) * a / 255, b = (p & 0xFF) * a / 255;
            out[x] = (rgba ? (r | g << 8 | b << 16) : (b | g << 8 | r << 16)) | uint32_t(a) << 24;
        }
    }
    return true;
}

// The menu text (see above) on its panel, premultiplied alpha, into dst (rows of pitch bytes, w x h). rgba: the
// swapchain is R8G8B8A8 (else B8G8R8A8) - the menu has colours now, so the order matters.
bool GhMenuDraw(const char* text, uint8_t* dst, int pitch, int w, int h, bool rgba)
{
    using namespace ghmd;
    static HDC dc;
    static HBITMAP bmp;
    static uint32_t* bits;
    static int bw, bh;
    static HFONT fTitle, fTitleSmall, fBrandRest, fRow, fRowSmall, fValue, fExtra, fBody, fBodySmall, fBodyB, fBodySmallB, fHint, fHintSmall, fIcon, fIconSmall, fBadge;
    if (!dc) {
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        SetBkMode(dc, TRANSPARENT);
        fTitle = Font(44, FW_BOLD);
        fTitleSmall = Font(36, FW_BOLD);   // a title too wide (translations, long trim titles)
        fBrandRest = Font(34, FW_SEMIBOLD);
        fRow = Font(40, FW_SEMIBOLD);
        fRowSmall = Font(33, FW_SEMIBOLD);   // a label too long for its row
        fValue = Font(38, FW_NORMAL);
        fExtra = Font(30, FW_NORMAL);   // a value's second part ("2016x2224"), a long value
        fBody = Font(32, FW_NORMAL);
        fBodySmall = Font(28, FW_NORMAL);   // words that would not leave room for the rows
        fBodyB = Font(32, FW_BOLD);
        fBodySmallB = Font(28, FW_BOLD);
        fHint = Font(28, FW_NORMAL);
        fHintSmall = Font(24, FW_NORMAL);
        fIcon = IconFont(dc, 28);
        fIconSmall = IconFont(dc, 22);
        fBadge = Font(26, FW_BOLD);
    }
    if (bw != w || bh != h) {
        if (bmp) DeleteObject(bmp);
        BITMAPINFO bi{};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(w), -LONG(h), 1, 32, BI_RGB};
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (!bmp) {
            bw = bh = 0;
            return false;
        }
        SelectObject(dc, bmp);
        bw = w, bh = h;
    }
    Canvas cv{bits, w, h};
    if (strstr(text, "\n=")) return GhMenuDrawSide(dc, cv, Wide(text), dst, pitch, rgba);   // the sidebar layout

    // ---- read the text
    std::wstring all = Wide(text);
    std::vector<std::wstring> lines;
    for (size_t p = 0;;) {
        size_t nl = all.find(L'\n', p);
        lines.push_back(all.substr(p, nl == std::wstring::npos ? std::wstring::npos : nl - p));
        if (nl == std::wstring::npos) break;
        p = nl + 1;
    }
    std::wstring title = lines.empty() ? L"" : lines[0];
    const std::wstring onW = Wide(GhTr("on")), offW = Wide(GhTr("off"));
    std::vector<Row> rows;
    std::vector<Line> body;
    std::vector<std::wstring> hints;
    const int kPadX = 30, kCardX0 = 28, kCardX1 = w - 28, kInX0 = kCardX0 + 30, kInX1 = kCardX1 - 28;
    for (size_t i = 1; i < lines.size(); i++) {
        const std::wstring& l = lines[i];
        if (!l.empty() && l[0] == L'~') {
            hints.push_back(l.substr(1));
            continue;
        }
        if (!l.empty() && l[0] == L'|') {
            if (l.size() == 1) body.push_back({B_GAP, -1, L"", 14});
            else body.push_back({B_WORDS, -1, l.substr(1), 0});   // (its height below, once the font is chosen)
            continue;
        }
        Row r;
        r.sel = !l.empty() && l[0] == L'>';
        std::wstring b = l.empty() ? l : l.substr(1);
        if (!b.empty() && b[0] == L'\a') r.grey = true, b.erase(0, 1);
        size_t tab = b.find(L'\t');
        r.label = tab == std::wstring::npos ? b : b.substr(0, tab);
        r.value = tab == std::wstring::npos ? L"" : b.substr(tab + 1);
        std::wstring v = Trim(r.value);
        size_t lt = v.find(L'<'), gt = v.rfind(L'>');
        if (v == onW || v == offW) r.kind = K_SWITCH, r.on = v == onW;
        else if (lt == 0 && gt != std::wstring::npos && gt > 0) {
            r.kind = K_CHOOSE;
            r.inner = Trim(v.substr(1, gt - 1));
            r.extra = Trim(v.substr(gt + 1));
        } else if (!v.empty() && v.back() == L'\x203A') {
            r.kind = K_LINK;
            r.extra = Trim(v.substr(0, v.size() - 1));
        }
        r.value = v;
        rows.push_back(r);
        body.push_back({B_ROW, int(rows.size()) - 1, L"", 0});
    }

    // ---- lay it out: header, the blocks (words on the panel, rows on a card), footer
    const int kHeadH = 98, kFootH = hints.empty() ? 0 : 64, kCardPad = 10, kGap = 18;
    // a row whose name and value do not fit side by side (learning mode's summary: "Sharp (half rate + frame gen)" and
    // "sharpness 85%  -  recommended  -  Enter: use") takes two lines: the value under the name (GrayHorizon 2026-12-13)
    // (pages of words only - the summary; the menu's own pages keep one line per row)
    int kTallX = 42;
    std::vector<char> tall(rows.size(), 0);
    int tallN = 0;
    bool hasWords = false;
    for (const auto& bl : body) hasWords |= bl.type == B_WORDS;
    for (size_t i = 0; i < rows.size() && hasWords; i++)
        if (rows[i].kind == K_TEXT && !rows[i].value.empty())   // (always: the headset's panel is narrower than it looks here)
            tall[i] = 1, tallN++;
    HFONT fWords = fBody;
    int fixed = 0, nRows = 0;
    for (int pass = 0; pass < 2; pass++) {   // the words in the smaller font when the rows would get too low
        fixed = kHeadH + kGap + kFootH + (kFootH ? kGap : 12), nRows = 0;
        for (size_t i = 0; i < body.size(); i++) {
            if (body[i].type == B_WORDS) {
                body[i].h = Para(dc, fWords, fWords == fBody ? fBodyB : fBodySmallB, body[i].text, 0, 0, w - 2 * (kPadX + 10), 0, 0, false) +
                            (fWords == fBody ? 12 : 8);
            }
            if (body[i].type == B_ROW) {
                nRows++;
                if (i == 0 || body[i - 1].type != B_ROW) fixed += 2 * kCardPad + (i ? 8 : 0);
            } else
                fixed += body[i].h;
        }
        if (fWords == fBodySmall || fixed + nRows * 64 + tallN * kTallX <= h) break;
        fWords = fBodySmall;
    }
    int rowH = 64;
    if (nRows && fixed + nRows * rowH + tallN * kTallX > h) {   // too low: the rows lower, the second lines too (down to 50 / 30)
        rowH = (std::max)(50, (h - fixed - tallN * kTallX) / nRows);
        if (tallN && fixed + nRows * rowH + tallN * kTallX > h) kTallX = (std::max)(30, (h - fixed - nRows * rowH) / tallN);
    }
    int panelH = (std::min)(h, fixed + nRows * rowH + tallN * kTallX);
    int y0 = (h - panelH) / 2, y1 = y0 + panelH;

    // ---- shapes
    for (int i = 0; i < w * h; i++) bits[i] = 0;
    FillRound(cv, 0.f, float(y0), float(w), float(y1), 0.f, kBg);
    Icon(cv, kPadX, y0 + (kHeadH - kGhMenuIconN) / 2 - 2);
    FillRound(cv, float(kPadX), float(y0 + kHeadH - 2), float(w - kPadX), float(y0 + kHeadH), 0.f, kLine);
    if (kFootH) {
        FillRound(cv, 0.f, float(y1 - kFootH), float(w), float(y1), 0.f, kFootBg);
        FillRound(cv, 0.f, float(y1 - kFootH), float(w), float(y1 - kFootH + 2), 0.f, kLine);
    }
    // the update badge (main page): measured here, its words drawn with the others
    std::wstring upd = Wide(GhTr(" - Update Available")), brand = L"GrayHorizon ", badge;
    bool isMain = title.compare(0, brand.size(), brand) == 0;
    if (isMain && title.size() > upd.size() && title.compare(title.size() - upd.size(), upd.size(), upd) == 0) {
        badge = Trim(upd);
        if (badge.size() > 2 && badge[0] == L'-') badge = Trim(badge.substr(1));
        title.erase(title.size() - upd.size());
    }
    int badgeW = badge.empty() ? 0 : TextW(dc, fBadge, badge) + 30 + 26, badgeH = 44;
    int badgeX1 = w - kPadX, badgeX0 = badgeX1 - badgeW, headCY = y0 + kHeadH / 2 - 2;
    if (badgeW) {
        FillRound(cv, float(badgeX0), float(headCY - badgeH / 2), float(badgeX1), float(headCY + badgeH / 2), badgeH / 2.f, RGB(58, 44, 22));
        RingRound(cv, float(badgeX0), float(headCY - badgeH / 2), float(badgeX1), float(headCY + badgeH / 2), badgeH / 2.f, 2.f, kWarm);
    }

    // where each row's value goes, in both passes
    struct Place {
        int y, valX0;
        int chooseX0, chooseX1;   // K_CHOOSE: the chevron group
    };
    std::vector<Place> place(rows.size());
    const wchar_t kChevL[] = {wchar_t(0xE76B), 0}, kChevR[] = {wchar_t(0xE76C), 0};
    int chevW = TextW(dc, fIcon, kChevL);
    {
        int y = y0 + kHeadH + kGap;
        for (size_t i = 0; i < body.size(); i++) {
            Line& b = body[i];
            if (b.type != B_ROW) {
                y += b.h;
                continue;
            }
            bool first = i == 0 || body[i - 1].type != B_ROW, last = i + 1 == body.size() || body[i + 1].type != B_ROW;
            if (first) {
                if (i) y += 8;
                // the card: from here to its last row
                int n = 0, nt = 0;
                for (size_t k = i; k < body.size() && body[k].type == B_ROW; k++) n++, nt += tall[body[k].row];
                int cy1 = y + 2 * kCardPad + n * rowH + nt * kTallX;
                FillRound(cv, float(kCardX0), float(y), float(kCardX1), float(cy1), 20.f, kCard);
                RingRound(cv, float(kCardX0), float(y), float(kCardX1), float(cy1), 20.f, 2.f, kLine);
                y += kCardPad;
            }
            Row& r = rows[b.row];
            Place& p = place[b.row];
            p.y = y;
            int cy = y + rowH / 2, rH = rowH + (tall[b.row] ? kTallX : 0);
            if (r.sel) {
                FillRound(cv, float(kCardX0 + 8), float(y + 3), float(kCardX1 - 8), float(y + rH - 3), 12.f, kSelFill);   // (a greyed row too)
                RingRound(cv, float(kCardX0 + 8), float(y + 3), float(kCardX1 - 8), float(y + rH - 3), 12.f, 2.f, kAccent, 0.55f);
                FillRound(cv, float(kCardX0 + 14), float(y + 15), float(kCardX0 + 20), float(y + rH - 15), 3.f, kAccent);
            } else if (!last && !rows[body[i + 1].row].sel)   // a line between rows (none beside the chosen one)
                FillRound(cv, float(kInX0), float(y + rH - 1), float(kInX1), float(y + rH + 1), 0.f, kLine, 0.7f);
            // the value's shapes, right-aligned at kInX1
            p.valX0 = kInX1;
            switch (r.kind) {
            case K_SWITCH: {
                const float sw = 76.f, sh = 40.f, x1 = float(kInX1), x0 = x1 - sw, t = cy - sh / 2;
                if (r.on && !r.grey) FillRound(cv, x0, t, x1, t + sh, sh / 2, kAccent);
                else {
                    FillRound(cv, x0, t, x1, t + sh, sh / 2, kBtnFill);
                    RingRound(cv, x0, t, x1, t + sh, sh / 2, 2.f, r.grey ? kLine : kSwitchEdge);
                }
                Circle(cv, r.on ? x1 - sh / 2 : x0 + sh / 2, float(cy), 14.f, r.grey ? kGreyFg : r.on ? RGB(255, 255, 255) : kKnobOff);
                p.valX0 = int(x0);
                break;
            }
            case K_CHOOSE: {
                int iw = TextW(dc, fValue, r.inner);
                int gw = chevW + 16 + iw + 16 + chevW, pad = 18;
                p.chooseX1 = kInX1 - (r.sel ? pad : 0);
                p.chooseX0 = p.chooseX1 - gw;
                if (r.sel && !r.grey) {
                    float t = float(y + 9), bt = float(y + rowH - 9);
                    FillRound(cv, float(p.chooseX0 - pad), t, float(kInX1), bt, 10.f, RGB(19, 37, 60));
                    RingRound(cv, float(p.chooseX0 - pad), t, float(kInX1), bt, 10.f, 2.f, kAccent);
                }
                p.valX0 = p.chooseX0 - (r.sel ? pad : 0);
                break;
            }
            default: break;
            }
            y += rH;
            if (last) y += kCardPad;
        }
    }

    // ---- words (GDI, over the shapes)
    GdiFlush();
    // the header: the mark, then "GrayHorizon" and the rest of the title in the accent (main page), or the page's title
    {
        int tx = kPadX + kGhMenuIconN + 18, tx1 = (badgeW ? badgeX0 - 20 : w - kPadX);
        int ty0 = y0 + 8, ty1 = y0 + kHeadH - 12;
        if (isMain) {
            std::wstring b = Trim(brand), rest = Trim(title.substr(brand.size()));
            int bw2 = TextW(dc, fTitle, b);
            Text(dc, fTitle, kFg, b, tx, ty0, tx1, ty1, DT_SINGLELINE | DT_VCENTER);
            Text(dc, fBrandRest, kAccent, rest, tx + bw2 + 16, ty0 + 3, tx1, ty1 + 3, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        } else {
            HFONT f = TextW(dc, fTitle, title) > tx1 - tx ? fTitleSmall : fTitle;
            Text(dc, f, kFg, title, tx, ty0, tx1, ty1, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
        }
        if (badgeW) {
            const wchar_t down[] = {wchar_t(0xE896), 0};
            Text(dc, fIconSmall, kWarm, down, badgeX0 + 16, headCY - badgeH / 2, badgeX0 + 44, headCY + badgeH / 2, DT_SINGLELINE | DT_VCENTER);
            Text(dc, fBadge, RGB(255, 205, 120), badge, badgeX0 + 44, headCY - badgeH / 2, badgeX1 - 12, headCY + badgeH / 2, DT_SINGLELINE | DT_VCENTER);
        }
    }
    {
        int y = y0 + kHeadH + kGap;
        for (size_t i = 0; i < body.size(); i++) {
            Line& b = body[i];
            if (b.type == B_WORDS)
                Para(dc, fWords, fWords == fBody ? fBodyB : fBodySmallB, b.text, kPadX + 10, y, w - 2 * (kPadX + 10), kRowFg, RGB(255, 255, 255), true);
            if (b.type != B_ROW) {
                y += b.h;
                continue;
            }
            Row& r = rows[b.row];
            Place& p = place[b.row];
            int ry0 = p.y, ry1 = p.y + rowH;
            int labelX1 = p.valX0 - 24;
            COLORREF lab = r.grey ? (r.sel ? RGB(140, 148, 160) : kGreyFg) : r.sel ? RGB(255, 255, 255) : kRowFg;
            switch (r.kind) {
            case K_CHOOSE: {
                COLORREF chev = r.grey ? kGreyFg : r.sel ? kAccent : RGB(110, 122, 140);
                Text(dc, fIcon, chev, kChevL, p.chooseX0, ry0, p.chooseX0 + chevW, ry1, DT_SINGLELINE | DT_VCENTER);
                Text(dc, fValue, r.grey ? kGreyFg : r.sel ? RGB(255, 255, 255) : RGB(200, 208, 220), r.inner, p.chooseX0 + chevW + 16, ry0,
                     p.chooseX1 - chevW - 16, ry1, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
                Text(dc, fIcon, chev, kChevR, p.chooseX1 - chevW, ry0, p.chooseX1, ry1, DT_SINGLELINE | DT_VCENTER);
                if (!r.extra.empty()) {
                    int ew = TextW(dc, fExtra, r.extra);
                    Text(dc, fExtra, r.grey ? kGreyFg : kDimFg, r.extra, p.valX0 - 18 - ew, ry0, p.valX0 - 18, ry1, DT_SINGLELINE | DT_VCENTER);
                    labelX1 = p.valX0 - 18 - ew - 24;
                }
                break;
            }
            case K_LINK: {
                int x1 = kInX1;
                Text(dc, fIcon, r.grey ? kGreyFg : r.sel ? kAccent : kDimFg, kChevR, x1 - chevW, ry0, x1, ry1, DT_SINGLELINE | DT_VCENTER);
                x1 -= chevW + 14;
                if (!r.extra.empty()) {
                    int ew = TextW(dc, fExtra, r.extra);
                    Text(dc, fExtra, r.grey ? kGreyFg : r.sel ? RGB(220, 228, 238) : kDimFg, r.extra, x1 - ew, ry0, x1, ry1, DT_SINGLELINE | DT_VCENTER);
                    x1 -= ew;
                }
                labelX1 = x1 - 24;
                break;
            }
            case K_TEXT:
                if (!r.value.empty() && tall[b.row]) {   // two lines: the value under the name, in full
                    // "left\vright": the second part right-aligned on the same line (2026-12-16, the summary: the size and
                    // render scale on the left, "recommended  -  in use" on the right - a third line did not fit the panel)
                    size_t vt = r.value.find(L'\v');
                    std::wstring left = Trim(r.value.substr(0, vt)), right = vt == std::wstring::npos ? L"" : Trim(r.value.substr(vt + 1));
                    COLORREF fg = r.grey ? kGreyFg : r.sel ? RGB(220, 228, 238) : RGB(170, 180, 194);
                    int x1 = kInX1;
                    if (!right.empty()) {
                        int rw = TextW(dc, fExtra, right);
                        Text(dc, fExtra, fg, right, x1 - rw, ry1 - 6, x1, ry1 + kTallX - 4, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
                        x1 -= rw + 24;
                    }
                    Text(dc, fExtra, fg, left, kInX0 + (r.sel ? 4 : 0), ry1 - 6, x1, ry1 + kTallX - 4, DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);
                } else if (!r.value.empty()) {
                    // a long value (learning mode's results...) in the smaller font, and never more than ~60% of the row
                    HFONT f = fValue;
                    int lw = (std::min)(TextW(dc, fRow, r.label), (kInX1 - kInX0) * 45 / 100);
                    int vw = TextW(dc, f, r.value), room = kInX1 - kInX0 - lw - 32;
                    if (vw > room || vw > (kInX1 - kInX0) / 3) f = fExtra, vw = TextW(dc, f, r.value);
                    if (vw > room)   // the label goes to its smaller font first (learning mode's results)
                        room = kInX1 - kInX0 - (std::min)(TextW(dc, fRowSmall, r.label), (kInX1 - kInX0) * 45 / 100) - 32;
                    vw = (std::min)(vw, room);
                    Text(dc, f, r.grey ? kGreyFg : r.sel ? RGB(255, 255, 255) : RGB(188, 196, 208), r.value, kInX1 - vw, ry0, kInX1, ry1,
                         DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS);
                    labelX1 = kInX1 - vw - 24;
                }
                break;
            default: break;
            }
            int lx0 = kInX0 + (r.sel ? 4 : 0);
            HFONT lf = TextW(dc, fRow, r.label) > labelX1 - lx0 ? fRowSmall : fRow;
            Text(dc, lf, lab, r.label, lx0, ry0 + (tall[b.row] ? 2 : 0), labelX1, ry1 - (tall[b.row] ? 6 : 0), DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOCLIP);
        }
    }
    if (kFootH) {   // the hints, " - " between them as dots
        std::wstring hl;
        for (const std::wstring& s : hints) hl += (hl.empty() ? L"" : L"   \x2022   ") + s;
        for (size_t at; (at = hl.find(L"  -  ")) != std::wstring::npos;) hl.replace(at, 5, L"   \x2022   ");
        HFONT f = TextW(dc, fHint, hl) > w - 2 * kPadX ? fHintSmall : fHint;
        Text(dc, f, RGB(150, 160, 175), hl, kPadX, y1 - kFootH, w - kPadX, y1, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
    }
    GdiFlush();

    // ---- out: the panel's rounded shape, premultiplied, in the swapchain's channel order
    const float R = 28.f;
    const int kAlpha = 240;
    for (int yy = 0; yy < h; yy++) {
        uint32_t* out = (uint32_t*)(dst + size_t(yy) * pitch);
        if (yy < y0 || yy >= y1) {
            memset(out, 0, size_t(w) * 4);
            continue;
        }
        for (int x = 0; x < w; x++) {
            float k = Cover(0.f, float(y0), float(w), float(y1), R, x, yy);
            int a = int(kAlpha * k + 0.5f);
            if (!a) {
                out[x] = 0;
                continue;
            }
            uint32_t p = bits[yy * w + x];
            uint32_t r = (p >> 16 & 0xFF) * a / 255, g = (p >> 8 & 0xFF) * a / 255, b = (p & 0xFF) * a / 255;
            out[x] = (rgba ? (r | g << 8 | b << 16) : (b | g << 8 | r << 16)) | uint32_t(a) << 24;
        }
    }
    return true;
}
