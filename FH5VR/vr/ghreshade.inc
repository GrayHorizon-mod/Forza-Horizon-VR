// ReShade in VR (2026-11-17, all four mods share this file; [settings] reshade=1).
//
// ReShade's OpenXR layer (XR_APILAYER_reshade, installed by ReShade's setup when a game gets the OpenXR option) runs its
// effects at xrEndFrame on the projection layer's images - but only for a session whose D3D12 device AND queue are
// ReShade's own wrappers. So:
//  - GH_RESHADE_LOADER (camhook): ReShade64.dll is loaded by us from DllMain, before the game makes its D3D12 device.
//    Not loaded as a proxy, ReShade hooks the system d3d12 / dxgi exports (as its injector does), so the game's device,
//    queue, lists and swapchain - and the dummies whose vtables dxhook patches - are ReShade's wrappers. The file is the
//    one the layer json names (C:\ProgramData\ReShade\ReShade64.dll), so when our xrCreateInstance loads the layer, the
//    loader gets this same module: one ReShade, both roles. ReShade reads ReShade.ini from the game folder (it refuses to
//    load without one there); for a Game Pass game, whose folder nobody can write, from our data folder
//    (Documents\GrayHorizon\<game>) through RESHADE_BASE_PATH_OVERRIDE.
//  - GH_RESHADE_XR (xrhook, after g_plainSwap): ReShade expects the released D3D12 images in PIXEL_SHADER_RESOURCE and
//    leaves them there; we hand them back in RENDER_TARGET (the spec). The eye images are moved to PIXEL_SHADER_RESOURCE
//    right before release and back to RENDER_TARGET once waited on. Init takes the device from the game's (wrapped) queue.
// The game-folder d3d12.dll / dxgi.dll ReShade proxies stay unsupported in FH4/5/6: a second ReShade aborts, and dxhook
// refuses them. FH3 is the exception: there the proxy IS the way in (GH_RESHADE_SANDBOX below).

#ifdef GH_RESHADE_LOADER
static HMODULE g_reshade;
HMODULE GhReShadeModule() { return g_reshade; }

// ReShade's depth add-on ("Generic Depth") off unless [settings] reshade_depth=1 (2026-11-17). It watches every draw call
// to find the depth buffer - FH3 VR fell to ~9 fps with the GPU at 10% until it was off - and in VR its depth is wrong
// anyway: the last one the game drew, i.e. one eye's, at the render size, so depth effects (MXAO, DOF...) can't line up.
// Colour effects (LUTs, CAS, grading) don't use it. Kept in ReShade.ini's [ADDON] DisabledAddons list, other entries kept.
// Also (2026-11-26): our own add-on ("GrayHorizon", which keeps the monitor's effects off - rsmon below) unticked in
// ReShade's Add-ons tab lands in the same list as "GrayHorizon@XINPUT1_3.dll", and ReShade then refuses it without a word
// in its log (FH5, 11-26: the monitor ran its effects all session). Taken out again unless reshade_monitor=1, which is the
// switch for effects on the monitor. Duplicates (ReShade rewrites the list itself) are dropped on the way.
static void RsDepthSetting(const wchar_t* cfg, const wchar_t* ini)
{
    bool depth = GetPrivateProfileIntW(L"settings", L"reshade_depth", 0, ini) != 0;
    bool keepGh = GetPrivateProfileIntW(L"settings", L"reshade_monitor", 0, ini) != 0;
    wchar_t cur[1024] = L"";
    GetPrivateProfileStringW(L"ADDON", L"DisabledAddons", L"", cur, 1024, cfg);
    std::wstring out, s = cur;
    bool had = false, gh = false, dup = false;
    std::vector<std::wstring> seen;
    for (size_t a = 0; a <= s.size();) {
        size_t b = s.find(L',', a);
        if (b == std::wstring::npos) b = s.size();
        std::wstring item = s.substr(a, b - a);
        a = b + 1;
        if (item.empty()) continue;
        if (std::find(seen.begin(), seen.end(), item) != seen.end()) {
            dup = true;
            continue;
        }
        seen.push_back(item);
        if (item == L"Generic Depth") had = true;
        else if (!keepGh && (item == L"GrayHorizon" || item.compare(0, 12, L"GrayHorizon@") == 0)) gh = true;
        else out += (out.empty() ? L"" : L",") + item;
    }
    if (!depth) out = L"Generic Depth" + std::wstring(out.empty() ? L"" : L",") + out;
    if (had == !depth && !gh && !dup) return;   // already as wanted
    WritePrivateProfileStringW(L"ADDON", L"DisabledAddons", out.empty() ? nullptr : out.c_str(), cfg);
    if (had != !depth)
        Log("reshade: depth add-on %s in %ls (gh?vr.ini reshade_depth=%d)", depth ? "allowed again" : "switched off", cfg, depth ? 1 : 0);
    if (gh)
        Log("reshade: the GrayHorizon add-on was unticked in ReShade's Add-ons tab - ticked again in %ls (it keeps the "
            "monitor's effects off in VR; reshade_monitor=1 is the switch for effects on the monitor)", cfg);
}

// ReShade's performance mode off in FH3 - only with [settings] reshade_builtin_sync=1 now (2026-12-05). With ReShade's own
// "Effect Runtime Sync" add-on (see rsmon's sync below) the monitor and headset runtimes re-applied the preset in turns,
// and in performance mode every re-apply recompiles all effects: ~30 reloads a second while VR ran, 10-16 ms stalls on
// half the frames (GrayHorizon, no effects even enabled). Off: no reloads, xrEndFrame 3.0 -> 1.0 ms, 230 -> 400 pairs per 5 s.
// Our own sync (the default) doesn't loop, so performance mode is the player's choice again.
static void RsPerformanceMode(const wchar_t* base, const wchar_t* ini)
{
    if (!GetPrivateProfileIntW(L"settings", L"reshade_builtin_sync", 0, ini)) return;
    if (GetPrivateProfileIntW(L"settings", L"reshade_performance_mode", 0, ini)) {
        Log("reshade: performance mode left as ReShade has it (reshade_performance_mode=1)");
        return;
    }
    for (const wchar_t* name : {L"ReShade.ini", L"ReShadeVR.ini"}) {
        wchar_t cfg[MAX_PATH];
        swprintf_s(cfg, L"%s\\%s", base, name);
        if (GetPrivateProfileIntW(L"GENERAL", L"PerformanceMode", 0, cfg) == 0) continue;
        WritePrivateProfileStringW(L"GENERAL", L"PerformanceMode", L"0", cfg);
        Log("reshade: performance mode switched off in %ls (in FH3 it made ReShade recompile its effects every frame; "
            "reshade_performance_mode=1 in gh?vr.ini keeps it)", cfg);
    }
}

// Monitor and headset are two ReShade effect runtimes (ReShade.ini / ReShadeVR.ini) that share nothing after start-up,
// so overlay changes reach only the monitor. ReShade's own "Effect Runtime Sync" add-on (built into the full add-on
// ReShade, on by itself when an OpenXR loader is in the process) kept them in step from 11-21 - and caused FH3's reload
// storm (2026-12-05): every runtime announces its preset path each time a load finishes, the sync add-on hands it to the
// other runtime with no check that it changed, that runtime re-applies the preset - a full reload in performance mode -
// and when that load finishes it announces the path back. Monitor and headset recompiled in turns, ~30 times a second.
// FH4 had it too (2026-12-16: ~35 reloads a second all through a learning run, a 446 MB ReShade.log). FH5 / FH6 never had it: their headset runtime lives in a separate ReShade copy, so each copy's sync sees one runtime.
// (It also wrote the headset's preset path into the monitor's ReShade.ini.) Now the sync add-on is switched off
// (ADDON SyncEffectRuntimes=0) and rsmon passes changes across itself, only what actually differs on the other runtime:
// the preset path, variable values, technique on/off and order. [settings] reshade_builtin_sync=1 = ReShade's own again.

