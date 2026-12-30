// GrayHorizon screenshot (the `screenshot` hotkey, F3 by default). Included by xrhook.cpp after Barrier(); the
// same file in all four mods (GH_GAME names the game).
//
// What the headset shows is the eye image plus the HUD elements, which go to the runtime as separate quad layers
// and are placed by it - a copy of the eye image alone has no HUD. So the right eye's finished image and the HUD
// panels drawn on that same frame are copied back from the GPU, and a worker thread places each panel into the
// picture the way the runtime does: every pixel's line of sight from the eye, through the eye's own field of view,
// against each panel's plane. In menus (the flat screen) the flat image is saved as it is. The result is a JPEG in
// Pictures\GrayHorizon (quality 95: small enough to post), written on that thread so the game does not hitch.
// Side by side (2026-11-14, ini screenshot_sbs=1): the left eye's picture of the same pair is copied too (its own frame,
// just before the right one), the HUD placed into each eye with that eye's view, and both saved next to each other
// (left eye on the left) as one "... SBS.jpg" - both eyes in one picture. Since 2026-12-11 both eyes are first turned
// to look the same way (Straighten, below) so the file works in 3D photo viewers; screenshot_sbs=2 keeps the pair as
// rendered (canted), for tracing stereo problems.
// (needs <shlobj.h> and <wincodec.h> at the top of xrhook.cpp, outside any namespace)
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")

