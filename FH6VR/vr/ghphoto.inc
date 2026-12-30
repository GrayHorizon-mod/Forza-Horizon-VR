// ghphoto.inc - the 3D photo viewer (2026-12-11, GrayHorizon: "the in-headset frozen moment viewer"). Included by xrhook.cpp
// after the menu's layer code (MakeSwap, SwapRetire, the toast swapchain).
//
// The menu's View > "3D photos" opens the browser (ghphotodraw.inc: thumbnails with game and time, on the menu's own
// panel); Enter on one shows it (Back: the browser again). A photo: the side-by-side screenshot (Pictures\GrayHorizon, "... SBS.jpg") that
// carries the straightened pair's numbers (ghshot.inc PairMeta, in the JPEG comment) fills the view as it was seen: each
// eye's half goes to that eye alone as a quad 10 m out, as big as the picture's own view, fixed in the play space where
// the head pointed when it opened (its height and tilt as taken). Looking around looks around the moment; the game is
// not shown (only the messages). Left / right: the photo before / after; Back or Enter: the browser; the menu button
// closes all of it.
//
// A worker thread lists the photos (newest first, only those with the numbers - older shots have none) and decodes one
// at a time straight into upload buffers; the render thread copies those into ONE swapchain, both eyes side by side
// (SteamVR allows only a few swapchains; made once per photo size, and on SteamVR given back when the viewer closes so a
// live resize has its room) inside the list it sends anyway (Record / Release, next to MenuRecord), and EndXrFrame shows Layers() in place of
// the game's picture.

#include "ghphotodraw.inc"   // the browser's panel (ghpb)

namespace photo {

struct Meta { float l, r, u, d, ipd; XrQuaternionf q; };
struct Loaded {
    UINT w = 0, h = 0, pitch = 0;   // one eye
    ID3D12Resource* up[2] = {};
    Meta m{};
};

// the menu thread's side (XrPhoto*)
volatile bool g_active;     // the viewer is up
volatile LONG g_mode;       // 0 the browser (the menu's panel), 1 a photo in 3D
volatile LONG g_sel;        // the chosen photo: the browser's lit card, the photo shown
volatile LONG g_top;        // the browser's first row in view
volatile LONG g_count;      // the photos listed (the worker)
volatile LONG g_reopen;     // list again (each open: new shots show up)
volatile LONG g_dirty;      // the browser's panel to draw again
volatile LONG g_delReq = -1;   // a photo to delete (its index; Enter twice on a photo): to the Recycle Bin
HANDLE g_wake;              // auto-reset: the worker has something to do

// worker -> render thread
SRWLOCK g_lk = SRWLOCK_INIT;
Loaded* g_ready;
std::vector<uint8_t> g_panel;   // the browser's panel: kMenuPitch x kMenuH, premultiplied, the menu's channel order
bool g_panelHave;

// the render thread's side
Swap g_sw;                  // both eyes: the left in the left half
UINT g_swW, g_swH;          // one eye
bool g_inFrame;
bool g_shown;               // the swapchains hold the photo to show
bool g_failed;              // no swapchains could be made (told once per open)
Meta g_m;
bool g_wantAnchor, g_haveAnchor;
XrQuaternionf g_R;          // the photo's direction in the play space
XrVector3f g_eye[2];        // where each eye was when it opened
struct OldUp { ID3D12Resource* r; int ticks; };
std::vector<OldUp> g_old;   // upload buffers already copied from: released a few frames later

bool ParseMeta(const char* s, Meta* m)
{
    return s && sscanf_s(s, "GrayHorizon3D v1 tan %f %f %f %f ipd %f q %f %f %f %f", &m->l, &m->r, &m->u, &m->d, &m->ipd, &m->q.x,
                         &m->q.y, &m->q.z, &m->q.w) == 9 && m->r > m->l && m->u > m->d;
}

// The JPEG comment (header only, the picture is not decoded)
bool ReadMeta(IWICImagingFactory* f, const wchar_t* path, Meta* m)
{
    bool ok = false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICMetadataQueryReader* qr = nullptr;
    if (SUCCEEDED(f->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetMetadataQueryReader(&qr))) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(qr->GetMetadataByName(L"/com/TextEntry", &v)) && v.vt == VT_LPSTR) ok = ParseMeta(v.pszVal, m);
        PropVariantClear(&v);
    }
    if (qr) qr->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    return ok;
}