// Effects off on the monitor while the overlay is closed (2026-11-21, [settings] reshade_monitor=0, the default).
// The monitor's runtime costs as much again as the headset's (0.8 ms a frame in FH5 with CAS/LumaSharpen/FakeHDR/Tonemap)
// for a picture nobody looks at while driving. While a headset runtime exists, the monitor's effects run only while
// ReShade's overlay is open (so what you tune shows there, and the Techniques list - hidden while effects are off - is
// there). Done through effect_runtime::set_effects_state, which raises no add-on event, so Effect runtime sync doesn't
// copy it to the headset. The user's own on/off (the effects toggle key) is kept in g_intent and the headset follows it;
// while the monitor is held off the key flips g_intent (ReShade would always report "on", the monitor being off).
// With no headset runtime (VR off) the monitor keeps its effects. reshade_monitor=1 = never touch the monitor.
#include "reshade_sdk/reshade_events.hpp"
namespace rsmon {
using namespace reshade::api;
using reshade::addon_event;
static SRWLOCK g_lock = SRWLOCK_INIT;
static effect_runtime* g_mon;          // the monitor's runtime (it has a window)
static effect_runtime* g_vr;           // the headset's
static volatile LONG g_intent = -1;    // the user's effects on/off; -1 = not known yet
static volatile LONG g_overlay;        // the monitor's overlay is open
static volatile LONG g_logged;
// reload diagnostics (2026-12-05, FH3 only: ReShade recompiled every effect ~every frame while VR ran - ~5,700 times in a
// few minutes, 10-16 ms stalls on half the frames). Counted per runtime, for the 5 s line (RsDiagReport).
static volatile LONG g_dReloadMon, g_dReloadVr, g_dReloadOther, g_dSetMon, g_dSetVr, g_dInit, g_dDestroy, g_dPresentMon, g_dPresentVr;
static volatile LONG g_dReloadLogged;
static bool g_monitorOn;               // reshade_monitor=1: effects stay on the monitor (no monitor-off handling)
// our sync (see the top): the other runtime gets a change only when its own value differs, which ends every echo
static bool g_ownSync;
static SRWLOCK g_syncLock = SRWLOCK_INIT;   // shared while passing a change across; destroy waits for it
static thread_local bool t_syncing;          // the other runtime's own event, raised by our call: not passed back
static volatile LONG g_dSyncPreset, g_dSyncUniform, g_dSyncTech, g_dSyncSame, g_dSyncLogged;

// VR is on: ReShade's headset runtime exists, or our session is running. The headset runtime only appears with the first
// 3D picture (ReShade makes it at xrEndFrame on a projection layer), so menus and a sleeping headset kept the monitor's
// effects on until then (11-26). Every runtime with a window counts as a monitor (a second swapchain kept its effects).
static bool RsVrUp() { return g_vr != nullptr || XrStereoReady(); }
static void Classify(effect_runtime* r, bool& isMon, bool& isVr, bool& vrUp)
{
    bool flat = r->get_hwnd() != nullptr;
    AcquireSRWLockExclusive(&g_lock);
    if (flat && !g_mon) g_mon = r;
    if (!flat && !g_vr) g_vr = r;
    isMon = flat;
    isVr = r == g_vr;
    ReleaseSRWLockExclusive(&g_lock);
    vrUp = RsVrUp();
}
static void OnInit(effect_runtime* r)
{
    bool m, v, u;
    Classify(r, m, v, u);
    InterlockedIncrement(&g_dInit);
    Log("reshade: effect runtime %p made (%s)", (void*)r, m ? "monitor" : v ? "headset" : "other");
}
static void OnReloaded(effect_runtime* r)
{
    bool m = r == g_mon, v = r == g_vr;
    InterlockedIncrement(m ? &g_dReloadMon : v ? &g_dReloadVr : &g_dReloadOther);
    if (InterlockedIncrement(&g_dReloadLogged) <= 20)
        Log("reshade: effects reloaded on the %s runtime %p (effects %s, overlay %s)", m ? "monitor" : v ? "headset" : "other", (void*)r,
            r->get_effects_state() ? "on" : "off", g_overlay ? "open" : "closed");
}
static void OnDestroy(effect_runtime* r)
{
    InterlockedIncrement(&g_dDestroy);
    Log("reshade: effect runtime %p destroyed (%s)", (void*)r, r == g_mon ? "monitor" : r == g_vr ? "headset" : "other");
    AcquireSRWLockExclusive(&g_syncLock);   // no change being passed to it
    ReleaseSRWLockExclusive(&g_syncLock);
    AcquireSRWLockExclusive(&g_lock);
    if (g_mon == r) g_mon = nullptr;
    if (g_vr == r) g_vr = nullptr;
    ReleaseSRWLockExclusive(&g_lock);
}
// ReShade's menu in the headset (2026-12-21, players asked for it; [settings] reshade_vr_menu, default 1). ReShade draws
// its overlay only on the monitor. While it is open and VR runs, the monitor's picture - with the overlay ReShade has
// just drawn (reshade_present comes after it) - is copied into a texture of ours on the game's queue, the way ReShade's
// own screenshot copies it (back buffer present -> copy_source). Two textures in turn; xrhook (RsUiGet) draws the newest
// onto a panel in front of the seat. ReShade draws Dear ImGui's own mouse pointer while its overlay is open, so the
// pointer is in the picture.
namespace rsui {
static bool g_on = true;
static SRWLOCK g_lock = SRWLOCK_INIT;
static device* g_dev;
static resource g_tex[2];
static uint32_t g_w, g_h, g_fmt;
static int g_newest = -1;              // the texture with the latest picture (-1: none)
static ULONGLONG g_t;                  // when it was taken
static float g_right = -1;             // where ReShade's window ends, 0..1 of the picture's width (-1: not known)
static ULONGLONG g_layoutT;            // when that was last read
static float g_layoutRight = -1;       // from the saved layout (LayoutRight)
// ReShade's window edge found in the picture itself (2026-12-21, GrayHorizon: resizing the window was never followed - ReShade
// does not write the new layout to its config, not even at exit). Every 300 ms while the overlay is open, kRows rows of the
// copied picture go to a readback buffer; ~100 ms later (the GPU is done by then; the immediate list has no fence) the CPU
// looks for where the window's background colour stops (FindEdge). Two finds in a row that agree replace the layout's value.
constexpr int kRows = 48;
static resource g_rb;                  // readback: kRows rows of g_rbStride bytes
static uint32_t g_rbStride, g_rbW;
static ULONGLONG g_rbT;                // when the rows were copied (0: none pending)
static ULONGLONG g_rbNext;
static float g_found = -1, g_foundPrev = -1;
// Each row: 8-bit RGBA / BGRA, or 10-bit RGB (R10G10B10A2) brought to 8 bits. Returns the window's right edge in pixels,
// or -1. The background colour is the most common one at refX (inside the window's left padding) - at least half the
// rows. A column is "window" while at least a quarter of its rows show that colour (gaps between text and widgets, the
// padding); the edge is where 24 columns in a row fall under that. The game beside it rarely matches the colour exactly.
static int FindEdge(const uint8_t* rows, int nRows, size_t stride, int w, uint32_t fmt, int refX)
{
    bool ten = fmt == 24 || fmt == 25;   // R10G10B10A2_TYPELESS / UNORM
    bool eight = fmt == 27 || fmt == 28 || fmt == 29 || fmt == 87 || fmt == 88 || fmt == 90 || fmt == 91;
    if ((!ten && !eight) || w < 64 || refX < 0 || refX >= w - 32) return -1;
    auto px = [&](int row, int x) -> uint32_t {
        uint32_t v = *reinterpret_cast<const uint32_t*>(rows + row * stride + size_t(x) * 4);
        if (ten) return ((v >> 2) & 0xFF) | (((v >> 12) & 0xFF) << 8) | (((v >> 22) & 0xFF) << 16);
        return v & 0xFFFFFF;
    };
    auto alike = [](uint32_t a, uint32_t b) {
        int d = abs(int(a & 0xFF) - int(b & 0xFF)) + abs(int((a >> 8) & 0xFF) - int((b >> 8) & 0xFF)) + abs(int((a >> 16) & 0xFF) - int((b >> 16) & 0xFF));
        return d <= 6;
    };
    uint32_t bg = 0;
    int best = 0;
    for (int i = 0; i < nRows; i++) {
        uint32_t c = px(i, refX);
        int n = 0;
        for (int j = 0; j < nRows; j++) n += alike(px(j, refX), c);
        if (n > best) best = n, bg = c;
    }
    if (best * 2 < nRows) return -1;
    int run = 0;
    for (int x = refX; x < w; x++) {
        int n = 0;
        for (int i = 0; i < nRows; i++) n += alike(px(i, x), bg);
        if (n * 4 < nRows) {
            if (++run >= 24) {
                int edge = x - run + 1;
                return edge > refX + 64 ? edge : -1;
            }
        } else run = 0;
    }
    return w;   // the window reaches the right side
}
// Where ReShade's own window ends (2026-12-21, GrayHorizon: crop the panel to it). ReShade keeps Dear ImGui's layout in its config,
// [OVERLAY] Window= and Docking= (ReShadeGetConfigValue reads the runtime's own, whatever folder its ReShade.ini is in).
// Its windows (Home, Add-ons, Settings...) share dock node 0x1, the left part of a dockspace split in x; the other side is
// ImGui's central node, which takes whatever width is left - so ReShade's side keeps its width in PIXELS when the picture
// is a different size from when the layout was saved (GrayHorizon's FH6 12-21: saved at 3704 wide, 1303 px = 35 %; at 2944 wide
// it is 44 %, and a 35 % crop cut its right side off). So: the window's saved right edge in pixels over today's width; the
// dock split's SizeRef (also pixels) if the window has no entry. Values with commas come back as ",," (ReShade's escape)
// or with \0 between list items.
static float LayoutRight(effect_runtime* r, uint32_t bbW)
{
    static auto get = reinterpret_cast<bool (*)(HMODULE, effect_runtime*, const char*, const char*, char*, size_t*)>(
        GetProcAddress(g_reshade, "ReShadeGetConfigValue"));
    if (!get || !bbW) return -1;
    auto read = [&](const char* key, std::string& out) {
        static char buf[16384];
        size_t n = sizeof(buf) - 1;
        if (!get(nullptr, r, "OVERLAY", key, buf, &n)) return false;
        if (n >= sizeof(buf)) n = sizeof(buf) - 1;
        out.clear();
        for (size_t i = 0; i < n; i++) out += buf[i] ? buf[i] : ',';
        for (size_t k; (k = out.find(",,")) != std::string::npos;) out.erase(k, 1);
        return true;
    };
    std::string win, dock;
    float px = -1;   // ReShade's window's right edge, in pixels
    if (read("Window", win)) {
        size_t h = win.find("###home]");
        if (h != std::string::npos) {
            size_t end = win.find("[Window]", h);
            size_t ps = win.find("Pos=", h), sz = win.find("Size=", h);
            if (ps < end && sz < end) {
                float x = float(atof(win.c_str() + ps + 4)), w = float(atof(win.c_str() + sz + 5));
                if (w > 0) px = x + w;
            }
        }
    }
    if (px < 0 && read("Docking", dock) && dock.find("Split=X") != std::string::npos) {
        size_t sp = dock.find("DockSpace"), n1 = dock.find("ID=0x00000001");
        if (sp != std::string::npos && n1 != std::string::npos) {
            size_t pp = dock.find("Pos=", sp), r1 = dock.find("SizeRef=", n1);
            if (pp < n1 && r1 != std::string::npos) {
                float x = float(atof(dock.c_str() + pp + 4)), a = float(atof(dock.c_str() + r1 + 8));
                if (a > 0) px = x + a;
            }
        }
    }
    if (px <= 0) return -1;
    float right = px / float(bbW);
    return right > 1.f ? 1.f : right < 0.05f ? -1.f : right;
}
static LONG g_ver;
static resource g_old[8];              // replaced textures, destroyed later (the headset may still draw from them)
static int g_oldAge[8];
static void Capture(effect_runtime* r)
{
    if (!g_on || !g_overlay || !r->get_hwnd() || !RsVrUp()) return;
    device* dev = r->get_device();
    if (!dev || dev->get_api() != device_api::d3d12) return;
    resource bb = r->get_current_back_buffer();
    if (!bb.handle) return;
    resource_desc d = dev->get_resource_desc(bb);
    if (d.type != resource_type::texture_2d || d.texture.samples != 1 || !d.texture.width || !d.texture.height) return;
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < 8; i++)
        if (g_old[i].handle && ++g_oldAge[i] > 300) dev->destroy_resource(g_old[i]), g_old[i] = {0};
    if (g_dev != dev || g_w != d.texture.width || g_h != d.texture.height || g_fmt != uint32_t(d.texture.format)) {
        for (resource& t : g_tex)
            if (t.handle) {
                if (g_dev == dev) {
                    for (int i = 0; i < 8; i++)
                        if (!g_old[i].handle) { g_old[i] = t, g_oldAge[i] = 0; break; }
                }
                t = {0};   // (another device's: left as it is)
            }
        g_newest = -1;
        g_dev = dev, g_w = d.texture.width, g_h = d.texture.height, g_fmt = uint32_t(d.texture.format);
        resource_desc nd(g_w, g_h, 1, 1, d.texture.format, 1, memory_heap::default_, resource_usage::copy_dest | resource_usage::shader_resource);
        bool ok = true;
        for (resource& t : g_tex) ok = ok && dev->create_resource(nd, nullptr, resource_usage::shader_resource, &t);
        Log("reshade: menu in the headset - %s %ux%u copies of the monitor's picture (format %u)", ok ? "made" : "could NOT make",
            g_w, g_h, g_fmt);
        if (!ok) {
            for (resource& t : g_tex)
                if (t.handle) dev->destroy_resource(t), t = {0};
            g_w = g_h = 0;
            ReleaseSRWLockExclusive(&g_lock);
            return;
        }
    }
    int i = g_newest == 0 ? 1 : 0;
    command_queue* q = r->get_command_queue();
    command_list* cl = q ? q->get_immediate_command_list() : nullptr;
    if (!cl) {
        ReleaseSRWLockExclusive(&g_lock);
        return;
    }
    resource rs[2] = {bb, g_tex[i]};
    resource_usage from[2] = {resource_usage::present, resource_usage::shader_resource};
    resource_usage to[2] = {resource_usage::copy_source, resource_usage::copy_dest};
    cl->barrier(2, rs, from, to);
    cl->copy_resource(bb, g_tex[i]);
    // the rows for FindEdge, every 300 ms (none pending)
    ULONGLONG now = GetTickCount64();
    bool rows = false;
    if (!g_rbT && now >= g_rbNext && g_h >= 64) {
        if (g_rb.handle && g_rbW != g_w) {
            for (int k = 0; k < 8; k++)
                if (!g_old[k].handle) { g_old[k] = g_rb, g_oldAge[k] = 0; break; }
            g_rb = {0};
        }
        if (!g_rb.handle) {
            g_rbStride = (g_w * 4 + 511) & ~511u;
            g_rbW = g_w;
            if (!dev->create_resource(resource_desc(uint64_t(g_rbStride) * kRows, memory_heap::readback, resource_usage::copy_dest),
                                      nullptr, resource_usage::copy_dest, &g_rb))
                g_rb = {0}, g_rbNext = ULLONG_MAX;   // (no edge finding this session)
        }
        if (g_rb.handle) {
            cl->barrier(g_tex[i], resource_usage::copy_dest, resource_usage::copy_source);
            for (int k = 0; k < kRows; k++) {
                uint32_t y = uint32_t((0.06 + 0.90 * k / (kRows - 1)) * (g_h - 1));
                subresource_box box{0, y, 0, g_w, y + 1, 1};
                cl->copy_texture_to_buffer(g_tex[i], 0, &box, g_rb, uint64_t(g_rbStride) * k, g_rbStride / 4, 1);
            }
            cl->barrier(g_tex[i], resource_usage::copy_source, resource_usage::copy_dest);
            rows = true;
        }
    }
    cl->barrier(2, rs, to, from);
    q->flush_immediate_command_list();
    if (rows) g_rbT = now;
    if (g_rbT && now - g_rbT >= 100 && now != g_rbT) {   // (the copy from a frame or more ago: done)
        void* p = nullptr;
        if (dev->map_buffer_region(g_rb, 0, UINT64_MAX, map_access::read_only, &p) && p) {
            const int refX = 12;   // (inside the window's left padding: ReShade's docked window starts at 8)
            int e = FindEdge(static_cast<const uint8_t*>(p), kRows, g_rbStride, int(g_rbW), g_fmt, refX);
            dev->unmap_buffer_region(g_rb);
            float f = e > 0 ? float(e) / float(g_rbW) : -1.f;
            if (f > 0 && g_foundPrev > 0 && fabsf(f - g_foundPrev) < 0.01f && fabsf(f - g_found) >= 0.005f) {
                Log("reshade: menu in the headset - ReShade's window ends at %.0f%% of the picture (found in the picture)", f * 100.f);
                g_found = f;
            }
            g_foundPrev = f;
            static int said;
            if (f < 0 && said++ < 3) Log("reshade: menu in the headset - ReShade's window edge not found in the picture (format %u) - the saved layout is used", g_fmt);
        }
        g_rbT = 0;
        g_rbNext = now + 300;
    }
    g_newest = i;
    g_t = GetTickCount64();
    g_ver++;
    if (GetTickCount64() - g_layoutT > 1000) {   // (once a second while open: a resized window shows once ReShade has noted it)
        g_layoutT = GetTickCount64();
        float rr = LayoutRight(r, g_w);
        if (rr != g_layoutRight) {
            if (rr > 0) Log("reshade: menu in the headset - ReShade's saved layout: its window ends at %.0f%% of the picture's width", rr * 100.f);
            else Log("reshade: menu in the headset - ReShade's window layout not found in its config");
        }
        g_layoutRight = rr;
    }
    g_right = g_found > 0 ? g_found : g_layoutRight;   // (the picture's find first: it follows a resize)
    ReleaseSRWLockExclusive(&g_lock);
    static bool said;
    if (!said) said = true, Log("reshade: menu in the headset - first picture copied (reshade_vr_menu=1)");
}
}   // namespace rsui

