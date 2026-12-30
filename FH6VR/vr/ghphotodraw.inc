// ghphotodraw.inc - the 3D photo browser's panel (2026-12-11, GrayHorizon: "date/time and game and a thumbnail in a browser you
// could just scroll through like inside the view menu"). Drawn on the photo viewer's own thread (ghphoto.inc) into the
// menu's panel picture - the menu's swapchain and place, the menu's look (ghmenudraw.inc: include that first) - so it
// takes no swapchain of its own (SteamVR's limit).
//
// A grid of kCols x kRows cards, newest first: each a thumbnail (the left eye, its middle), the game as a badge and
// when it was taken (the user's own date and time format). The chosen card is lit; the grid scrolls a row at a time.
// MakeThumb and When only need WIC and Windows, so menupreview-style tests can draw the panel from real photos.

namespace ghpb {

constexpr int kCols = 4, kRows = 3, kThumbW = 296, kThumbH = 172;

struct Card {
    const uint32_t* thumb = nullptr;   // kThumbW x kThumbH, 0x00RRGGBB (nullptr: not made yet)
    std::wstring game, when;
};

// "FH6 2026-12-11 18-28-53 SBS" (also "... 10-47-39.779 burst 12 SBS"): the game, and when in the user's format
std::wstring When(const std::wstring& name, std::wstring* game)
{
    wchar_t g[16] = L"";
    SYSTEMTIME st{};
    int y, mo, d, h, mi, s;
    if (swscanf_s(name.c_str(), L"%15s %d-%d-%d %d-%d-%d", g, 16, &y, &mo, &d, &h, &mi, &s) != 7) {
        if (game) *game = L"";
        return name;
    }
    if (game) *game = g;
    st.wYear = WORD(y), st.wMonth = WORD(mo), st.wDay = WORD(d), st.wHour = WORD(h), st.wMinute = WORD(mi), st.wSecond = WORD(s);
    SYSTEMTIME now;
    GetLocalTime(&now);
    wchar_t ds[64] = L"", ts[64] = L"";
    GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, 0, &st, now.wYear == st.wYear ? L"MMM d" : L"MMM d, yyyy", ds, 64, nullptr);
    GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st, nullptr, ts, 64);
    return std::wstring(ds) + L", " + ts;
}