void FreeLoaded(Loaded* l)
{
    if (!l) return;
    for (auto& u : l->up)
        if (u) u->Release();
    delete l;
}

// The whole photo, each half into an upload buffer of its own (rows 256-byte aligned for CopyTextureRegion), in the
// swapchain's channel order.
Loaded* Decode(IWICImagingFactory* f, const wchar_t* path, const Meta& m)
{
    Loaded* l = new Loaded;
    l->m = m;
    bool ok = false;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* fr = nullptr;
    IWICFormatConverter* cv = nullptr;
    bool rgba = g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM;
    UINT w = 0, h = 0;
    if (SUCCEEDED(f->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&w, &h)) && w >= 128 && h >= 64 && w / 2 <= 16384 && h <= 16384 &&
        SUCCEEDED(f->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(fr, rgba ? GUID_WICPixelFormat32bppRGBA : GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                 WICBitmapPaletteTypeCustom))) {
        l->w = w / 2, l->h = h;
        l->pitch = (l->w * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = UINT64(l->pitch) * l->h;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ok = true;
        for (int e = 0; e < 2 && ok; e++) {
            void* p = nullptr;
            D3D12_RANGE none{0, 0};
            ok = SUCCEEDED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                          IID_PPV_ARGS(&l->up[e]))) &&
                 SUCCEEDED(l->up[e]->Map(0, &none, &p)) && p;
            if (!ok) break;
            WICRect rc{INT(e * l->w), 0, INT(l->w), INT(l->h)};
            ok = SUCCEEDED(cv->CopyPixels(&rc, l->pitch, l->pitch * l->h, static_cast<BYTE*>(p)));
            l->up[e]->Unmap(0, nullptr);
        }
    }
    if (cv) cv->Release();
    if (fr) fr->Release();
    if (dec) dec->Release();
    if (!ok) FreeLoaded(l), l = nullptr;
    return l;
}

struct Entry {
    std::wstring path, name;
    FILETIME t;
    Meta m;
    std::wstring game, when;       // for the browser's card
    std::vector<uint32_t> thumb;   // made when its row comes into view (ghpb::MakeThumb)
    bool tried = false;
};

// the browser's panel, drawn again (worker): into g_panel, then the menu is told to take it (its version)
void PostPanel(const std::vector<Entry>& list, bool listing)
{
    static std::vector<ghpb::Card> cards;
    static std::vector<uint8_t> px;
    cards.resize(list.size());
    for (size_t i = 0; i < list.size(); i++)
        cards[i] = {list[i].thumb.empty() ? nullptr : list[i].thumb.data(), list[i].game, list[i].when};
    px.resize(size_t(kMenuPitch) * kMenuH);
    bool rgba = g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM;
    if (!ghpb::Draw(cards.data(), int(cards.size()), int(g_sel), int(g_top), listing, px.data(), int(kMenuPitch), int(kMenuW), int(kMenuH), rgba))
        return;
    AcquireSRWLockExclusive(&g_lk);
    g_panel.swap(px);
    g_panelHave = true;
    ReleaseSRWLockExclusive(&g_lk);
    AcquireSRWLockExclusive(&g_menuLock);   // (MenuRecord draws the menu again: MenuDraw takes the panel)
    g_menuVer++;
    ReleaseSRWLockExclusive(&g_menuLock);
}