static void OnPresent(effect_runtime* r)
{
    rsui::Capture(r);
    bool isMon, isVr, vrUp;
    Classify(r, isMon, isVr, vrUp);
    InterlockedIncrement(isMon ? &g_dPresentMon : &g_dPresentVr);
    if (g_monitorOn) return;
    if (r == g_mon && g_intent < 0) InterlockedCompareExchange(&g_intent, r->get_effects_state() ? 1 : 0, -1);
    LONG intent = g_intent;
    if (intent < 0 || (!isMon && !isVr)) return;
    bool want = intent != 0;
    if (isMon && vrUp && !g_overlay) want = false;
    if (r->get_effects_state() == want) return;
    InterlockedIncrement(isMon ? &g_dSetMon : &g_dSetVr);
    r->set_effects_state(want);
    if (InterlockedIncrement(&g_logged) <= 6)
        Log("reshade: %s effects %s%s", isMon ? "monitor" : "headset", want ? "on" : "off",
            isMon && vrUp ? (g_overlay ? " (overlay open)" : " while the overlay is closed (reshade_monitor=0)") : "");
}
static bool OnEffects(effect_runtime* r, bool enabled)
{
    if (g_monitorOn) return false;
    if (r->get_hwnd() && RsVrUp() && !g_overlay) {
        // the monitor is held off, so ReShade asks to turn it "on": the key means flip the user's state
        LONG now = g_intent > 0 ? 0 : 1;
        InterlockedExchange(&g_intent, now);
        Log("reshade: effects toggle key - effects %s in the headset", now ? "on" : "off");
        return true;   // the monitor stays off (Effect runtime sync may still write the headset; its next frame corrects it)
    }
    InterlockedExchange(&g_intent, enabled ? 1 : 0);
    return false;
}
static bool OnOverlay(effect_runtime* r, bool open, input_source)
{
    if (r->get_hwnd()) InterlockedExchange(&g_overlay, open ? 1 : 0);
    return false;
}