namespace shot {

constexpr int kQ = kPanels + 1;   // the panels, then the 3D menu screen (a paused menu over the kept 3D picture)

struct Buf {
    ID3D12Resource* res = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
};
struct Quad {
    XrPosef pose;
    XrExtent2Df size;
    UINT w, h;           // the part of the panel image in use
    bool on;
    bool premul;         // drawn with source alpha (the 3D menu screen)
};
// 0 idle, 1 requested, 2 copied on the GPU (waiting for its fence and, for a stereo frame, the layer geometry)
volatile LONG g_req;
Buf g_eye, g_panel[kQ];
Buf g_eyeL;                 // side by side: the left eye's picture of the pair
bool g_sbs, g_haveL;
volatile bool g_withHud;      // screenshot_hud=1 (ini only, for testing): the game's HUD in the picture (off by default, GrayHorizon 2026-12-29)
bool g_sbsRaw;               // screenshot_sbs=2: the pair as rendered (canted eyes not straightened)
XrPosef g_eyePoseL;
XrFovf g_eyeFovL;
DXGI_FORMAT g_fmtEyeL;
bool g_panelCopied[kQ];
Quad g_quad[kQ];
XrPosef g_eyePoseShot;
XrFovf g_eyeFovShot;
bool g_mono, g_geom, g_new, g_premul;
DXGI_FORMAT g_fmtEye, g_fmtPanel, g_fmtHud;
UINT64 g_doneAt;   // the fence value of the frame copied

bool Copy(ID3D12Resource* src, Buf& b)
{
    D3D12_RESOURCE_DESC sd = src->GetDesc();
    UINT64 total = 0;
    g_dev->GetCopyableFootprints(&sd, 0, 1, 0, &b.fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b.res)))) {
        b.res = nullptr;
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dd{b.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dd.PlacedFootprint = b.fp;
    D3D12_TEXTURE_COPY_LOCATION ss{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    ss.SubresourceIndex = 0;
    g_list->CopyTextureRegion(&dd, 0, 0, 0, &ss, nullptr);
    return true;
}
void Free(Buf& b)
{
    if (b.res) b.res->Release();
    b = Buf{};
}
void Reset()
{
    Free(g_eye);
    Free(g_eyeL);
    g_haveL = false;
    for (int i = 0; i < kQ; i++) Free(g_panel[i]), g_panelCopied[i] = false, g_quad[i].on = false;
    g_geom = g_new = g_mono = false;
    InterlockedExchange(&g_req, 0);
}

// An image as tightly packed RGBA8 (other layouts converted).
struct Image {
    UINT w = 0, h = 0;
    std::vector<uint8_t> px;
};
bool Read(Buf& b, DXGI_FORMAT fmt, Image* out)
{
    void* map = nullptr;
    if (!b.res || FAILED(b.res->Map(0, nullptr, &map)) || !map) return false;
    UINT w = b.fp.Footprint.Width, h = b.fp.Footprint.Height;
    out->w = w, out->h = h;
    out->px.resize(size_t(w) * h * 4);
    bool bgra = fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    bool r10 = fmt == DXGI_FORMAT_R10G10B10A2_UNORM;
    for (UINT y = 0; y < h; y++) {
        const uint8_t* s = static_cast<const uint8_t*>(map) + size_t(y) * b.fp.Footprint.RowPitch;
        uint8_t* d = &out->px[size_t(y) * w * 4];
        if (r10) {
            for (UINT x = 0; x < w; x++) {
                uint32_t v;
                memcpy(&v, s + 4 * x, 4);
                d[4 * x] = uint8_t((v & 1023) >> 2), d[4 * x + 1] = uint8_t(((v >> 10) & 1023) >> 2);
                d[4 * x + 2] = uint8_t(((v >> 20) & 1023) >> 2), d[4 * x + 3] = uint8_t((v >> 30) * 85);
            }
        } else if (bgra) {
            for (UINT x = 0; x < w; x++) d[4 * x] = s[4 * x + 2], d[4 * x + 1] = s[4 * x + 1], d[4 * x + 2] = s[4 * x], d[4 * x + 3] = s[4 * x + 3];
        } else {
            memcpy(d, s, size_t(w) * 4);
        }
    }
    b.res->Unmap(0, nullptr);
    return true;
}

struct V3 { float x, y, z; };
V3 Sub(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Rot(const XrQuaternionf& q, V3 v)   // q * v * q^-1
{
    V3 u{q.x, q.y, q.z};
    V3 t{2.f * (u.y * v.z - u.z * v.y), 2.f * (u.z * v.x - u.x * v.z), 2.f * (u.x * v.y - u.y * v.x)};
    return {v.x + q.w * t.x + (u.y * t.z - u.z * t.y), v.y + q.w * t.y + (u.z * t.x - u.x * t.z), v.z + q.w * t.z + (u.x * t.y - u.y * t.x)};
}
V3 RotInv(const XrQuaternionf& q, V3 v) { return Rot(XrQuaternionf{-q.x, -q.y, -q.z, q.w}, v); }

struct Job {
    Image eye;
    Image panel[kQ];
    Quad quad[kQ];
    XrPosef pose;
    XrFovf fov;
    bool mono, premul;
    bool raw;            // side by side as rendered
    Image eyeL;          // side by side: the left eye (empty otherwise)
    XrPosef poseL;
    XrFovf fovL;
};

// Each panel into the eye picture, in the order the runtime draws them (later ones on top).
void Composite(Image& e, const XrPosef& pose, const XrFovf& fov, const Job& j)
{
    float tl = tanf(fov.angleLeft), tr = tanf(fov.angleRight), tu = tanf(fov.angleUp), td = tanf(fov.angleDown);
    V3 o{pose.position.x, pose.position.y, pose.position.z};
    for (int i = 0; i < kQ; i++) {
        const Quad& q = j.quad[i];
        const Image& p = j.panel[i];
        if (!q.on || p.px.empty() || !q.w || !q.h || q.size.width <= 0.f || q.size.height <= 0.f) continue;
        V3 c{q.pose.position.x, q.pose.position.y, q.pose.position.z};
        V3 ux = Rot(q.pose.orientation, {1, 0, 0}), uy = Rot(q.pose.orientation, {0, 1, 0}), n = Rot(q.pose.orientation, {0, 0, 1});
        float hx = 0.5f * q.size.width, hy = 0.5f * q.size.height;
        // the pixels the panel can cover: its corners in the picture (all of it if a corner is behind the eye)
        int x0 = 0, y0 = 0, x1 = int(e.w), y1 = int(e.h);
        {
            float mnx = 1e9f, mny = 1e9f, mxx = -1e9f, mxy = -1e9f;
            bool behind = false;
            for (int k = 0; k < 4; k++) {
                float sx = (k & 1) ? hx : -hx, sy = (k & 2) ? hy : -hy;
                V3 wpt{c.x + ux.x * sx + uy.x * sy, c.y + ux.y * sx + uy.y * sy, c.z + ux.z * sx + uy.z * sy};
                V3 v = RotInv(pose.orientation, Sub(wpt, o));
                if (v.z > -1e-4f) { behind = true; break; }
                float px = (v.x / -v.z - tl) / (tr - tl) * float(e.w), py = (tu - v.y / -v.z) / (tu - td) * float(e.h);
                mnx = fminf(mnx, px), mxx = fmaxf(mxx, px), mny = fminf(mny, py), mxy = fmaxf(mxy, py);
            }
            if (!behind) {
                x0 = max(0, int(floorf(mnx)) - 1), x1 = min(int(e.w), int(ceilf(mxx)) + 1);
                y0 = max(0, int(floorf(mny)) - 1), y1 = min(int(e.h), int(ceilf(mxy)) + 1);
            }
        }
        V3 co = Sub(c, o);
        float cn = Dot(co, n);
        for (int y = y0; y < y1; y++) {
            float ty = tu - (float(y) + 0.5f) / float(e.h) * (tu - td);
            for (int x = x0; x < x1; x++) {
                float tx = tl + (float(x) + 0.5f) / float(e.w) * (tr - tl);
                V3 d = Rot(pose.orientation, {tx, ty, -1.f});
                float dn = Dot(d, n);
                if (fabsf(dn) < 1e-7f) continue;
                float t = cn / dn;
                if (t <= 0.f) continue;
                V3 r{o.x + d.x * t - c.x, o.y + d.y * t - c.y, o.z + d.z * t - c.z};
                float lx = Dot(r, ux), ly = Dot(r, uy);
                if (fabsf(lx) > hx || fabsf(ly) > hy) continue;
                // bilinear, inside the used part of the panel image (top row = top of the panel)
                float u = (lx / q.size.width + 0.5f) * float(q.w) - 0.5f, v = (0.5f - ly / q.size.height) * float(q.h) - 0.5f;
                int iu = int(floorf(u)), iv = int(floorf(v));
                float fu = u - float(iu), fv = v - float(iv);
                float acc[4] = {};
                for (int k = 0; k < 4; k++) {
                    int su = min(max(iu + (k & 1), 0), int(q.w) - 1), sv = min(max(iv + (k >> 1), 0), int(q.h) - 1);
                    float wgt = ((k & 1) ? fu : 1.f - fu) * ((k >> 1) ? fv : 1.f - fv);
                    const uint8_t* s = &p.px[(size_t(sv) * p.w + su) * 4];
                    for (int ch = 0; ch < 4; ch++) acc[ch] += wgt * float(s[ch]);
                }
                uint8_t* dpx = &e.px[(size_t(y) * e.w + x) * 4];
                float a = (j.premul || q.premul) ? acc[3] / 255.f : 1.f;   // without the alpha flag the runtime draws the quad opaque
                for (int ch = 0; ch < 3; ch++) dpx[ch] = uint8_t(fminf(255.f, acc[ch] + float(dpx[ch]) * (1.f - a) + 0.5f));
            }
        }
    }
}

// Side by side, straightened (2026-12-11): canted headsets turn each eye's picture outward, so the pair as rendered
// does not fuse in a 3D photo viewer (those expect both pictures looking the same way). Both eyes are redrawn as one
// common camera looking straight ahead: its x axis the line between the eyes, up as the head's, and cropped to the
// part both eyes saw. Each output pixel's line of sight is turned into each eye's own view (a pure rotation, so the
// picture is exact for every distance) and read bilinearly. Same pixel density as the source at the centre.
V3 Norm(V3 a)
{
    float l = sqrtf(Dot(a, a));
    return l > 1e-12f ? V3{a.x / l, a.y / l, a.z / l} : V3{0, 0, 0};
}
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }

// What the 3D photo viewer (ghphoto.inc) needs to show a straightened pair as it was seen: the common camera's picture
// edges (tangents), its direction in the play space, and the distance between the eyes. Kept in the JPEG's comment.
struct PairMeta { float l, r, u, d, ipd; XrQuaternionf q; };
XrQuaternionf QuatFromAxes(V3 x, V3 y, V3 z)   // the rotation taking (1,0,0), (0,1,0), (0,0,1) to x, y, z
{
    float m00 = x.x, m11 = y.y, m22 = z.z, tr = m00 + m11 + m22;
    XrQuaternionf q;
    if (tr > 0.f) {
        float s = sqrtf(tr + 1.f) * 2.f;
        q = {(y.z - z.y) / s, (z.x - x.z) / s, (x.y - y.x) / s, 0.25f * s};
    } else if (m00 > m11 && m00 > m22) {
        float s = sqrtf(1.f + m00 - m11 - m22) * 2.f;
        q = {0.25f * s, (y.x + x.y) / s, (z.x + x.z) / s, (y.z - z.y) / s};
    } else if (m11 > m22) {
        float s = sqrtf(1.f + m11 - m00 - m22) * 2.f;
        q = {(y.x + x.y) / s, 0.25f * s, (z.y + y.z) / s, (z.x - x.z) / s};
    } else {
        float s = sqrtf(1.f + m22 - m00 - m11) * 2.f;
        q = {(z.x + x.z) / s, (z.y + y.z) / s, 0.25f * s, (x.y - y.x) / s};
    }
    return q;
}
bool Straighten(Job& j, Image* outL, Image* outR, PairMeta* meta = nullptr)
{
    const XrPosef* pose[2] = {&j.poseL, &j.pose};
    const XrFovf* fov[2] = {&j.fovL, &j.fov};
    const Image* src[2] = {&j.eyeL, &j.eye};
    // the common camera
    XrQuaternionf qa = pose[0]->orientation, qb = pose[1]->orientation;
    float sg = qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w < 0.f ? -1.f : 1.f;
    XrQuaternionf qm{qa.x + sg * qb.x, qa.y + sg * qb.y, qa.z + sg * qb.z, qa.w + sg * qb.w};
    float ql = sqrtf(qm.x * qm.x + qm.y * qm.y + qm.z * qm.z + qm.w * qm.w);
    if (ql < 1e-6f) return false;
    qm = {qm.x / ql, qm.y / ql, qm.z / ql, qm.w / ql};
    V3 bx = Norm(Sub({pose[1]->position.x, pose[1]->position.y, pose[1]->position.z}, {pose[0]->position.x, pose[0]->position.y, pose[0]->position.z}));
    V3 hx = Rot(qm, {1, 0, 0}), up = Rot(qm, {0, 1, 0});
    if (Dot(bx, bx) < 0.5f || Dot(bx, hx) < 0.9f) bx = hx;   // (no usable eye positions: the head's own x axis)
    V3 ay = Norm(Sub(up, {bx.x * Dot(up, bx), bx.y * Dot(up, bx), bx.z * Dot(up, bx)}));
    V3 az = Cross(bx, ay);   // backwards (OpenXR: -z is ahead)
    if (Dot(ay, ay) < 0.5f) return false;
    // each eye's view of a common-camera direction (tx, ty, -1): M[e] rows = the common axes in the eye's frame
    V3 m[2][3];
    float tl[2], tr[2], tu[2], td[2], dens = 1e30f;
    for (int e = 0; e < 2; e++) {
        m[e][0] = RotInv(pose[e]->orientation, bx), m[e][1] = RotInv(pose[e]->orientation, ay), m[e][2] = RotInv(pose[e]->orientation, az);
        tl[e] = tanf(fov[e]->angleLeft), tr[e] = tanf(fov[e]->angleRight), tu[e] = tanf(fov[e]->angleUp), td[e] = tanf(fov[e]->angleDown);
        if (tr[e] <= tl[e] || tu[e] <= td[e] || src[e]->px.empty()) return false;
        dens = fminf(dens, fminf(float(src[e]->w) / (tr[e] - tl[e]), float(src[e]->h) / (tu[e] - td[e])));
    }
    // the part both eyes saw: each eye's picture edges seen from the common camera, the rectangle inside all of them
    float L = -1e30f, R = 1e30f, T = 1e30f, B = -1e30f;
    for (int e = 0; e < 2; e++) {
        for (int k = 0; k <= 64; k++) {
            float s = float(k) / 64.f;
            float ex[4] = {tl[e], tr[e], tl[e] + s * (tr[e] - tl[e]), tl[e] + s * (tr[e] - tl[e])};
            float ey[4] = {td[e] + s * (tu[e] - td[e]), td[e] + s * (tu[e] - td[e]), tu[e], td[e]};
            for (int side = 0; side < 4; side++) {   // left, right, top, bottom edge
                V3 d = Rot(pose[e]->orientation, {ex[side], ey[side], -1.f});
                float cz = -Dot(d, az);
                if (cz < 1e-3f) return false;   // (an edge 90 degrees off the common view: not a pair to straighten)
                float cx = Dot(d, bx) / cz, cy = Dot(d, ay) / cz;
                if (side == 0) L = fmaxf(L, cx);
                else if (side == 1) R = fminf(R, cx);
                else if (side == 2) T = fminf(T, cy);
                else B = fmaxf(B, cy);
            }
        }
    }
    if (R <= L || T <= B) return false;
    UINT w = UINT((R - L) * dens), h = UINT((T - B) * dens);
    if (w < 64 || h < 64 || w > 16384 || h > 16384) return false;
    Image* out[2] = {outL, outR};
    for (int e = 0; e < 2; e++) {
        Image& o = *out[e];
        const Image& s = *src[e];
        o.w = w, o.h = h;
        o.px.assign(size_t(w) * h * 4, 0);
        float sx = float(s.w) / (tr[e] - tl[e]), sy = float(s.h) / (tu[e] - td[e]);
        for (UINT y = 0; y < h; y++) {
            float cy = T - (float(y) + 0.5f) / dens;
            for (UINT x = 0; x < w; x++) {
                float cx = L + (float(x) + 0.5f) / dens;
                // eye-frame direction = cx*bx + cy*ay - az, expressed in the eye's frame
                float vx = cx * m[e][0].x + cy * m[e][1].x - m[e][2].x;
                float vy = cx * m[e][0].y + cy * m[e][1].y - m[e][2].y;
                float vz = cx * m[e][0].z + cy * m[e][1].z - m[e][2].z;
                if (vz > -1e-6f) continue;
                float u = (vx / -vz - tl[e]) * sx - 0.5f, v = (tu[e] - vy / -vz) * sy - 0.5f;
                int iu = int(floorf(u)), iv = int(floorf(v));
                float fu = u - float(iu), fv = v - float(iv);
                float acc[4] = {};
                for (int k = 0; k < 4; k++) {
                    int su = min(max(iu + (k & 1), 0), int(s.w) - 1), sv = min(max(iv + (k >> 1), 0), int(s.h) - 1);
                    float wgt = ((k & 1) ? fu : 1.f - fu) * ((k >> 1) ? fv : 1.f - fv);
                    const uint8_t* p = &s.px[(size_t(sv) * s.w + su) * 4];
                    for (int ch = 0; ch < 4; ch++) acc[ch] += wgt * float(p[ch]);
                }
                uint8_t* d = &o.px[(size_t(y) * w + x) * 4];
                for (int ch = 0; ch < 4; ch++) d[ch] = uint8_t(fminf(255.f, acc[ch] + 0.5f));
            }
        }
    }
    if (meta) {
        V3 pa{pose[0]->position.x, pose[0]->position.y, pose[0]->position.z}, pb{pose[1]->position.x, pose[1]->position.y, pose[1]->position.z};
        V3 dp = Sub(pb, pa);
        *meta = {L, R, T, B, sqrtf(Dot(dp, dp)), QuatFromAxes(bx, ay, az)};
    }
    float cant = 2.f * acosf(fminf(1.f, fabsf(qa.x * qb.x + qa.y * qb.y + qa.z * qb.z + qa.w * qb.w))) * 57.29578f;
    Log("screenshot: straightened (eyes %.1f deg apart, kept %.0f x %.0f deg of the view both eyes share, %ux%u per eye)", cant,
        57.29578f * (atanf(R) - atanf(L)), 57.29578f * (atanf(T) - atanf(B)), w, h);
    return true;
}

bool PicturesDir(wchar_t* dir)
{
    PWSTR pics = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics)) && pics) {
        swprintf_s(dir, MAX_PATH, L"%s\\GrayHorizon", pics);
        CoTaskMemFree(pics);
        CreateDirectoryW(dir, nullptr);
        if (GetFileAttributesW(dir) & FILE_ATTRIBUTE_DIRECTORY) return true;
    }
    GetModuleFileNameW(g_self, dir, MAX_PATH);   // fall back to the game folder
    *wcsrchr(dir, L'\\') = 0;
    return true;
}