// The viewer's own thread, for the whole game once it was first opened: woken by Kick, it does the next thing to do
// until there is none - list the photos, load the photo to show, draw the panel again, one thumbnail at a time.
DWORD WINAPI Worker(void*)
{
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IWICImagingFactory* f = nullptr;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    std::vector<Entry> list;
    int loaded = -1;   // the photo in 3D now (its index)
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        while (f && g_active) {
            if (InterlockedExchange(&g_reopen, 0)) {   // list the photos again (new shots show up), the newest lit
                ULONGLONG t0 = GetTickCount64();
                list.clear();
                InterlockedExchange(&g_count, 0);
                PostPanel(list, true);
                wchar_t dir[MAX_PATH], pat[MAX_PATH];
                shot::PicturesDir(dir);
                swprintf_s(pat, L"%s\\* SBS.jpg", dir);
                WIN32_FIND_DATAW fd;
                HANDLE h = FindFirstFileW(pat, &fd);
                int seen = 0;
                if (h != INVALID_HANDLE_VALUE) {
                    do {
                        Entry e;
                        e.path = std::wstring(dir) + L"\\" + fd.cFileName;
                        e.name = fd.cFileName;
                        e.name.resize(e.name.size() - 4);   // (no ".jpg")
                        e.t = fd.ftLastWriteTime;
                        seen++;
                        if (ReadMeta(f, e.path.c_str(), &e.m)) {
                            e.when = ghpb::When(e.name, &e.game);
                            list.push_back(std::move(e));
                        }
                    } while (FindNextFileW(h, &fd));
                    FindClose(h);
                }
                std::sort(list.begin(), list.end(), [](const Entry& a, const Entry& b) { return CompareFileTime(&a.t, &b.t) > 0; });
                Log("3D photos: %d of %d side-by-side shot(s) in %ls can be shown (%llu ms)", int(list.size()), seen, dir, GetTickCount64() - t0);
                loaded = -1;
                InterlockedExchange(&g_count, LONG(list.size()));
                InterlockedExchange(&g_dirty, 1);
                continue;
            }
            LONG del = InterlockedExchange(&g_delReq, -1);
            if (del >= 0 && del < LONG(list.size())) {   // to the Recycle Bin (it can be got back), then the next older one
                std::wstring from = list[del].path;
                from.push_back(L'\0');   // (double-null-terminated)
                SHFILEOPSTRUCTW op{};
                op.wFunc = FO_DELETE;
                op.pFrom = from.c_str();
                op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
                int r = SHFileOperationW(&op);
                bool gone = r == 0 && !op.fAnyOperationsAborted && GetFileAttributesW(list[del].path.c_str()) == INVALID_FILE_ATTRIBUTES;
                Log("3D photos: delete %ls - %s (%d)", list[del].name.c_str(), gone ? "in the Recycle Bin" : "FAILED", r);
                if (gone) {
                    list.erase(list.begin() + del);
                    int n = int(list.size());
                    InterlockedExchange(&g_count, LONG(n));
                    loaded = -1;   // (the one now at this place is loaded)
                    if (!n) {
                        g_mode = 0, g_sel = 0, g_top = 0;
                    } else {
                        int s = int(g_sel) >= n ? n - 1 : int(g_sel);
                        int row = s / ghpb::kCols, top = int(g_top);
                        if (row < top) top = row;
                        if (row > top + ghpb::kRows - 1) top = row - ghpb::kRows + 1;
                        g_sel = s, g_top = top;
                    }
                    InterlockedExchange(&g_dirty, 1);
                    XrToast("Deleted (it is in the Recycle Bin)");
                } else {
                    XrToast("Could not delete it (see the log)");
                }
                continue;
            }
            int n = int(list.size()), sel = int(g_sel), top = int(g_top);
            if (g_mode == 1 && sel >= 0 && sel < n && sel != loaded) {   // the chosen photo in 3D
                const Entry& e = list[sel];
                ULONGLONG t0 = GetTickCount64();
                Loaded* l = Decode(f, e.path.c_str(), e.m);
                loaded = sel;
                if (l) {
                    AcquireSRWLockExclusive(&g_lk);
                    FreeLoaded(g_ready);   // (one not shown yet: this one instead)
                    g_ready = l;
                    ReleaseSRWLockExclusive(&g_lk);
                    Log("3D photos: %ls (%ux%u per eye, %llu ms)", e.name.c_str(), l->w, l->h, GetTickCount64() - t0);
                    char gm[32], wh[96];
                    WideCharToMultiByte(CP_UTF8, 0, e.game.c_str(), -1, gm, sizeof(gm), nullptr, nullptr);
                    WideCharToMultiByte(CP_UTF8, 0, e.when.c_str(), -1, wh, sizeof(wh), nullptr, nullptr);
                    XrToastFor(3000, "%d of %d:  %s  %s\nLeft / right: next  -  Enter twice: delete  -  Back: all screenshots", sel + 1, n, gm, wh);
                } else {
                    Log("3D photos: %ls could not be read", e.name.c_str());
                    XrToast("3D screenshot could not be read");
                }
                continue;
            }
            if (g_mode == 0) loaded = -1;   // (back in the browser: the photo is loaded again when chosen - placed where the head points then)
            if (g_mode == 0 && InterlockedExchange(&g_dirty, 0)) {
                PostPanel(list, false);
                continue;
            }
            // a thumbnail: the rows in view first, then the row after
            int want = -1;
            for (int i = (std::max)(0, top * ghpb::kCols); i < (std::min)(n, (top + ghpb::kRows + 1) * ghpb::kCols); i++)
                if (!list[i].tried) { want = i; break; }
            if (want < 0) break;
            list[want].tried = true;
            if (!ghpb::MakeThumb(f, list[want].path.c_str(), list[want].thumb)) list[want].thumb.clear();
            for (int i = 0; i < n; i++) {   // (only the rows near the view kept: a long list stays small)
                int row = i / ghpb::kCols;
                if (list[i].tried && (row < top - 2 || row > top + ghpb::kRows + 2)) list[i].tried = false, list[i].thumb = std::vector<uint32_t>();
            }
            if (want < (top + ghpb::kRows) * ghpb::kCols) InterlockedExchange(&g_dirty, 1);
        }
    }
    if (f) f->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    return 0;
}