// The other runtime (monitor <-> headset); call with g_syncLock shared.
static effect_runtime* SyncPeer(effect_runtime* r)
{
    AcquireSRWLockShared(&g_lock);
    effect_runtime* p = r == g_mon ? g_vr : r == g_vr ? g_mon : nullptr;
    ReleaseSRWLockShared(&g_lock);
    return p;
}
static void SyncSaid(const char* what, effect_runtime* from, effect_runtime* to, const char* a, const char* b)
{
    if (InterlockedIncrement(&g_dSyncLogged) <= 30)
        Log("reshade sync: %s %s%s%s -> the %s runtime", what, a, b ? " " : "", b ? b : "", to == g_vr ? "headset" : "monitor");
    (void)from;
}
static void OnPresetPath(effect_runtime* r, const char* path)
{
    if (t_syncing || !path || !*path) return;
    AcquireSRWLockShared(&g_syncLock);
    if (effect_runtime* p = SyncPeer(r)) {
        char cur[1024] = {};
        size_t n = sizeof(cur);
        p->get_current_preset_path(cur, &n);
        if (_stricmp(cur, path) != 0) {   // (each finished load announces the path again: same path, nothing to do)
            t_syncing = true;
            p->set_current_preset_path(path);
            t_syncing = false;
            InterlockedIncrement(&g_dSyncPreset);
            SyncSaid("preset", r, p, path, nullptr);
        } else InterlockedIncrement(&g_dSyncSame);
    }
    ReleaseSRWLockShared(&g_syncLock);
}
static bool OnUniform(effect_runtime* r, effect_uniform_variable v, const void* data, size_t size)
{
    if (t_syncing || !data || size < 4) return false;
    {   // a value the effect gets from ReShade itself (timer, frame count, keys ...) is each runtime's own
        char src[64];
        size_t sn = sizeof(src);
        if (r->get_annotation_string_from_uniform_variable(v, "source", src, &sn)) return false;
    }
    char eff[256] = {}, name[256] = {};
    r->get_uniform_variable_effect_name(v, eff);
    r->get_uniform_variable_name(v, name);
    format t = format::unknown;
    r->get_uniform_variable_type(v, &t);
    size_t n = size / 4;
    if (n > 64) n = 64;
    AcquireSRWLockShared(&g_syncLock);
    effect_runtime* p = SyncPeer(r);
    effect_uniform_variable pv = p ? p->find_uniform_variable(eff, name) : effect_uniform_variable{0};
    if (pv.handle) {
        bool diff = false;
        t_syncing = true;
        if (t == format::r32_float) {
            float cur[64] = {};
            p->get_uniform_value_float(pv, cur, n);
            if ((diff = memcmp(cur, data, n * 4) != 0)) p->set_uniform_value_float(pv, static_cast<const float*>(data), n);
        } else if (t == format::r32_sint) {
            int32_t cur[64] = {};
            p->get_uniform_value_int(pv, cur, n);
            if ((diff = memcmp(cur, data, n * 4) != 0)) p->set_uniform_value_int(pv, static_cast<const int32_t*>(data), n);
        } else if (t == format::r32_uint) {
            uint32_t cur[64] = {};
            p->get_uniform_value_uint(pv, cur, n);
            if ((diff = memcmp(cur, data, n * 4) != 0)) p->set_uniform_value_uint(pv, static_cast<const uint32_t*>(data), n);
        } else {   // bool: 4 bytes a value
            bool want[64], cur[64] = {};
            for (size_t i = 0; i < n; i++) want[i] = static_cast<const uint32_t*>(data)[i] != 0;
            p->get_uniform_value_bool(pv, cur, n);
            if ((diff = memcmp(cur, want, n) != 0)) p->set_uniform_value_bool(pv, want, n);
        }
        t_syncing = false;
        if (diff) {
            InterlockedIncrement(&g_dSyncUniform);
            SyncSaid("variable", r, p, eff, name);
        } else InterlockedIncrement(&g_dSyncSame);
    }
    ReleaseSRWLockShared(&g_syncLock);
    return false;
}
static bool OnTechnique(effect_runtime* r, effect_technique tq, bool enabled)
{
    if (t_syncing) return false;
    {   // switched off by its own timeout: each runtime times it itself
        int32_t to = 0;
        if (!enabled && r->get_annotation_int_from_technique(tq, "timeout", &to, 1) && to > 0) return false;
    }
    char eff[256] = {}, name[256] = {};
    r->get_technique_effect_name(tq, eff);
    r->get_technique_name(tq, name);
    AcquireSRWLockShared(&g_syncLock);
    effect_runtime* p = SyncPeer(r);
    effect_technique pt = p ? p->find_technique(eff, name) : effect_technique{0};
    if (pt.handle) {
        if (p->get_technique_state(pt) != enabled) {
            t_syncing = true;
            p->set_technique_state(pt, enabled);
            t_syncing = false;
            InterlockedIncrement(&g_dSyncTech);
            SyncSaid(enabled ? "technique on" : "technique off", r, p, name, nullptr);
        } else InterlockedIncrement(&g_dSyncSame);
    }
    ReleaseSRWLockShared(&g_syncLock);
    return false;
}
static bool OnReorder(effect_runtime* r, size_t count, effect_technique* tqs)
{
    if (t_syncing || !tqs || !count) return false;
    AcquireSRWLockShared(&g_syncLock);
    if (effect_runtime* p = SyncPeer(r)) {
        std::vector<effect_technique> mine;
        mine.reserve(count);
        for (size_t i = 0; i < count; i++) {
            char eff[256] = {}, name[256] = {};
            r->get_technique_effect_name(tqs[i], eff);
            r->get_technique_name(tqs[i], name);
            effect_technique pt = p->find_technique(eff, name);
            if (pt.handle) mine.push_back(pt);
        }
        if (!mine.empty()) {
            t_syncing = true;
            p->reorder_techniques(mine.size(), mine.data());
            t_syncing = false;
            SyncSaid("technique order", r, p, "", nullptr);
        }
    }
    ReleaseSRWLockShared(&g_syncLock);
    return false;
}

static void Install(const wchar_t* ini)
{
    g_monitorOn = GetPrivateProfileIntW(L"settings", L"reshade_monitor", 0, ini) != 0;
    g_ownSync = !GetPrivateProfileIntW(L"settings", L"reshade_builtin_sync", 0, ini);
    if (g_ownSync) {   // ReShade's own sync off before any runtime exists (it reads the switch as each one starts)
        auto set = reinterpret_cast<void (*)(HMODULE, void*, const char*, const char*, const char*)>(
            GetProcAddress(g_reshade, "ReShadeSetConfigValue"));
        if (set) set(nullptr, nullptr, "ADDON", "SyncEffectRuntimes", "0");
        Log("reshade: ReShade's Effect Runtime Sync off (%s) - the GrayHorizon add-on keeps monitor and headset in step "
            "(reshade_builtin_sync=1 = ReShade's own, which reloaded effects in a loop in FH3 and FH4)", set ? "set" : "NO ReShadeSetConfigValue");
    }
    if (g_monitorOn) Log("reshade: reshade_monitor=1 - effects also run on the monitor");
    rsui::g_on = GetPrivateProfileIntW(L"settings", L"reshade_vr_menu", 1, ini) != 0;
    if (g_monitorOn && !g_ownSync && !rsui::g_on) return;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Install), &self);
    auto reg = reinterpret_cast<bool (*)(void*, uint32_t)>(GetProcAddress(g_reshade, "ReShadeRegisterAddon"));
    auto ev = reinterpret_cast<void (*)(void*, addon_event, void*)>(GetProcAddress(g_reshade, "ReShadeRegisterEventForAddon"));
    if (!reg || !ev || !reg(self, 20 /* RESHADE_API_VERSION of the 6.8 headers */)) {
        Log("reshade: could not register as a ReShade add-on (%s) - effects keep running on the monitor too",
            !reg || !ev ? "no add-on exports" : "refused: install ReShade with full add-on support");
        return;
    }
    ev(self, addon_event::init_effect_runtime, reinterpret_cast<void*>(&OnInit));
    ev(self, addon_event::destroy_effect_runtime, reinterpret_cast<void*>(&OnDestroy));
    ev(self, addon_event::reshade_present, reinterpret_cast<void*>(&OnPresent));
    ev(self, addon_event::reshade_set_effects_state, reinterpret_cast<void*>(&OnEffects));
    ev(self, addon_event::reshade_open_overlay, reinterpret_cast<void*>(&OnOverlay));
    ev(self, addon_event::reshade_reloaded_effects, reinterpret_cast<void*>(&OnReloaded));
    if (g_ownSync) {
        ev(self, addon_event::reshade_set_current_preset_path, reinterpret_cast<void*>(&OnPresetPath));
        ev(self, addon_event::reshade_set_uniform_value, reinterpret_cast<void*>(&OnUniform));
        ev(self, addon_event::reshade_set_technique_state, reinterpret_cast<void*>(&OnTechnique));
        ev(self, addon_event::reshade_reorder_techniques, reinterpret_cast<void*>(&OnReorder));
    }
    Log("reshade: registered as a ReShade add-on - %s%s", g_monitorOn ? "effects on the monitor too (reshade_monitor=1)"
        : "monitor effects only while the overlay is open (reshade_monitor=0)", g_ownSync ? ", monitor/headset sync" : "");
}
}   // namespace rsmon