bool WriteJpeg(const wchar_t* path, const Image& im, const char* comment = nullptr)
{
    std::vector<uint8_t> bgr(size_t(im.w) * im.h * 3);
    for (size_t i = 0, n = size_t(im.w) * im.h; i < n; i++)
        bgr[3 * i] = im.px[4 * i + 2], bgr[3 * i + 1] = im.px[4 * i + 1], bgr[3 * i + 2] = im.px[4 * i];
    bool ok = false;
    IWICImagingFactory* f = nullptr;
    IWICStream* s = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fr = nullptr;
    IPropertyBag2* props = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path, GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) && SUCCEEDED(enc->Initialize(s, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&fr, &props))) {
        PROPBAG2 opt{};
        opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT val;
        VariantInit(&val);
        val.vt = VT_R4;
        val.fltVal = 0.95f;
        props->Write(1, &opt, &val);
        WICPixelFormatGUID pf = GUID_WICPixelFormat24bppBGR;
        bool init = SUCCEEDED(fr->Initialize(props));
        if (init && comment) {   // (the 3D photo viewer's numbers: a JPEG comment, which other programs ignore)
            IWICMetadataQueryWriter* qw = nullptr;
            if (SUCCEEDED(fr->GetMetadataQueryWriter(&qw)) && qw) {
                PROPVARIANT v;
                PropVariantInit(&v);
                v.vt = VT_LPSTR;
                v.pszVal = const_cast<char*>(comment);
                if (FAILED(qw->SetMetadataByName(L"/com/TextEntry", &v))) Log("screenshot: the 3D photo numbers could not be added");
                qw->Release();
            }
        }
        ok = init && SUCCEEDED(fr->SetSize(im.w, im.h)) && SUCCEEDED(fr->SetPixelFormat(&pf)) &&
             IsEqualGUID(pf, GUID_WICPixelFormat24bppBGR) &&
             SUCCEEDED(fr->WritePixels(im.h, im.w * 3, UINT(bgr.size()), bgr.data())) && SUCCEEDED(fr->Commit()) && SUCCEEDED(enc->Commit());
    }
    if (props) props->Release();
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (s) s->Release();
    if (f) f->Release();
    return ok;
}