// The left eye's middle, kThumbW x kThumbH. The JPEG is decoded at 1/8 (or 1/4, 1/2) size where WIC can (it scales
// while decoding: a few ms instead of ~100).
bool MakeThumb(IWICImagingFactory* f, const wchar_t* path, std::vector<uint32_t>& out)
{
    bool ok = false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICBitmapSourceTransform* tr = nullptr;
    IWICBitmapScaler* sc = nullptr;
    IWICFormatConverter* cv = nullptr;
    UINT W = 0, H = 0, tw = 0, th = 0;
    std::vector<uint32_t> px;   // BGRA as read = 0xAARRGGBB little-endian words
    if (SUCCEEDED(f->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&W, &H)) && W >= 64 && H >= 32) {
        for (UINT div : {8u, 4u, 2u, 1u}) {   // the smallest decode with the left half at least as wide as the thumbnail
            tw = W / div, th = H / div;
            if (tw / 2 >= UINT(kThumbW) || div == 1) break;
        }
        if (SUCCEEDED(fr->QueryInterface(IID_PPV_ARGS(&tr))) && tr) {
            UINT cw = tw, ch = th;
            WICPixelFormatGUID pf = GUID_WICPixelFormat32bppBGRA;
            if (SUCCEEDED(tr->GetClosestSize(&cw, &ch)) && SUCCEEDED(tr->GetClosestPixelFormat(&pf)) && IsEqualGUID(pf, GUID_WICPixelFormat32bppBGRA) &&
                cw >= 16 && ch >= 16) {
                px.resize(size_t(cw) * ch);
                if (SUCCEEDED(tr->CopyPixels(nullptr, cw, ch, &pf, WICBitmapTransformRotate0, cw * 4, cw * ch * 4, (BYTE*)px.data())))
                    tw = cw, th = ch, ok = true;
            }
        }
        if (!ok && SUCCEEDED(f->CreateBitmapScaler(&sc)) && SUCCEEDED(sc->Initialize(fr, tw, th, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(f->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(sc, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            px.resize(size_t(tw) * th);
            ok = SUCCEEDED(cv->CopyPixels(nullptr, tw * 4, tw * th * 4, (BYTE*)px.data()));
        }
    }
    if (cv) cv->Release();
    if (sc) sc->Release();
    if (tr) tr->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (!ok) return false;
    // the left half's middle (a little above: the horizon), at the thumbnail's shape
    float hw = float(tw / 2), cw = hw, ch = hw * kThumbH / kThumbW;
    if (ch > float(th)) ch = float(th), cw = ch * kThumbW / kThumbH;
    float x0 = (hw - cw) * 0.5f, y0 = (float(th) - ch) * 0.45f;
    out.assign(size_t(kThumbW) * kThumbH, 0);
    float sx = cw / kThumbW, sy = ch / kThumbH;   // source pixels per thumbnail pixel (>= 1: a box average)
    for (int y = 0; y < kThumbH; y++)
        for (int x = 0; x < kThumbW; x++) {
            float fx0 = x0 + x * sx, fy0 = y0 + y * sy;
            int ix0 = int(fx0), iy0 = int(fy0), ix1 = (std::max)(ix0 + 1, int(fx0 + sx)), iy1 = (std::max)(iy0 + 1, int(fy0 + sy));
            ix1 = (std::min)(ix1, int(tw / 2)), iy1 = (std::min)(iy1, int(th));
            uint32_t r = 0, g = 0, b = 0, n = 0;
            for (int yy = iy0; yy < iy1; yy++)
                for (int xx = ix0; xx < ix1; xx++) {
                    uint32_t p = px[size_t(yy) * tw + xx];
                    r += p >> 16 & 255, g += p >> 8 & 255, b += p & 255, n++;
                }
            if (n) out[size_t(y) * kThumbW + x] = (r / n) << 16 | (g / n) << 8 | (b / n);
        }
    return true;
}

// The panel: cards[0..count) (only those in view are looked at), sel the chosen one, top the first row shown. listing:
// still looking for the photos. Premultiplied alpha into dst (rows of pitch bytes, w x h), as GhMenuDraw.
bool Draw(const Card* cards, int count, int sel, int top, bool listing, uint8_t* dst, int pitch, int w, int h, bool rgba)
{
    using namespace ghmd;
    static HDC dc;
    static HBITMAP bmp;
    static uint32_t* bits;
    static int bw, bh;
    static HFONT fTitle, fCount, fGame, fWhen, fWhenSmall, fHint, fHintSmall, fArrow, fEmpty, fEmptySmall;
    if (!dc) {
        dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        SetBkMode(dc, TRANSPARENT);
        fTitle = Font(40, FW_BOLD);
        fCount = Font(28, FW_SEMIBOLD);
        fGame = Font(22, FW_BOLD);
        fWhen = Font(27, FW_SEMIBOLD);
        fWhenSmall = Font(23, FW_SEMIBOLD);   // a date too wide for its card ("Dec 11, 10:47 AM")
        fHint = Font(27, FW_NORMAL);
        fHintSmall = Font(23, FW_NORMAL);
        fArrow = IconFont(dc, 22);
        fEmpty = Font(32, FW_SEMIBOLD);
        fEmptySmall = Font(27, FW_NORMAL);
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
    const uint32_t bg = uint32_t(GetRValue(kBg)) << 16 | uint32_t(GetGValue(kBg)) << 8 | GetBValue(kBg);   // (the DIB is 0x00RRGGBB)
    for (int i = 0; i < w * h; i++) bits[i] = bg;
    const int kPad = 28, kHeadH = 92, kFootH = 64;
    // header: the icon, "3D photos", "5 of 12"
    Icon(cv, kPad, (kHeadH - kGhMenuIconN) / 2 + 2);
    GdiFlush();
    Text(dc, fTitle, kFg, Wide(GhTr("3D screenshots")), kPad + kGhMenuIconN + 18, 0, w / 2 + 100, kHeadH, DT_SINGLELINE | DT_VCENTER);
    if (count > 0) {
        wchar_t c[64];
        swprintf_s(c, Wide(GhTr("%d of %d")).c_str(), sel + 1, count);
        Text(dc, fCount, kDimFg, c, w / 2, 0, w - kPad, kHeadH, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    }
    GdiFlush();
    FillRound(cv, float(kPad), float(kHeadH), float(w - kPad), float(kHeadH + 2), 0.f, kLine);
    // the grid
    const int gx0 = kPad, gy0 = kHeadH + 12, cellW = (w - 2 * kPad) / kCols, cellH = (h - kFootH - 8 - gy0) / kRows;
    struct Words { std::wstring game, when; int x0, y0, x1, y1; bool lit; };
    std::vector<Words> words;
    if (count <= 0) {
        GdiFlush();
        Text(dc, fEmpty, kFg, Wide(GhTr(listing ? "Looking for 3D screenshots..." : "No 3D screenshots yet")), kPad, gy0 + 120, w - kPad, gy0 + 180,
             DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        if (!listing)
            Text(dc, fEmptySmall, kDimFg, Wide(GhTr("Take one with the screenshot key, or with Take a 3D screenshot on this page.")), kPad + 40,
                 gy0 + 190, w - kPad - 40, gy0 + 320, DT_CENTER | DT_WORDBREAK);
    }
    for (int r = 0; r < kRows; r++)
        for (int c = 0; c < kCols; c++) {
            int i = (top + r) * kCols + c;
            if (i < 0 || i >= count) continue;
            const Card& k = cards[i];
            bool lit = i == sel;
            float x0 = float(gx0 + c * cellW + 6), y0 = float(gy0 + r * cellH + 4), x1 = x0 + cellW - 12, y1 = y0 + cellH - 8;
            FillRound(cv, x0, y0, x1, y1, 16.f, lit ? kSelFill : kCard);
            if (lit) RingRound(cv, x0, y0, x1, y1, 16.f, 4.f, kAccent);
            // the thumbnail, rounded corners
            float tx0 = x0 + (x1 - x0 - kThumbW) * 0.5f, ty0 = y0 + 9.f;
            int itx = int(tx0), ity = int(ty0);
            for (int y = 0; y < kThumbH; y++)
                for (int x = 0; x < kThumbW; x++) {
                    int px = itx + x, py = ity + y;
                    if (px < 0 || py < 0 || px >= w || py >= h) continue;
                    float a = Cover(float(itx), float(ity), float(itx + kThumbW), float(ity + kThumbH), 10.f, px, py);
                    if (a <= 0.f) continue;
                    uint32_t s = k.thumb ? k.thumb[size_t(y) * kThumbW + x] : 0;
                    cv.px[py * w + px] = Mix(cv.px[py * w + px], k.thumb ? RGB(s >> 16 & 255, s >> 8 & 255, s & 255) : kBtnFill, a);
                }
            // the game's badge and when, under it
            int cy0 = ity + kThumbH + 8, cy1 = int(y1) - 6;
            words.push_back({k.game, k.when, int(x0) + 14, cy0, int(x1) - 12, cy1, lit});
        }
    // the badges' pills need the words' widths: shapes first, then all the words
    GdiFlush();
    for (Words& t : words) {
        int gw = t.game.empty() ? 0 : TextW(dc, fGame, t.game) + 18;
        if (gw) FillRound(cv, float(t.x0), float(t.y0 + 6), float(t.x0 + gw), float(t.y1 - 6), 8.f, t.lit ? kAccent : kBtnFill);
    }
    GdiFlush();
    for (Words& t : words) {
        int gw = t.game.empty() ? 0 : TextW(dc, fGame, t.game) + 18;
        if (gw) Text(dc, fGame, t.lit ? RGB(255, 255, 255) : kRowFg, t.game, t.x0, t.y0 + 6, t.x0 + gw, t.y1 - 6, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        int wx0 = t.x0 + gw + (gw ? 12 : 0);
        Text(dc, TextW(dc, fWhen, t.when) > t.x1 - wx0 ? fWhenSmall : fWhen, t.lit ? RGB(255, 255, 255) : kRowFg, t.when, wx0, t.y0, t.x1, t.y1,
             DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    }
    // more above / below
    int rows = (count + kCols - 1) / kCols;
    const wchar_t up[] = {wchar_t(0xE70E), 0}, down[] = {wchar_t(0xE70D), 0};
    if (top > 0) Text(dc, fArrow, kDimFg, up, w / 2 - 40, kHeadH - 4, w / 2 + 40, gy0 + 2, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    if (top + kRows < rows) Text(dc, fArrow, kDimFg, down, w / 2 - 40, h - kFootH - 14, w / 2 + 40, h - kFootH + 4, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    // the footer
    GdiFlush();
    FillRound(cv, 0.f, float(h - kFootH), float(w), float(h), 0.f, kFootBg);
    GdiFlush();
    std::wstring hl = Wide(GhTr("Arrows: choose")) + L"   \x2022   " + Wide(GhTr("Enter: view in 3D")) + L"   \x2022   " + Wide(GhTr("Back: close"));
    HFONT hf = TextW(dc, fHint, hl) > w - 2 * kPad ? fHintSmall : fHint;
    Text(dc, hf, RGB(150, 160, 175), hl, kPad, h - kFootH, w - kPad, h, DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
    GdiFlush();
    // out: the panel's rounded shape, premultiplied (as GhMenuDrawSide)
    const float R = 28.f;
    const int kAlpha = 240;
    for (int yy = 0; yy < h; yy++) {
        uint32_t* o = (uint32_t*)(dst + size_t(yy) * pitch);
        for (int x = 0; x < w; x++) {
            int a = int(kAlpha * Cover(0.f, 0.f, float(w), float(h), R, x, yy) + 0.5f);
            if (!a) {
                o[x] = 0;
                continue;
            }
            uint32_t p = cv.px[yy * w + x];
            uint32_t r = (p >> 16 & 0xFF) * a / 255, g = (p >> 8 & 0xFF) * a / 255, b = (p & 0xFF) * a / 255;
            o[x] = (rgba ? (r | g << 8 | b << 16) : (b | g << 8 | r << 16)) | uint32_t(a) << 24;
        }
    }
    return true;
}

}   // namespace ghpb