// For xrhook's ReShade menu panel: the newest copy of the monitor's picture taken while the overlay is open, if it is
// newer than maxAgeMs. tex = the ID3D12Resource (in PIXEL_SHADER_RESOURCE | NON_PIXEL), fmt = its DXGI format.
bool RsUiGet(void** tex, unsigned* w, unsigned* h, unsigned* fmt, long* ver, float* right, unsigned maxAgeMs)
{
    using namespace rsmon;
    AcquireSRWLockShared(&rsui::g_lock);
    bool ok = rsui::g_on && g_overlay && rsui::g_newest >= 0 && GetTickCount64() - rsui::g_t <= maxAgeMs;
    if (ok) {
        *tex = reinterpret_cast<void*>(static_cast<uintptr_t>(rsui::g_tex[rsui::g_newest].handle));
        *w = rsui::g_w, *h = rsui::g_h, *fmt = rsui::g_fmt, *ver = rsui::g_ver, *right = rsui::g_right;
    }
    ReleaseSRWLockShared(&rsui::g_lock);
    return ok;
}

// The 5 s line: ReShade's reloads per runtime, and what the add-on did meanwhile (xrhook's report).
void RsDiagReport()
{
    using namespace rsmon;
    LONG rm = InterlockedExchange(&g_dReloadMon, 0), rv = InterlockedExchange(&g_dReloadVr, 0), ro = InterlockedExchange(&g_dReloadOther, 0);
    LONG sm = InterlockedExchange(&g_dSetMon, 0), sv = InterlockedExchange(&g_dSetVr, 0);
    LONG in = InterlockedExchange(&g_dInit, 0), de = InterlockedExchange(&g_dDestroy, 0);
    LONG pm = InterlockedExchange(&g_dPresentMon, 0), pv = InterlockedExchange(&g_dPresentVr, 0);
    LONG yp = InterlockedExchange(&g_dSyncPreset, 0), yu = InterlockedExchange(&g_dSyncUniform, 0),
         yt = InterlockedExchange(&g_dSyncTech, 0), ys = InterlockedExchange(&g_dSyncSame, 0);
    if (!g_reshade || (!pm && !pv && !rm && !rv && !ro)) return;
    Log("reshade (5s): effect reloads - monitor %ld, headset %ld, other %ld | effects on/off set by us - monitor %ld, headset %ld | "
        "runtimes made %ld, destroyed %ld | presents - monitor %ld, headset %ld | synced: preset %ld, variables %ld, techniques %ld "
        "(%ld already the same)", rm, rv, ro, sm, sv, in, de, pm, pv, yp, yu, yt, ys);
}

#ifdef GH_RESHADE_SANDBOX
// FH3 (2026-11-17): the game runs in an app sandbox (AppContainer), and differs in four ways:
//  - Loaded our way (hooks on the system d3d12 / dxgi functions) ReShade crashed FH3 ~7 s in, every time, with nothing of
//    ours running (a jump to a junk address in FH3's own code - its tamper protection, likely). As a d3d12.dll proxy in
//    the game folder (the game calls ReShade's D3D12CreateDevice; the system DLL stays untouched) it runs. So GrayHorizon
//    Settings copies ReShade64.dll there as d3d12.dll (and renames it away when ReShade is off); FH3 then warns about an
//    unsupported graphics card (FH204) - Ignore and continue.
//  - The sandbox cannot read C:\ProgramData\ReShade (no app-package access on the files), so ReShade's own OpenXR layer
//    never loads. Settings writes a layer manifest of ours naming <FH3>\d3d12.dll, and the loader is pointed at that file
//    (XR_API_LAYER_PATH names its folder, <FH3>\ReShade) with the system one switched off: the same module, both roles.
//  - ReShade finds its effects by listing folders, which the sandbox refused in 2026-09 (error 5). Settings writes the
//    listing (ReShade\gh_files.txt in LocalState) and ReShade's FindFirstFile* / FindNextFileW / FindClose imports answer
//    from it when the real call fails (in the 11-17 runs the real listing worked: a fallback).
//  - ReShade's folder (ReShade.ini, preset, cache, log) is LocalState\ReShade, the only place the game can write: named by
//    [INSTALL] BasePath in <FH3>\ReShade.ini, the one file ReShade reads beside the game before anything else.
struct RsEnt { std::wstring name; DWORD attr; ULONGLONG size, mtime; };
struct RsFindH { std::vector<RsEnt>* v; size_t i; };
static std::unordered_map<std::wstring, std::vector<RsEnt>> g_rsDirs;   // normalised folder -> its entries
static SRWLOCK g_rsFindLock = SRWLOCK_INIT;
static std::vector<RsFindH*> g_rsFinds;                                  // our open search handles
static volatile LONG g_rsServed;
using FindFirstExFn = HANDLE(WINAPI*)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
using FindFirstFn = HANDLE(WINAPI*)(LPCWSTR, LPWIN32_FIND_DATAW);
using FindNextFn = BOOL(WINAPI*)(HANDLE, LPWIN32_FIND_DATAW);
using FindCloseFn = BOOL(WINAPI*)(HANDLE);
static FindFirstExFn o_FindFirstEx = FindFirstFileExW;
static FindNextFn o_FindNext = FindNextFileW;
static FindCloseFn o_FindClose = FindClose;

static std::wstring RsNorm(std::wstring p)
{
    for (auto& c : p) c = c == L'/' ? L'\\' : wchar_t(towlower(c));
    if (!p.compare(0, 4, L"\\\\?\\")) p.erase(0, 4);
    while (!p.empty() && p.back() == L'\\') p.pop_back();
    return p;
}
static void RsFill(const RsEnt& e, LPVOID out)
{
    auto* d = static_cast<WIN32_FIND_DATAW*>(out);
    memset(d, 0, sizeof(*d));
    d->dwFileAttributes = e.attr;
    FILETIME t{DWORD(e.mtime), DWORD(e.mtime >> 32)};
    d->ftCreationTime = d->ftLastAccessTime = d->ftLastWriteTime = t;
    d->nFileSizeHigh = DWORD(e.size >> 32), d->nFileSizeLow = DWORD(e.size);
    wcsncpy_s(d->cFileName, e.name.c_str(), _TRUNCATE);
}
static HANDLE WINAPI Rs_FindFirstEx(LPCWSTR name, FINDEX_INFO_LEVELS lvl, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filt,
                                    DWORD flags)
{
    HANDLE h = o_FindFirstEx(name, lvl, data, op, filt, flags);
    if (h != INVALID_HANDLE_VALUE || !name) return h;
    DWORD err = GetLastError();
    std::wstring p = name;
    size_t s = p.find_last_of(L"\\/");
    std::wstring pat = s == std::wstring::npos ? p : p.substr(s + 1);
    if (pat != L"*" && pat != L"*.*") return SetLastError(err), h;   // (only whole-folder listings are served)
    auto it = g_rsDirs.find(RsNorm(p.substr(0, s == std::wstring::npos ? 0 : s)));
    if (it == g_rsDirs.end()) return SetLastError(err), h;
    if (it->second.empty()) return SetLastError(ERROR_FILE_NOT_FOUND), INVALID_HANDLE_VALUE;
    auto* f = new RsFindH{&it->second, 0};
    RsFill(it->second[0], data);
    AcquireSRWLockExclusive(&g_rsFindLock);
    g_rsFinds.push_back(f);
    ReleaseSRWLockExclusive(&g_rsFindLock);
    if (InterlockedIncrement(&g_rsServed) <= 40)
        Log("reshade: listed %ls for ReShade from gh_files.txt (%zu entries; the sandbox said %lu)", name, it->second.size(), err);
    return HANDLE(f);
}
static HANDLE WINAPI Rs_FindFirst(LPCWSTR name, LPWIN32_FIND_DATAW data)
{
    return Rs_FindFirstEx(name, FindExInfoStandard, data, FindExSearchNameMatch, nullptr, 0);
}
static RsFindH* RsOurs(HANDLE h, bool remove)
{
    AcquireSRWLockExclusive(&g_rsFindLock);
    RsFindH* f = nullptr;
    for (size_t i = 0; i < g_rsFinds.size(); i++)
        if (HANDLE(g_rsFinds[i]) == h) {
            f = g_rsFinds[i];
            if (remove) g_rsFinds.erase(g_rsFinds.begin() + i);
            break;
        }
    ReleaseSRWLockExclusive(&g_rsFindLock);
    return f;
}
static BOOL WINAPI Rs_FindNext(HANDLE h, LPWIN32_FIND_DATAW data)
{
    RsFindH* f = RsOurs(h, false);
    if (!f) return o_FindNext(h, data);
    if (++f->i >= f->v->size()) return SetLastError(ERROR_NO_MORE_FILES), FALSE;
    RsFill((*f->v)[f->i], data);
    return TRUE;
}
static BOOL WINAPI Rs_FindClose(HANDLE h)
{
    if (RsFindH* f = RsOurs(h, true)) return delete f, TRUE;
    return o_FindClose(h);
}