DWORD WINAPI Worker(void* arg)
{
    Job* j = static_cast<Job*>(arg);
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ULONGLONG t0 = GetTickCount64();
    int placed = 0;
    char comment[256] = "";
    if (!j->mono) {
        for (int i = 0; i < kQ; i++) placed += j->quad[i].on && !j->panel[i].px.empty();
        Composite(j->eye, j->pose, j->fov, *j);
        if (!j->eyeL.px.empty()) {   // side by side: the left eye too, then both into one picture
            Composite(j->eyeL, j->poseL, j->fovL, *j);
            Image sl, sr;
            PairMeta pm;
            if (!j->raw) {
                if (Straighten(*j, &sl, &sr, &pm)) {
                    j->eyeL = std::move(sl), j->eye = std::move(sr);
                    snprintf(comment, sizeof(comment), "GrayHorizon3D v1 tan %.6f %.6f %.6f %.6f ipd %.5f q %.6f %.6f %.6f %.6f", pm.l, pm.r, pm.u,
                             pm.d, pm.ipd, pm.q.x, pm.q.y, pm.q.z, pm.q.w);
                }
                else Log("screenshot: the pair could not be straightened - saved as rendered");
            }
            Image sbs;
            sbs.w = j->eyeL.w + j->eye.w, sbs.h = max(j->eyeL.h, j->eye.h);
            sbs.px.assign(size_t(sbs.w) * sbs.h * 4, 0);
            for (UINT y = 0; y < j->eyeL.h; y++) memcpy(&sbs.px[size_t(y) * sbs.w * 4], &j->eyeL.px[size_t(y) * j->eyeL.w * 4], size_t(j->eyeL.w) * 4);
            for (UINT y = 0; y < j->eye.h; y++)
                memcpy(&sbs.px[(size_t(y) * sbs.w + j->eyeL.w) * 4], &j->eye.px[size_t(y) * j->eye.w * 4], size_t(j->eye.w) * 4);
            j->eye = std::move(sbs);
        }
    }
    const bool sbsShot = !j->mono && !j->eyeL.px.empty();
    wchar_t dir[MAX_PATH], path[MAX_PATH];
    PicturesDir(dir);
    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf_s(path, L"%s\\%s %04u-%02u-%02u %02u-%02u-%02u%s.jpg", dir, GH_GAME, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond,
               sbsShot ? L" SBS" : L"");
    if (WriteJpeg(path, j->eye, comment[0] ? comment : nullptr)) {
        Log("screenshot: %ls (%ux%u, %s, %d HUD element(s) placed, %llu ms)", path, j->eye.w, j->eye.h,
            j->mono ? "flat screen" : sbsShot ? "both eyes side by side" : "right eye", placed, GetTickCount64() - t0);
        XrToast(sbsShot ? "3D screenshot saved" : "Screenshot saved: Pictures\\GrayHorizon");   // (flat: the game's flat-screen menus)
    } else {
        Log("screenshot: could not write %ls", path);
        XrToast("Screenshot could not be saved (see the log)");
    }
    if (SUCCEEDED(co)) CoUninitialize();
    delete j;
    return 0;
}