void Kick()
{
    if (!g_wake) {   // (the menu thread only: first open)
        g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        HANDLE t = g_wake ? CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr) : nullptr;
        if (t) CloseHandle(t);
        else Log("3D photos: no worker thread");
    }
    if (g_wake) SetEvent(g_wake);
}

// MenuDraw, for the menu text "\x02photos": the browser's panel (false: not drawn yet)
bool BlitPanel(uint8_t* dst)
{
    AcquireSRWLockShared(&g_lk);
    bool ok = g_panelHave && g_panel.size() == size_t(kMenuPitch) * kMenuH;
    if (ok) memcpy(dst, g_panel.data(), g_panel.size());
    ReleaseSRWLockShared(&g_lk);
    return ok;
}

// ---- the render thread ----

// Inside a list that is sent this frame (g_list open): a newly decoded photo into the swapchains.
void Record()
{
    g_inFrame = false;
    for (size_t i = 0; i < g_old.size();)
        if (++g_old[i].ticks > kFrames + 4) g_old[i].r->Release(), g_old.erase(g_old.begin() + i);
        else i++;
    if (!g_active) {
        g_shown = false;
        if (g_sw.h && strstr(g_runtimeName, "SteamVR")) {   // (SteamVR's swapchain count: room for a live resize)
            SwapRetire(g_sw.h);
            g_sw = Swap();
            Log("3D photos: swapchain given back (SteamVR)");
        }
        return;
    }
    AcquireSRWLockExclusive(&g_lk);
    Loaded* l = g_ready;
    g_ready = nullptr;
    ReleaseSRWLockExclusive(&g_lk);
    if (!l) return;
    if (!g_sw.h || g_swW != l->w || g_swH != l->h) {   // made once; again only for a photo of another size
        SwapRetire(g_sw.h), g_sw = Swap();
        bool ok = !ToolkitSlotsShort(3) && MakeSwap(g_sw, 2 * l->w, l->h, g_toastFmt);
        if (!ok && !ToolkitSlotsShort(3)) {   // a swapchain limit (SteamVR): the retired ones that no frame names any more go first
            int freed = 0;
            for (auto& g : g_swapGrave)
                if (g.h && g.ticks > 3) p_xrDestroySwapchain(g.h), g.h = XR_NULL_HANDLE, freed++;
            ok = freed && MakeSwap(g_sw, 2 * l->w, l->h, g_toastFmt);
            if (ok) Log("3D photos: swapchain limit - %d retired swapchain(s) destroyed first", freed);
        }
        if (!ok) {
            SwapRetire(g_sw.h), g_sw = Swap();
            if (!g_failed) Log("3D photos: no swapchains for %ux%u", l->w, l->h), XrToast("3D photos: the headset would not take a picture this size");
            g_failed = true;
            FreeLoaded(l);
            g_shown = false;
            return;
        }
        g_swW = l->w, g_swH = l->h;
    }
    bool ok = false;
    uint32_t idx;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (Check(p_xrAcquireSwapchainImage(g_sw.h, nullptr, &idx), "acquire photo")) {
        g_inFrame = true;   // (released after the list either way)
        if (Check(p_xrWaitSwapchainImage(g_sw.h, &wi), "wait photo")) {
            ID3D12Resource* img = g_sw.images[idx].texture;
            D3D12_TEXTURE_COPY_LOCATION dst{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            dst.SubresourceIndex = 0;
            Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
            for (int e = 0; e < 2; e++) {
                D3D12_TEXTURE_COPY_LOCATION src{l->up[e], D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
                src.PlacedFootprint = {0, {img->GetDesc().Format, l->w, l->h, 1, l->pitch}};
                g_list->CopyTextureRegion(&dst, e * l->w, 0, 0, &src, nullptr);
            }
            Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
            ok = true;
        }
    }
    for (auto& u : l->up)
        if (u) g_old.push_back({u, 0}), u = nullptr;
    if (ok) {
        g_m = l->m;
        g_shown = true;
        g_wantAnchor = true;   // each photo where the head points now
    }
    FreeLoaded(l);
}
// after the list was sent
void Release()
{
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (g_inFrame) p_xrReleaseSwapchainImage(g_sw.h, &ri), g_inFrame = false;
}

XrQuaternionf QMul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
float YawOf(const XrQuaternionf& q)   // (as ApplyPendingRecenter: 0 = looking down -z)
{
    shot::V3 f = shot::Rot(q, {0, 0, -1});
    return atan2f(-f.x, -f.z);
}

// The two quads in place of the game's picture (false: the viewer has nothing to show)
bool Layers(XrCompositionLayerQuad* q)
{
    if (!g_active || g_mode != 1 || !g_shown || !g_sw.h) return false;
    if (g_wantAnchor && g_haveViews) {
        AcquireSRWLockShared(&g_lock);
        XrPosef a = g_latestViews[0].pose, b = g_latestViews[1].pose;
        ReleaseSRWLockShared(&g_lock);
        XrVector3f mid{(a.position.x + b.position.x) * 0.5f, (a.position.y + b.position.y) * 0.5f, (a.position.z + b.position.z) * 0.5f};
        shot::V3 d{b.position.x - a.position.x, b.position.y - a.position.y, b.position.z - a.position.z};
        float ipd = sqrtf(shot::Dot(d, d));
        if (ipd < 0.04f || ipd > 0.09f) ipd = g_m.ipd > 0.04f && g_m.ipd < 0.09f ? g_m.ipd : 0.063f;
        float turn = YawOf(a.orientation) - YawOf(g_m.q);   // the photo turned to where the head points; its tilt as taken
        g_R = QMul({0.f, sinf(turn * 0.5f), 0.f, cosf(turn * 0.5f)}, g_m.q);
        for (int e = 0; e < 2; e++) {
            shot::V3 o = shot::Rot(g_R, {e ? ipd * 0.5f : -ipd * 0.5f, 0.f, 0.f});
            g_eye[e] = {mid.x + o.x, mid.y + o.y, mid.z + o.z};
        }
        g_wantAnchor = false;
        g_haveAnchor = true;
    }
    if (!g_haveAnchor) return false;
    const float D = 10.f;   // (any distance: each eye sees its quad from where its picture was taken; far, so head movement barely counts)
    shot::V3 c = shot::Rot(g_R, {(g_m.l + g_m.r) * 0.5f * D, (g_m.u + g_m.d) * 0.5f * D, -D});
    for (int e = 0; e < 2; e++) {
        q[e] = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        q[e].space = g_space;
        q[e].eyeVisibility = e ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT;
        q[e].subImage.swapchain = g_sw.h;
        q[e].subImage.imageRect.offset = {e ? int32_t(g_swW) : 0, 0};
        q[e].subImage.imageRect.extent = {int32_t(g_swW), int32_t(g_swH)};
        q[e].pose.orientation = g_R;
        q[e].pose.position = {g_eye[e].x + c.x, g_eye[e].y + c.y, g_eye[e].z + c.z};
        q[e].size = {(g_m.r - g_m.l) * D, (g_m.u - g_m.d) * D};
    }
    return true;
}

// session end (XrSessionTeardown, swapchains already destroyed there)
void Teardown()
{
    if (g_sw.h) p_xrDestroySwapchain(g_sw.h);
    g_sw = Swap();
    g_swW = g_swH = 0;
    g_shown = g_haveAnchor = false;
    g_inFrame = false;
    for (auto& o : g_old) o.r->Release();
    g_old.clear();
}

}   // namespace photo
// (XrPhotoOpen / Step / Close / Active, for the menu: in xrhook.cpp outside its unnamed namespace, next to XrHudHideToggle)