// gh_files.txt: one line per entry, "D|F<tab>size<tab>last write (FILETIME)<tab>full path"
static void RsLoadListing(const wchar_t* path)
{
    FILE* f = nullptr;
    if (_wfopen_s(&f, path, L"rt, ccs=UTF-8") || !f) {
        Log("reshade: no %ls - start the game from GrayHorizon Settings so it lists the effects (ReShade finds none without it)", path);
        return;
    }
    wchar_t line[1200];
    size_t n = 0;
    while (fgetws(line, 1200, f)) {
        wchar_t* t1 = wcschr(line, L'\t');
        wchar_t* t2 = t1 ? wcschr(t1 + 1, L'\t') : nullptr;
        wchar_t* t3 = t2 ? wcschr(t2 + 1, L'\t') : nullptr;
        if (!t3) continue;
        std::wstring full = t3 + 1;
        while (!full.empty() && (full.back() == L'\n' || full.back() == L'\r')) full.pop_back();
        size_t s = full.find_last_of(L'\\');
        if (s == std::wstring::npos) continue;
        RsEnt e{full.substr(s + 1), line[0] == L'D' ? DWORD(FILE_ATTRIBUTE_DIRECTORY) : DWORD(FILE_ATTRIBUTE_ARCHIVE),
                _wcstoui64(t1 + 1, nullptr, 10), _wcstoui64(t2 + 1, nullptr, 10)};
        g_rsDirs[RsNorm(full.substr(0, s))].push_back(e);
        if (e.attr & FILE_ATTRIBUTE_DIRECTORY) g_rsDirs[RsNorm(full)];   // (an empty folder lists as empty)
        n++;
    }
    fclose(f);
    Log("reshade: %zu files / folders in %zu folders from %ls", n, g_rsDirs.size(), path);
}

// ReShade's imports of the search functions -> ours
static int RsPatchImports(HMODULE m)
{
    auto base = reinterpret_cast<BYTE*>(m);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    int n = 0;
    for (auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; imp++) {
        if (!imp->OriginalFirstThunk) continue;
        auto th = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
        for (auto o = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk); o->u1.AddressOfData; o++, th++) {
            if (IMAGE_SNAP_BY_ORDINAL(o->u1.Ordinal)) continue;
            const char* fn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + o->u1.AddressOfData)->Name;
            void* to = !strcmp(fn, "FindFirstFileExW") ? (void*)Rs_FindFirstEx
                     : !strcmp(fn, "FindFirstFileW")   ? (void*)Rs_FindFirst
                     : !strcmp(fn, "FindNextFileW")    ? (void*)Rs_FindNext
                     : !strcmp(fn, "FindClose")        ? (void*)Rs_FindClose : nullptr;
            if (!to) continue;
            if (!strcmp(fn, "FindFirstFileExW")) o_FindFirstEx = reinterpret_cast<FindFirstExFn>(th->u1.Function);
            if (!strcmp(fn, "FindNextFileW")) o_FindNext = reinterpret_cast<FindNextFn>(th->u1.Function);
            if (!strcmp(fn, "FindClose")) o_FindClose = reinterpret_cast<FindCloseFn>(th->u1.Function);
            DWORD old;
            VirtualProtect(&th->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
            th->u1.Function = reinterpret_cast<ULONGLONG>(to);
            VirtualProtect(&th->u1.Function, sizeof(void*), old, &old);
            n++;
        }
    }
    return n;
}

void GhReShadeLoad(const wchar_t* ini)
{
    int on = int(GetPrivateProfileIntW(L"settings", L"reshade", 0, ini));
    wchar_t mod[MAX_PATH], data[MAX_PATH], dll[MAX_PATH], json[MAX_PATH], base[MAX_PATH], list[MAX_PATH];
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&GhReShadeLoad), &self);
    GetModuleFileNameW(self, mod, MAX_PATH);
    *wcsrchr(mod, L'\\') = 0;
    wcscpy_s(data, ini);
    *wcsrchr(data, L'\\') = 0;
    swprintf_s(dll, L"%s\\d3d12.dll", mod);
    swprintf_s(json, L"%s\\ReShade\\GrayHorizon_ReShade_XR.json", mod);
    swprintf_s(base, L"%s\\ReShade", data);
    swprintf_s(list, L"%s\\gh_files.txt", base);
    bool proxy = GetFileAttributesW(dll) != INVALID_FILE_ATTRIBUTES;
    if (!on) {
        if (proxy) Log("reshade: off in gh3vr.ini, but %ls is there (ReShade?) - GrayHorizon Settings renames it when you Save", dll);
        return;
    }
    if (!proxy) {
        Log("reshade: NOT loaded - no %ls; start FH3 from GrayHorizon Settings (it puts ReShade there)", dll);
        return;
    }
    // the proxy: the game's own import (already mapped) - loading it by its full name gives that same module
    HMODULE m = LoadLibraryW(dll);
    if (!m || !GetProcAddress(m, "ReShadeVersion")) {
        Log("reshade: %ls is not ReShade (or did not load, error %lu) - ReShade off", dll, m ? 0ul : GetLastError());
        return;
    }
    g_reshade = m;
    CreateDirectoryW(base, nullptr);
    {
        wchar_t cfg[MAX_PATH];
        swprintf_s(cfg, L"%s\\ReShade.ini", base);
        RsDepthSetting(cfg, ini);   // (GrayHorizon Settings sets it too, before the game starts)
        RsPerformanceMode(base, ini);
    }
    RsLoadListing(list);
    int patched = RsPatchImports(g_reshade);
    // the OpenXR loader: our manifest (naming this module) as the layer - the file itself, no folder listing - the system one off
    if (GetFileAttributesW(json) != INVALID_FILE_ATTRIBUTES) {
        SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_reshade_1", L"1");
        // (a folder: the 1.0.22 loader FH3 ships lists every XR_API_LAYER_PATH entry as a folder - a file's name made it throw,
        // xrCreateInstance -2, 11-17; the sandbox lets the folder be listed after all)
        wchar_t jdir[MAX_PATH];
        wcscpy_s(jdir, json);
        *wcsrchr(jdir, L'\\') = 0;
        SetEnvironmentVariableW(L"XR_API_LAYER_PATH", jdir);
        SetEnvironmentVariableW(L"XR_ENABLE_API_LAYERS", L"XR_APILAYER_reshade");
    } else {
        Log("reshade: no %ls - ReShade will only show on the monitor (start FH3 from GrayHorizon Settings)", json);
    }
    Log("reshade: proxy %ls in use (ReShade folder %ls); %d search imports answered from the listing", dll, base, patched);
    rsmon::Install(ini);
}
#else
// ReShade's OpenXR layer for this game only (2026-11-20): GrayHorizon switched the system entry off in the registry because
// ReShade crashed other SteamVR games, and the headset then got no effects. As in FH3, a manifest of ours (absolute
// library_path = the ReShade64.dll already loaded, so one module in both roles) is enabled as an explicit layer for this
// process (XR_API_LAYER_PATH = its folder, XR_ENABLE_API_LAYERS), and the system entry is switched off for this process
// (its disable_environment), so it can never load twice whatever the registry says.
static void RsAppendEnv(const wchar_t* name, const wchar_t* value)
{
    wchar_t cur[4096] = L"";
    DWORD n = GetEnvironmentVariableW(name, cur, 4096);
    if (n && n < 4096 && cur[0]) {
        if (wcsstr(cur, value)) return;
        wcscat_s(cur, L";");
        wcscat_s(cur, value);
        SetEnvironmentVariableW(name, cur);
    } else {
        SetEnvironmentVariableW(name, value);
    }
}
static void RsOwnXrLayer(const wchar_t* dll, const wchar_t* base)
{
    wchar_t dir[MAX_PATH], json[MAX_PATH];
    swprintf_s(dir, L"%s\\ReShadeXR", base);
    CreateDirectoryW(dir, nullptr);
    swprintf_s(json, L"%s\\GrayHorizon_ReShade_XR.json", dir);
    // library_path with each backslash doubled (JSON), as UTF-8
    std::wstring esc;
    for (const wchar_t* p = dll; *p; p++) {
        if (*p == L'\\' || *p == L'"') esc += L'\\';
        esc += *p;
    }
    wchar_t text[2048];
    swprintf_s(text,
               L"{\r\n  \"file_format_version\": \"1.0.0\",\r\n  \"api_layer\": {\r\n    \"name\": \"XR_APILAYER_reshade\",\r\n"
               L"    \"library_path\": \"%s\",\r\n    \"api_version\": \"1.0\",\r\n    \"implementation_version\": \"2\",\r\n"
               L"    \"description\": \"ReShade, enabled for this game only by GrayHorizon\"\r\n  }\r\n}\r\n",
               esc.c_str());
    char utf8[4096];
    int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, sizeof(utf8), nullptr, nullptr);
    HANDLE f = CreateFileW(json, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD w = 0;
    bool ok = f != INVALID_HANDLE_VALUE && len > 1 && WriteFile(f, utf8, DWORD(len - 1), &w, nullptr) && w == DWORD(len - 1);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    if (!ok) {
        Log("reshade: could not write %ls (error %lu) - the headset gets ReShade only if its layer is on in the registry",
            json, GetLastError());
        return;
    }
    SetEnvironmentVariableW(L"DISABLE_XR_APILAYER_reshade_1", L"1");
    RsAppendEnv(L"XR_API_LAYER_PATH", dir);
    RsAppendEnv(L"XR_ENABLE_API_LAYERS", L"XR_APILAYER_reshade");
    Log("reshade: OpenXR layer enabled for this game only (%ls); the system entry is not used, on or off", json);
}