// ---- the render thread's side (CopyBackBuffer / SubmitStereoEye / SubmitMono) ----

// hotkey (game thread)
void Request()
{
    if (!g_running) {
        XrToast("Screenshot: only while VR is running");
        return;
    }
    if (g_req == 0) {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        // always both eyes (2026-12-11, GrayHorizon: "flat screenshots suck" - the Settings box went); screenshot_sbs=2, ini
        // only: the pair as rendered (canted), for tracing stereo problems
        int sbs = GetPrivateProfileIntW(L"settings", L"screenshot_sbs", 1, ini);   // (read each time)
        g_sbs = true, g_sbsRaw = sbs == 2;
        g_withHud = GetPrivateProfileIntW(L"settings", L"screenshot_hud", 0, ini) != 0;
    }
    if (InterlockedCompareExchange(&g_req, 1, 0) == 0) Log("screenshot: requested%s", g_sbs ? " (side by side)" : "");
}

// In CopyBackBuffer, once this eye's image is finished (state RENDER_TARGET). mono: the flat-screen image. Otherwise
// only the right eye's frame is taken, together with the panels drawn on it (they are drawn on that frame).
// this eye frame goes into a picture without the HUD (CopyBackBuffer wipes the HUD layer, then takes it before the elements)
bool NoHud() { return g_req == 1 && !g_withHud; }
void OnImage(ID3D12Resource* img, bool mono, bool rightEye, bool leftEye, const bool* panelUsed, const uint32_t* panelIdx, Swap* panelSwap)
{
    if (g_req != 1) return;
    if (g_sbs && leftEye && !mono) {   // side by side: the left eye of the pair, kept for the right eye's frame
        if (g_haveL) Free(g_eyeL), g_haveL = false;
        Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_haveL = Copy(img, g_eyeL);
        Barrier(img, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g_fmtEyeL = img->GetDesc().Format;
        return;
    }
    if (!mono && (!rightEye || (g_sbs && !g_haveL))) return;   // (side by side: from the left eye on)
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    bool ok = Copy(img, g_eye);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_fmtEye = img->GetDesc().Format;
    g_mono = mono;
    g_geom = false;
    for (int i = 0; i < kPanels && ok && !mono; i++) {
        g_panelCopied[i] = false;
        if (!panelUsed || !panelUsed[i]) continue;
        ID3D12Resource* p = panelSwap[i].images[panelIdx[i]].texture;
        Barrier(p, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        g_panelCopied[i] = Copy(p, g_panel[i]);
        Barrier(p, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        g_fmtPanel = p->GetDesc().Format;
    }
    g_panelCopied[kPanels] = false;
    if (!ok) {
        Log("screenshot: no readback buffer");
        Reset();
        return;
    }
    g_new = true;
}
// The camera stopped under a 3D menu (SubmitMono, FrozenHudRecord's list): the kept 3D picture - each eye's last image -
// and the 3D menu screen over it, as for a 3D frame (OnPanel(kPanels, ...) and OnEye follow once the layers are built)
void OnFrozen(ID3D12Resource* left, ID3D12Resource* right, ID3D12Resource* hud)
{
    if (g_req != 1 || !right) return;
    auto take = [](ID3D12Resource* r, Buf& b) {
        Barrier(r, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        bool ok = Copy(r, b);
        Barrier(r, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        return ok;
    };
    if (g_haveL) Free(g_eyeL), g_haveL = false;
    if (g_sbs && left) g_haveL = take(left, g_eyeL), g_fmtEyeL = left->GetDesc().Format;
    bool ok = take(right, g_eye);
    g_fmtEye = right->GetDesc().Format;
    g_mono = false;
    g_geom = false;
    for (int i = 0; i < kQ; i++) g_panelCopied[i] = false;
    if (ok && hud) g_panelCopied[kPanels] = take(hud, g_panel[kPanels]), g_fmtHud = hud->GetDesc().Format;
    if (!ok) {
        Log("screenshot: no readback buffer");
        Reset();
        return;
    }
    Log("screenshot: the kept 3D picture (camera stopped under a 3D menu)%s", hud ? " with the menu screen" : "");
    g_new = true;
}
// after the command list was submitted and signalled with `value`
void OnSignal(UINT64 value)
{
    if (!g_new) return;
    g_new = false;
    g_doneAt = value;
    InterlockedExchange(&g_req, 2);
}
// SubmitStereoEye, right after the right eye's copy: where the runtime is told to put each panel, and the eye's view
void OnPanel(int i, const XrCompositionLayerQuad& q, UINT w, UINT h)
{
    if (g_req != 2 || g_mono || g_geom || !g_panelCopied[i]) return;
    g_quad[i] = {q.pose, q.size, w, h, true, i == kPanels};
}
void OnEye(const XrPosef& pose, const XrFovf& fov, bool premultiplied, const XrPosef& poseL, const XrFovf& fovL)
{
    if (g_req != 2 || g_mono || g_geom) return;
    g_eyePoseShot = pose, g_eyeFovShot = fov, g_premul = premultiplied;
    g_eyePoseL = poseL, g_eyeFovL = fovL;
    g_geom = true;
}
// at the start of each CopyBackBuffer: once the GPU is done (and the geometry is known), hand it to the worker
void Poll()
{
    if (g_req != 2 || !(g_mono || g_geom) || g_fence->GetCompletedValue() < g_doneAt) return;
    Job* j = new Job;
    bool ok = Read(g_eye, g_fmtEye, &j->eye);
    for (int i = 0; i < kQ && ok && !g_mono; i++) {
        j->quad[i] = g_quad[i];
        if (g_quad[i].on && !Read(g_panel[i], i == kPanels ? g_fmtHud : g_fmtPanel, &j->panel[i])) j->quad[i].on = false;
    }
    j->pose = g_eyePoseShot, j->fov = g_eyeFovShot, j->mono = g_mono, j->premul = g_premul;
    if (ok && !g_mono && g_haveL && !Read(g_eyeL, g_fmtEyeL, &j->eyeL)) j->eyeL = Image{};   // (side by side)
    j->poseL = g_eyePoseL, j->fovL = g_eyeFovL, j->raw = g_sbsRaw;
    Reset();
    HANDLE t = ok ? CreateThread(nullptr, 0, Worker, j, 0, nullptr) : nullptr;
    if (t) CloseHandle(t);
    else {
        Log("screenshot: %s", ok ? "no worker thread" : "the image could not be read back");
        delete j;
    }
}

}   // namespace shot