// Game Pass (2026-11-26): ReShade's folder is our data folder (Documents\GrayHorizon\FHx), but a player with no other ReShade
// install runs ReShade's setup on the Game Pass game itself. In OpenXR mode the setup writes no proxy DLL there, only
// ReShade.ini, ReShadePreset.ini and reshade-shaders next to the exe (the Content folder), which were then ignored. So:
// with no reshade-shaders in the data folder, ReShade.ini's search paths go to the game folder's (only while they are
// still the default ones); with no preset in the data folder, the game folder's is copied there once (ReShade saves
// overlay changes into it, and the game folder may not take writes).
static void RsAdoptGameFolder(const wchar_t* base, const wchar_t* exe, const wchar_t* cfg)
{
    wchar_t mine[MAX_PATH], theirs[MAX_PATH];
    swprintf_s(mine, L"%s\\reshade-shaders", base);
    swprintf_s(theirs, L"%s\\reshade-shaders", exe);
    if (GetFileAttributesW(mine) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(theirs) != INVALID_FILE_ATTRIBUTES) {
        wchar_t cur[MAX_PATH * 2] = L"";
        GetPrivateProfileStringW(L"GENERAL", L"EffectSearchPaths", L"", cur, MAX_PATH * 2, cfg);
        if (!cur[0] || !_wcsicmp(cur, L".\\reshade-shaders\\Shaders\\**")) {
            wchar_t fx[MAX_PATH + 32], tex[MAX_PATH + 32];
            swprintf_s(fx, L"%s\\Shaders\\**", theirs);
            swprintf_s(tex, L"%s\\Textures\\**", theirs);
            WritePrivateProfileStringW(L"GENERAL", L"EffectSearchPaths", fx, cfg);
            WritePrivateProfileStringW(L"GENERAL", L"TextureSearchPaths", tex, cfg);
            Log("reshade: no reshade-shaders in %ls - using the game folder's (%ls), where ReShade's setup put them", base, theirs);
        }
    }
    swprintf_s(mine, L"%s\\ReShadePreset.ini", base);
    swprintf_s(theirs, L"%s\\ReShadePreset.ini", exe);
    if (GetFileAttributesW(mine) == INVALID_FILE_ATTRIBUTES && GetFileAttributesW(theirs) != INVALID_FILE_ATTRIBUTES)
        Log("reshade: preset copied from the game folder (%ls) to %ls: %s", theirs, mine,
            CopyFileW(theirs, mine, TRUE) ? "done" : "FAILED");
}

void GhReShadeLoad(const wchar_t* ini)
{
    int on = int(GetPrivateProfileIntW(L"settings", L"reshade", -1, ini));
    if (on < 0) on = int(GetPrivateProfileIntW(L"debug", L"reshade", 0, ini));   // the FH4 test build's key
    if (!on) return;
    wchar_t dll[MAX_PATH];
    GetPrivateProfileStringW(L"settings", L"reshade_dll", L"C:\\ProgramData\\ReShade\\ReShade64.dll", dll, MAX_PATH, ini);
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) {
        Log("reshade: NOT loaded - %ls is missing; install ReShade and tick the OpenXR option for this game", dll);
        return;
    }
    HMODULE d3d = GetModuleHandleW(L"d3d12.dll");
    wchar_t d3dPath[MAX_PATH] = L"(not loaded yet)";
    if (d3d) {
        GetModuleFileNameW(d3d, d3dPath, MAX_PATH);
        if (!wcsstr(_wcslwr(d3dPath), L"\\system32\\")) {
            Log("reshade: NOT loaded - d3d12.dll is already a proxy (%ls); remove it (ReShade is loaded by GrayHorizon)", d3dPath);
            return;
        }
    }
    // the folder ReShade.ini, the shaders, presets and its log live in
    wchar_t exe[MAX_PATH], base[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    *wcsrchr(exe, L'\\') = 0;
    wcscpy_s(base, ini);
    *wcsrchr(base, L'\\') = 0;
    GetPrivateProfileStringW(L"settings", L"reshade_folder", base, base, MAX_PATH, ini);
    bool own = _wcsicmp(base, exe) != 0;   // Game Pass (data folder) or chosen: tell ReShade
    if (own) SetEnvironmentVariableW(L"RESHADE_BASE_PATH_OVERRIDE", base);
    wchar_t cfg[MAX_PATH];
    swprintf_s(cfg, L"%s\\ReShade.ini", base);
    if (GetFileAttributesW(cfg) == INVALID_FILE_ATTRIBUTES) {
        if (!own) {
            Log("reshade: NOT loaded - no ReShade.ini in %ls; run ReShade's setup for this game with the OpenXR option", base);
            return;
        }
        // our data folder: a minimal ReShade.ini, so the shaders can simply be copied next to it (or ReShade's setup run
        // on the game: RsAdoptGameFolder below then points it at the game folder's)
        WritePrivateProfileStringW(L"GENERAL", L"EffectSearchPaths", L".\\reshade-shaders\\Shaders\\**", cfg);
        WritePrivateProfileStringW(L"GENERAL", L"TextureSearchPaths", L".\\reshade-shaders\\Textures\\**", cfg);
        WritePrivateProfileStringW(L"INPUT", L"KeyOverlay", L"36,0,0,0", cfg);
        Log("reshade: made %ls (put reshade-shaders next to it)", cfg);
    }
    if (own) RsAdoptGameFolder(base, exe, cfg);
    RsDepthSetting(cfg, ini);
    g_reshade = LoadLibraryW(dll);
    DWORD err = g_reshade ? 0 : GetLastError();
    Log("reshade: %ls %s (error %lu, %s); ReShade folder %ls%s; d3d12.dll %ls", dll, g_reshade ? "loaded" : "FAILED", err,
        g_reshade && GetProcAddress(g_reshade, "ReShadeVersion") ? "ReShade export found" : "no ReShade export", base,
        own ? " (RESHADE_BASE_PATH_OVERRIDE)" : "", d3dPath);
    if (g_reshade) {
        RsOwnXrLayer(dll, base);
        rsmon::Install(ini);
    }
}
#endif   // GH_RESHADE_SANDBOX
#endif   // GH_RESHADE_LOADER

#ifdef GH_RESHADE_XR
bool g_rsMode;                                   // ReShade was loaded by GhReShadeLoad
PFN_xrAcquireSwapchainImage o_xrAcquire;
PFN_xrWaitSwapchainImage o_xrWait;
PFN_xrReleaseSwapchainImage o_xrRelease;
struct RsTrack { XrSwapchain h; std::vector<ID3D12Resource*> img; std::vector<bool> psr; std::vector<uint32_t> acquired; uint32_t waited; };
RsTrack g_rsTrack[4];                            // left / right eye, plain left / right
ID3D12CommandAllocator* g_rsAlloc[8];
ID3D12GraphicsCommandList* g_rsList;
ID3D12Fence* g_rsFence;
UINT64 g_rsFenceVal[8], g_rsNext = 1;
HANDLE g_rsEvt;
SRWLOCK g_rsLock = SRWLOCK_INIT;

RsTrack* RsFind(XrSwapchain h)
{
    if (!h) return nullptr;
    const Swap* s = nullptr;
    int slot = -1;
    if (h == g_swap[0].h) s = &g_swap[0], slot = 0;
    else if (h == g_swap[1].h) s = &g_swap[1], slot = 1;
    else if (h == g_plainSwap[0].h) s = &g_plainSwap[0], slot = 2;
    else if (h == g_plainSwap[1].h) s = &g_plainSwap[1], slot = 3;
    // A runtime may hand out a destroyed swapchain's handle again (SteamVR, live headset size 2026-12-04: the plain views
    // made again got the old handles, and the barrier went to the old, freed images - a driver crash). So a track counts
    // only while its images are still that swapchain's.
    for (auto& t : g_rsTrack)
        if (t.h == h) {
            if (s && !s->images.empty() && s->images.size() == t.img.size() && s->images[0].texture == t.img[0]) return &t;
            t.h = XR_NULL_HANDLE;   // stale: learnt again below (or nothing, for a handle no longer ours)
        }
    // first sight of a projection swapchain: learn its images
    if (!s || s->images.empty()) return nullptr;
    RsTrack& t = g_rsTrack[slot];
    t.h = h;
    t.img.clear();
    for (auto& i : s->images) t.img.push_back(i.texture);
    t.psr.assign(t.img.size(), false);
    t.acquired.clear();
    t.waited = 0;
    Log("reshade: projection swapchain %d tracked (%zu images)", slot, t.img.size());
    return &t;
}

void RsBarrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    if (!g_rsList) {
        for (auto& a : g_rsAlloc)
            if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return;
        if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_rsAlloc[0], nullptr, IID_PPV_ARGS(&g_rsList))))
            return;
        g_rsList->Close();
        g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_rsFence));
        g_rsEvt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (!g_rsFence) return;
    int slot = int(g_rsNext % 8);
    if (g_rsFence->GetCompletedValue() < g_rsFenceVal[slot]) {
        g_rsFence->SetEventOnCompletion(g_rsFenceVal[slot], g_rsEvt);
        WaitForSingleObject(g_rsEvt, 1000);
    }
    g_rsAlloc[slot]->Reset();
    g_rsList->Reset(g_rsAlloc[slot], nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    g_rsList->ResourceBarrier(1, &b);
    if (GhCloseList(g_rsList, "the mod's ReShade barrier list")) {   // GitHub #27
        ID3D12CommandList* l = g_rsList;
        g_queue->ExecuteCommandLists(1, &l);
        GhDevCheck("the mod's ReShade barrier list");
    }
    g_rsFenceVal[slot] = g_rsNext;
    g_queue->Signal(g_rsFence, g_rsNext++);
}

XrResult XRAPI_CALL Rs_xrAcquire(XrSwapchain h, const XrSwapchainImageAcquireInfo* ai, uint32_t* idx)
{
    XrResult r = o_xrAcquire(h, ai, idx);
    if (XR_SUCCEEDED(r)) {
        AcquireSRWLockExclusive(&g_rsLock);
        if (RsTrack* t = RsFind(h)) t->acquired.push_back(*idx);
        ReleaseSRWLockExclusive(&g_rsLock);
    }
    return r;
}

XrResult XRAPI_CALL Rs_xrWait(XrSwapchain h, const XrSwapchainImageWaitInfo* wi)
{
    XrResult r = o_xrWait(h, wi);
    if (r == XR_SUCCESS) {
        AcquireSRWLockExclusive(&g_rsLock);
        RsTrack* t = RsFind(h);
        if (t && t->waited < t->acquired.size()) {
            uint32_t i = t->acquired[t->waited++];
            if (i < t->img.size() && t->psr[i]) {
                RsBarrier(t->img[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
                t->psr[i] = false;
            }
        }
        ReleaseSRWLockExclusive(&g_rsLock);
    }
    return r;
}

XrResult XRAPI_CALL Rs_xrRelease(XrSwapchain h, const XrSwapchainImageReleaseInfo* ri)
{
    AcquireSRWLockExclusive(&g_rsLock);
    RsTrack* t = RsFind(h);
    if (t && !t->acquired.empty()) {
        uint32_t i = t->acquired.front();
        t->acquired.erase(t->acquired.begin());
        if (t->waited) t->waited--;
        if (i < t->img.size() && !t->psr[i]) {
            RsBarrier(t->img[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            t->psr[i] = true;
        }
    }
    ReleaseSRWLockExclusive(&g_rsLock);
    return o_xrRelease(h, ri);
}

// ReShade's OpenXR layer (6.9) keeps the swapchains in a fixed table of 16 (lockfree_linear_map<XrSwapchain, ..., 16>):
// a 17th is made but not recorded, and the first acquire on it reads through a null dispatch table (FH5 Steam
// 2026-12-16: a live resize made the new eye and flat-screen images before the old ones went - ReShade64.dll+0x1DCEE8,
// read of 0xD8 = the table's xrAcquireSwapchainImage). With ReShade, a 17th is refused here the way a runtime refuses at
// its own limit (XR_ERROR_LIMIT_REACHED): MakeSwapRoom then lets the retired ones go first, as for SteamVR's limit.
volatile LONG g_rsSwapLive;
const LONG kRsSwapMax = 16;
PFN_xrCreateSwapchain o_xrCreateSc;
PFN_xrDestroySwapchain o_xrDestroySc;
XrResult XRAPI_CALL Rs_xrCreateSc(XrSession s, const XrSwapchainCreateInfo* ci, XrSwapchain* h)
{
    if (g_rsSwapLive >= kRsSwapMax) {
        static int said;
        if (said++ < 10) Log("reshade: swapchain %ux%u not made - ReShade's OpenXR layer has room for %ld (it would not know it)",
                             ci ? ci->width : 0, ci ? ci->height : 0, kRsSwapMax);
        return XR_ERROR_LIMIT_REACHED;
    }
    XrResult r = o_xrCreateSc(s, ci, h);
    if (XR_SUCCEEDED(r)) InterlockedIncrement(&g_rsSwapLive);
    return r;
}
XrResult XRAPI_CALL Rs_xrDestroySc(XrSwapchain h)
{
    if (h && InterlockedDecrement(&g_rsSwapLive) < 0) InterlockedExchange(&g_rsSwapLive, 0);   // (ReShade forgets it either way)
    return o_xrDestroySc(h);
}

void RsInstall()
{
    g_rsMode = GhReShadeModule() != nullptr;
    if (!g_rsMode) return;
    o_xrAcquire = p_xrAcquireSwapchainImage, p_xrAcquireSwapchainImage = Rs_xrAcquire;
    o_xrCreateSc = p_xrCreateSwapchain, p_xrCreateSwapchain = Rs_xrCreateSc;   // (ReShade's 16-swapchain table)
    o_xrDestroySc = p_xrDestroySwapchain, p_xrDestroySwapchain = Rs_xrDestroySc;
    o_xrWait = p_xrWaitSwapchainImage, p_xrWaitSwapchainImage = Rs_xrWait;
    o_xrRelease = p_xrReleaseSwapchainImage, p_xrReleaseSwapchainImage = Rs_xrRelease;
    Log("reshade: on - eye images go back to the runtime in PIXEL_SHADER_RESOURCE for ReShade's OpenXR layer");
}

// Init: the session's device from the game's queue (ReShade's wrapper; the layer looks for the wrapped device)
bool RsSessionDevice()
{
    if (!g_rsMode || !g_queue || FAILED(g_queue->GetDevice(IID_PPV_ARGS(&g_dev)))) return false;
    Log("reshade: session device %p and queue %p taken from the game's queue", (void*)g_dev, (void*)g_queue);
    return true;
}
// Half rate (2026-11-21): ReShade applies its effects IN PLACE to each eye's most recently released image at every
// xrEndFrame. At half rate one eye is drawn per refresh and the other gets the frame-generation picture - but when frame
// generation skips a frame (about once a minute while driving), or is off, the other eye gets nothing new, and ReShade
// ran its effects again over the image it had already done: twice the HDR / sharpening for that frame. That was GrayHorizon's
// occasional white flash in one eye (FH4, FakeHDR + Tonemap); without frame generation it happened on every frame.
// Now each drawn eye is also copied clean, before ReShade sees it, and an eye with no new picture this refresh gets that
// copy in a fresh image of its swapchain, so ReShade always works on a clean picture.
ID3D12Resource* g_rsClean[2];
bool g_rsCleanHave[2];
LONG64 g_rsRefreshed;
void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to);

// CopyBackBuffer: the drawn eye image, in RENDER_TARGET, recorded on g_list
void RsKeepClean(ID3D12Resource* img, int eye)
{
    if (!g_rsMode || !g_halfPace || g_plain || eye < 0 || eye > 1 || !img) return;
    D3D12_RESOURCE_DESC d = img->GetDesc();
    if (g_rsClean[eye]) {
        D3D12_RESOURCE_DESC c = g_rsClean[eye]->GetDesc();
        if (c.Width != d.Width || c.Height != d.Height || c.Format != d.Format) {
#ifdef GH_HAS_RETIRE
            DxRetire(g_rsClean[eye]);   // released some frames later (live headset size: until 12-04 one leaked per change, 2 x 50 MB)
#endif
            g_rsClean[eye] = nullptr;   // (a new session size: the old one may still be in flight, so it is not released at once)
            g_rsCleanHave[eye] = false;
        }
    }
    if (!g_rsClean[eye]) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                  IID_PPV_ARGS(&g_rsClean[eye])))) {
            g_rsClean[eye] = nullptr;
            return;
        }
        Log("reshade: half rate - clean copy of eye %d (%llux%u) so ReShade never runs twice over one picture", eye,
            (unsigned long long)d.Width, d.Height);
    }
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_list->CopyResource(g_rsClean[eye], img);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_rsCleanHave[eye] = true;
}

// the submit: this eye had no new picture this refresh (frame generation skipped or off) - its clean copy in a new image
void RsRefreshEye(int eye)
{
    if (!g_rsMode || !g_halfPace || g_plain || eye < 0 || eye > 1 || !g_rsCleanHave[eye] || !g_swap[eye].h) return;
    uint32_t idx = 0;
    if (XR_FAILED(p_xrAcquireSwapchainImage(g_swap[eye].h, nullptr, &idx))) return;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    if (XR_FAILED(p_xrWaitSwapchainImage(g_swap[eye].h, &wi)) || idx >= g_swap[eye].images.size()) {
        p_xrReleaseSwapchainImage(g_swap[eye].h, &ri);
        return;
    }
    int slot = int(g_copyCount++ % kFrames);
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_fenceEvt);
        WaitForSingleObject(g_fenceEvt, 1000);
    }
    g_alloc[slot]->Reset();
    g_list->Reset(g_alloc[slot], nullptr);
    ID3D12Resource* img = g_swap[eye].images[idx].texture;
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(g_rsClean[eye], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_list->CopyResource(img, g_rsClean[eye]);
    Barrier(g_rsClean[eye], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (GhCloseList(g_list, "the mod's ReShade clean-copy list")) {   // GitHub #27
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck("the mod's ReShade clean-copy list");
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    p_xrReleaseSwapchainImage(g_swap[eye].h, &ri);
    LONG64 n = ++g_rsRefreshed;
    if (n <= 3 || n % 5000 == 0)
        Log("reshade: eye %d had no new picture - its clean copy resubmitted (%lld times so far)", eye, n);
}
#endif   // GH_RESHADE_XR
