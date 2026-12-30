// D3D12/DXGI hooks: IDXGISwapChain::Present / ResizeBuffers and
// ID3D12CommandQueue::ExecuteCommandLists.
//
// We build a throwaway device + queue + swapchain to learn the vtable addresses inside
// the system DXGI / D3D12 runtime DLLs, then redirect those shared vtable slots. Every
// object of those classes (including the game's) goes through us; FH4's own code and
// data are never touched. Requires ReShade's d3d12.dll proxy to be disabled.
#include <map>
#include <windows.h>
#include <shlobj.h>   // FH3: FOLDERID_ProgramData (DlssInitNgx)
#include <pdh.h>
#include <pdhmsg.h>
#include <string>
#pragma comment(lib, "pdh.lib")
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <unordered_map>
#include <vector>
#include <type_traits>
#include <intrin.h>
#include "xrshared.h"
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers.h>
#include <api/include/ffx_api.h>
#include <api/include/dx12/ffx_api_dx12.h>
#include <upscalers/include/ffx_upscale.h>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

void FxLog(const char* fmt, ...);   // camhook.cpp
void DxHudLayerGameResized(unsigned lw, unsigned lh);   // below (live render size)
void XrFramePresentEnter();          // xrhook.cpp: frame timing for the 5 s report
void XrFrameMark(int bucket);
void XrFramePresentReturn();
void DxOutputResized(unsigned w, unsigned h);           // below (live headset image size)
void DxGraveTick();   // below
void DxRetire(ID3D12Resource* r);   // below
bool ExpoGamePaused();               // camhook.cpp: the game's pause flag (ghexpo_dx.inc's scene-black log)
void GhCpuSample(int what);         // camhook.cpp (ghcpu.inc): 1 = submit thread, 2 = present thread
#define Log FxLog
void XrOnPresent(IDXGISwapChain* sc, ID3D12CommandQueue* gameQueue);   // xrhook.cpp
void DxDebugAttach(ID3D12CommandQueue* q);   // below: FH3 d3d_debug=1, the debug layer's errors into the log
void XrOnResize();
void XrOnResizeTo(UINT w, UINT h);

volatile int g_foveated;   // 0 off, 1 quality, 2 balanced, 3 performance (gh3vr.ini foveated, Alt+F17)

namespace {

using ExecFn = void(STDMETHODCALLTYPE*)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
ExecFn o_Exec;

// --- performance measurement ---------------------------------------------------------------
// GPU time of our own passes (timestamp pairs, read back 64 uses later) and the GPU's busy
// percentage from NVML (nvml.dll ships with the NVIDIA driver), both in the 5 s report.
struct GpuTimer {
    static constexpr UINT kSlots = 128;
    ID3D12QueryHeap* qh;
    ID3D12Resource* rb;
    UINT64* map;
    bool failed, pending[kSlots];
    UINT n;
    double freq;
    double sumMs, maxMs;
    LONG count;
    double perfSum;   // the same, for the performance windows (DxPerfUpscaleTake)
    LONG perfN;

    // returns the slot to pass to End, or -1
    int Begin(ID3D12GraphicsCommandList* l, ID3D12CommandQueue* q)
    {
        if (failed) return -1;
        if (!qh) {
            ID3D12Device* dev = nullptr;
            UINT64 f = 0;
            if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev))) || !q || FAILED(q->GetTimestampFrequency(&f)) || !f) {
                if (dev) dev->Release();
                failed = true;
                return -1;
            }
            freq = double(f);
            D3D12_QUERY_HEAP_DESC hd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kSlots * 2, 0};
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
            D3D12_RESOURCE_DESC bd{};
            bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            bd.Width = kSlots * 16;
            bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
            bd.SampleDesc.Count = 1;
            bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            bool ok = SUCCEEDED(dev->CreateQueryHeap(&hd, IID_PPV_ARGS(&qh))) &&
                      SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd,
                                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb))) &&
                      SUCCEEDED(rb->Map(0, nullptr, reinterpret_cast<void**>(&map)));
            dev->Release();
            if (!ok) {
                failed = true;
                return -1;
            }
        }
        UINT i = n++ % kSlots;
        UINT old = (i + kSlots / 2) % kSlots;   // written 64 uses ago: long finished
        if (pending[old]) {
            pending[old] = false;
            UINT64 a = map[old * 2], b = map[old * 2 + 1];
            if (b > a) {
                double ms = double(b - a) * 1000.0 / freq;
                if (ms < 100.0) {
                    sumMs += ms;
                    if (ms > maxMs) maxMs = ms;
                    count++;
                    perfSum += ms;
                    perfN++;
                }
            }
        }
        l->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, i * 2);
        return int(i);
    }
    void End(ID3D12GraphicsCommandList* l, int i)
    {
        if (i < 0) return;
        l->EndQuery(qh, D3D12_QUERY_TYPE_TIMESTAMP, i * 2 + 1);
        l->ResolveQueryData(qh, D3D12_QUERY_TYPE_TIMESTAMP, i * 2, 2, rb, UINT64(i) * 16);
        pending[i] = true;
    }
    // "1.23 ms avg / 1.80 max (N)" and reset
    void Take(char* out, size_t cap)
    {
        if (count) sprintf_s(out, cap, "%.2f ms avg / %.2f max over %ld", sumMs / count, maxMs, count);
        else strcpy_s(out, cap, failed ? "timer failed" : "no samples");
        sumMs = maxMs = 0;
        count = 0;
    }
};
GpuTimer g_tmUpscale, g_tmTaa, g_tmEval, g_tmHud;

// NVML GPU utilization, sampled every 250 ms from Present
struct NvmlUtil { unsigned gpu, memory; };
using NvmlInitFn = int(__cdecl*)();
using NvmlHandleFn = int(__cdecl*)(unsigned, void**);
using NvmlUtilFn = int(__cdecl*)(void*, NvmlUtil*);
NvmlUtilFn g_nvmlUtil;
void* g_nvmlDev;
bool g_nvmlTried;
ULONGLONG g_nvmlLast;
volatile LONG g_gpuNow = -1;   // the latest GPU load reading, percent (-1 = none)
double g_gpuUtilSum;
LONG g_gpuUtilN;
unsigned g_gpuUtilMax;

double g_perfGpuSum;
LONG g_perfGpuN;
unsigned g_perfGpuMax;

// GPU load from Windows' own counters, for cards without NVML (AMD, Intel): "GPU Engine ... Utilization
// Percentage" of the 3D engines, summed over all processes per adapter engine as Task Manager does, the busiest
// one. Read once a second on its own thread - listing the instances takes too long for the Present thread.
volatile LONG g_winGpu = -1;   // percent; -1 = no reading yet
DWORD WINAPI WinGpuThread(void*)
{
    PDH_HQUERY q = nullptr;
    PDH_HCOUNTER c = nullptr;
    if (PdhOpenQueryW(nullptr, 0, &q) != ERROR_SUCCESS ||
        PdhAddEnglishCounterW(q, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &c) != ERROR_SUCCESS) {
        Log("perf: Windows GPU counters not available - no GPU load in the report");
        return 0;
    }
    PdhCollectQueryData(q);
    Log("perf: GPU load from the Windows counters");
    std::vector<uint8_t> buf;
    for (;;) {
        Sleep(1000);
        if (PdhCollectQueryData(q) != ERROR_SUCCESS) continue;
        DWORD size = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, nullptr) != PDH_MORE_DATA || !size) continue;
        buf.resize(size);
        auto* it = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
        if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &size, &count, it) != ERROR_SUCCESS) continue;
        std::unordered_map<std::wstring, double> sum;   // per adapter engine ("luid_..._eng_N_engtype_3D")
        for (DWORD i = 0; i < count; i++) {
            const wchar_t* key = it[i].szName ? wcsstr(it[i].szName, L"luid_") : nullptr;
            DWORD st = it[i].FmtValue.CStatus;
            if (key && (st == PDH_CSTATUS_VALID_DATA || st == PDH_CSTATUS_NEW_DATA)) sum[key] += it[i].FmtValue.doubleValue;
        }
        double best = 0;
        for (auto& kv : sum) best = (std::max)(best, kv.second);
        g_winGpu = LONG((std::min)(best, 100.0) + 0.5);
    }
}

#include "ghgputemp.inc"   // GPU temperature (2026-12-22)

void GpuUtilSample(ID3D12CommandQueue* queue)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_nvmlLast < 250) return;
    g_nvmlLast = now;
    if (!g_nvmlTried) {
        g_nvmlTried = true;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        // gpu_counter=1: Windows' counters on an NVIDIA card too (to compare the two readings)
        bool win = GetPrivateProfileIntW(L"settings", L"gpu_counter", 0, ini) != 0;
        HMODULE m = win ? nullptr : LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (m) {
            auto init = reinterpret_cast<NvmlInitFn>(GetProcAddress(m, "nvmlInit_v2"));
            auto get = reinterpret_cast<NvmlHandleFn>(GetProcAddress(m, "nvmlDeviceGetHandleByIndex_v2"));
            auto util = reinterpret_cast<NvmlUtilFn>(GetProcAddress(m, "nvmlDeviceGetUtilizationRates"));
            if (init && get && util && init() == 0 && get(0, &g_nvmlDev) == 0) g_nvmlUtil = util;
        }
        if (g_nvmlUtil) Log("perf: NVML ready (GPU load in the report)");
        else if (HANDLE t = CreateThread(nullptr, 0, WinGpuThread, nullptr, 0, nullptr)) CloseHandle(t);
    }
    NvmlUtil u{};
    bool have = g_nvmlUtil && g_nvmlUtil(g_nvmlDev, &u) == 0;
    if (!have && !g_nvmlUtil && g_winGpu >= 0) u.gpu = unsigned(g_winGpu), have = true;
    if (have) {
        g_gpuNow = LONG(u.gpu);
        g_gpuUtilSum += u.gpu;
        g_gpuUtilN++;
        if (u.gpu > g_gpuUtilMax) g_gpuUtilMax = u.gpu;
        g_perfGpuSum += u.gpu;
        g_perfGpuN++;
        if (u.gpu > g_perfGpuMax) g_perfGpuMax = u.gpu;
    }
    GpuTempSample(queue);
}

// --- foveated rendering ------------------------------------------------------------------
// Variable rate shading (D3D12 VRS tier 2): while the game draws into a full-resolution
// render target during a stereo frame, a per-eye shading-rate image makes the GPU shade the
// periphery in 2x2 / 4x4 pixel blocks. The rate depends on the angle from the eye's forward
// direction, from the frustum that frame is rendered with (XrPeekRenderFrame), so the sharp
// area sits where each eye looks. The swapchain back buffers (final image + HUD), smaller
// targets (mirrors, half-res passes) and flat/menu frames are never touched.
using OMSetRTFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL,
                                           const D3D12_CPU_DESCRIPTOR_HANDLE*);
using CreateRTVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_RENDER_TARGET_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                  D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);
constexpr int SLOT_OMSETRT = 46, SLOT_CREATERTV = 20, SLOT_COPYDESCSIMPLE = 24;
OMSetRTFn o_OMSetRT;
CreateRTVFn o_CreateRTV;
CopyDescSimpleFn o_CopyDescSimple;

struct RtvInfo { UINT w, h; ID3D12Resource* res; UINT fmt, samples; D3D12_RENDER_TARGET_VIEW_DESC vd; bool hasVd; };
// OpenXR Toolkit (2026-11-14, openxr_toolkit=1): the Toolkit hooks OMSetRenderTargets even with every feature off, and
// finds the texture behind each RTV in a list it fills from CreateRenderTargetView only. The game fills RTV slots by
// copying (CopyDescriptors*), so after a resize (going into VR) its list held freed textures and it crashed using one
// (FH6 11-14: AV in XR_APILAYER_MBUCCHIA_toolkit.dll+0x939F9, AddRef of a freed texture). With the Toolkit allowed, each
// RTV the game copies is made again in place with CreateRenderTargetView (the same view) so the Toolkit sees it.
volatile bool g_rtvResync;
void RtvResync(ID3D12Device* d, UINT n, const SIZE_T* dst, const SIZE_T* src);   // below
void RtvResyncPre(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src);
SRWLOCK g_rtvLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, RtvInfo> g_rtv;      // RTV descriptor -> what it points at
std::unordered_map<SIZE_T, RtvInfo> g_dsv;      // DSV descriptor -> what it points at (frame capture)
UINT g_rtvInc, g_dsvInc;

volatile UINT g_rtW, g_rtH;                     // game swapchain = full render resolution
ID3D12Resource* volatile g_backBuf[4];          // compared only, never used
// --- HUD layer (hud_layer=1; from the FH6 / FH5 mods, 2026-10-03) --------------------------------
// FH4 draws its UI straight into the swapchain's back buffer, in one command list. While it is
// recorded the UI renderer sets its projection per phase: fov 2.3 for the world-space UI (name
// tags, markers; one part with the depth buffer), then fov 0.5 for the flat HUD (frame captures
// 2026-10-01). The flat phase's binds of the back buffer are redirected to a transparent
// texture of ours of the same size: the HUD alone, with its own alpha, the same for both eyes.
// xrhook cuts the floating panels from it and lays it over each eye image.
ID3D12Resource* volatile g_uiLayer;
ID3D12DescriptorHeap* g_uiHeap;
D3D12_CPU_DESCRIPTOR_HANDLE g_uiRtv;
volatile bool g_uiReady;
bool g_uiOn = true;            // gh3vr.ini hud_layer
int g_uiAlpha = 1;             // gh3vr.ini hud_layer_alpha: 0 additive, 1 the layer's alpha, 2 its square root
UINT g_uiW, g_uiH, g_uiLW, g_uiLH;   // layer size (= headset image), game render size
inline bool UiScaled() { return g_uiW != g_uiLW || g_uiH != g_uiLH; }   // an upscaler is in use
volatile ULONGLONG g_uiRedirMs;
extern volatile LONG64 g_totalPresents;
volatile LONG64 g_uiExecAt = -1;   // g_totalPresents when a list that redrew the HUD layer was last executed
volatile LONG g_uiRedirs, g_uiNoSlot, g_uiWorldBinds;
// this thread's UI phase: the fov of its last UI projection call at the screen's aspect since
// it last reset a command list (0 = none: the tone-map list binds the same buffer)
thread_local float t_uiFov;
// this thread's UI phase draws world-anchored UI (UiWorldPhase)
thread_local bool t_uiWorld;
// FH3 diagnostics (2026-10-28): the flat-HUD phase was seen (fov 0.29 - 0.93) but no flat-HUD bind ever matched the
// redirect. t_uiAny: this thread's list has had a UI phase of any kind; its binds go into the log (the first 60).
thread_local bool t_uiAny;
volatile LONG g_uiBindLogs;
// Tag layer: the world-space UI (name tags, markers) at the game size - see tools/patch_tag_layer_fh4.py
ID3D12Resource* volatile g_wuLayer;
D3D12_CPU_DESCRIPTOR_HANDLE g_wuRtv;
volatile LONG g_wuOn = 1;          // gh3vr.ini tag_layer (re-read every 5 s)
volatile LONG g_wuRedirs, g_wuUsed;
volatile LONG64 g_wuExecAt = -1;   // g_totalPresents when a list that redrew the tag layer was last executed
struct UiList {
    ID3D12GraphicsCommandList* volatile list;
    bool redirected, cleared;
    bool wRedirected, wCleared;  // the same for the tag layer
    UINT nvp, nsc;               // the game's own viewport / scissor on this list (scaled layer only)
    D3D12_VIEWPORT vp[16];
    D3D12_RECT sc[16];
};
// FH3: 256, not 16 - FH3 keeps far more command lists in flight (each held until its next Reset), so the 16 were full
// most of the time ("no slot" ~2800 per 5 s, 2026-10-28): only about one frame in three got its HUD into the layer, and
// the HUD flickered. (The markers, drawn into the picture, did not.)
UiList g_uiLists[256];
UiList* UiFind(ID3D12GraphicsCommandList* cl);
// --- scaled layer (upscaler on): the game renders smaller than the headset image, so while the
// flat HUD goes into the layer its viewport and scissor are scaled up to the layer's size and it
// is rasterized at full resolution. (From the FH6 mod.)
// The last viewport / scissor is remembered per list (hashed), whatever thread set it.
struct UiLastView { ID3D12GraphicsCommandList* list; UINT nvp, nsc; D3D12_VIEWPORT vp[16]; D3D12_RECT sc[16]; };
UiLastView g_uiLastView[256];
inline UiLastView& UiLastSlot(ID3D12GraphicsCommandList* cl)
{
    return g_uiLastView[(reinterpret_cast<uintptr_t>(cl) >> 4) & 255];
}
using RSViewFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using RSScisFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);
RSViewFn o_RSViewports;
RSScisFn o_RSScissors;
constexpr int SLOT_RSVIEWPORTS = 21, SLOT_RSSCISSORS = 22;
void STDMETHODCALLTYPE Hook_RSViewports(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_VIEWPORT* v);
void STDMETHODCALLTYPE Hook_RSScissors(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RECT* r);
// Every D3D12 command list carries its OWN vtable (inside the object), and the runtime fills the
// hot slots - draws, viewports, scissors, pipeline state - with the GPU driver's entry points
// (read live from FH6, 2026-10-03). Hooks in the shared vtable never see those calls, so the UI
// lists' own vtables are patched: when a list is first claimed and again after each Reset; the
// driver's functions are kept per list.
struct UiVt { ID3D12GraphicsCommandList* volatile list; RSViewFn vp; RSScisFn sc; ULONGLONG stamp; };   // stamp: last patched
volatile LONG g_uiVtTakeovers;   // lists that found the table full around their place and took over an old entry
constexpr unsigned kUiVt = 4096;
UiVt g_uiVt[kUiVt];
volatile LONG g_uiVtPatched;
inline unsigned UiVtHash(ID3D12GraphicsCommandList* cl)
{
    uintptr_t x = reinterpret_cast<uintptr_t>(cl) >> 4;
    return unsigned((x ^ (x >> 12) ^ (x >> 24)) & (kUiVt - 1));
}
UiVt* UiVtFind(ID3D12GraphicsCommandList* cl)
{
    for (unsigned i = UiVtHash(cl), n = 0; n < 64; n++, i = (i + 1) & (kUiVt - 1)) {
        if (g_uiVt[i].list == cl) return &g_uiVt[i];
        if (!g_uiVt[i].list) return nullptr;
    }
    return nullptr;
}
inline RSViewFn VpOrig(ID3D12GraphicsCommandList* cl)
{
    UiVt* e = UiVtFind(cl);
    return e && e->vp ? e->vp : o_RSViewports;
}
inline RSScisFn ScOrig(ID3D12GraphicsCommandList* cl)
{
    UiVt* e = UiVtFind(cl);
    return e && e->sc ? e->sc : o_RSScissors;
}
void UiPatchList(ID3D12GraphicsCommandList* cl, bool claim)
{
    void** vt = *reinterpret_cast<void***>(cl);
    void* hv = reinterpret_cast<void*>(&Hook_RSViewports);
    void* hs = reinterpret_cast<void*>(&Hook_RSScissors);
    if (vt[SLOT_RSVIEWPORTS] == hv && vt[SLOT_RSSCISSORS] == hs) return;
    UiVt* e = UiVtFind(cl);
    if (!e) {
        if (!claim) return;
        for (unsigned i = UiVtHash(cl), n = 0; n < 64 && !e; n++, i = (i + 1) & (kUiVt - 1)) {
            UiVt& f = g_uiVt[i];
            if (f.list == cl) e = &f;
            else if (!f.list && !InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&f.list), cl, nullptr))
                e = &f;
        }
        if (!e) {
            // No free entry near its place: the game keeps using new list objects and the table has filled up
            // over the session. Until 2026-10-09 such a list was left unpatched - its viewport calls went
            // unseen and the HUD was drawn into the layer at the game's scale (every other frame in FH6).
            // It takes over the entry that was patched longest ago; that list, if it still exists, falls
            // back to the shared vtable's functions.
            UiVt* old = nullptr;
            for (unsigned i = UiVtHash(cl), n = 0; n < 64; n++, i = (i + 1) & (kUiVt - 1))
                if (!old || g_uiVt[i].stamp < old->stamp) old = &g_uiVt[i];
            old->vp = nullptr;
            old->sc = nullptr;
            InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&old->list), cl);
            e = old;
            LONG t = InterlockedIncrement(&g_uiVtTakeovers);
            if (t <= 3 || t % 2000 == 0) Log("hud layer: list table full around list %p - oldest entry taken over (%ld so far)", (void*)cl, t);
        }
    }
    e->stamp = GetTickCount64();
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(&vt[SLOT_RSVIEWPORTS], &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE) return;
    if (vt[SLOT_RSVIEWPORTS] != hv) {
        e->vp = reinterpret_cast<RSViewFn>(vt[SLOT_RSVIEWPORTS]);
        vt[SLOT_RSVIEWPORTS] = hv;
    }
    if (vt[SLOT_RSSCISSORS] != hs) {
        e->sc = reinterpret_cast<RSScisFn>(vt[SLOT_RSSCISSORS]);
        vt[SLOT_RSSCISSORS] = hs;
    }
    if (InterlockedIncrement(&g_uiVtPatched) <= 6)
        Log("hud layer: list %p has its own vtable, viewport / scissor slots patched (driver %p / %p)", (void*)cl, (void*)e->vp, (void*)e->sc);
}
// The list's viewport / scissor as the game set them, or scaled from the game size to the layer.
void UiApplyView(ID3D12GraphicsCommandList* cl, const UiList& u, bool scaled)
{
    if (!o_RSViewports || !o_RSScissors || !g_uiLW || !g_uiLH) return;
    float sx = scaled ? float(g_uiW) / float(g_uiLW) : 1.f, sy = scaled ? float(g_uiH) / float(g_uiLH) : 1.f;
    D3D12_VIEWPORT v[16];
    D3D12_RECT r[16];
    if (u.nvp) {
        for (UINT i = 0; i < u.nvp; i++) {
            v[i] = u.vp[i];
            v[i].TopLeftX *= sx, v[i].Width *= sx, v[i].TopLeftY *= sy, v[i].Height *= sy;
        }
        VpOrig(cl)(cl, u.nvp, v);
    } else {   // never seen: the UI works with the full frame
        v[0] = {0.f, 0.f, float(scaled ? g_uiW : g_uiLW), float(scaled ? g_uiH : g_uiLH), 0.f, 1.f};
        VpOrig(cl)(cl, 1, v);
    }
    if (u.nsc) {
        for (UINT i = 0; i < u.nsc; i++) {
            r[i].left = LONG(floorf(float(u.sc[i].left) * sx));
            r[i].top = LONG(floorf(float(u.sc[i].top) * sy));
            r[i].right = LONG(ceilf(float(u.sc[i].right) * sx));
            r[i].bottom = LONG(ceilf(float(u.sc[i].bottom) * sy));
        }
        ScOrig(cl)(cl, u.nsc, r);
    } else {
        r[0] = {0, 0, LONG(scaled ? g_uiW : g_uiLW), LONG(scaled ? g_uiH : g_uiLH)};
        ScOrig(cl)(cl, 1, r);
    }
}
__declspec(noinline) void STDMETHODCALLTYPE HookBody_RSViewports(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_VIEWPORT* v)
{
    if (g_uiReady && UiScaled() && v && n && n <= 16) {
        if (UiList* u = UiFind(cl)) {
            u->nvp = n;
            memcpy(u->vp, v, n * sizeof(D3D12_VIEWPORT));
            if (u->redirected) {
                float sx = float(g_uiW) / float(g_uiLW), sy = float(g_uiH) / float(g_uiLH);
                D3D12_VIEWPORT s[16];
                for (UINT i = 0; i < n; i++) {
                    s[i] = v[i];
                    s[i].TopLeftX *= sx, s[i].Width *= sx, s[i].TopLeftY *= sy, s[i].Height *= sy;
                }
                VpOrig(cl)(cl, n, s);
                return;
            }
        } else {
            UiLastView& lv = UiLastSlot(cl);
            if (lv.list != cl) lv.list = cl, lv.nvp = lv.nsc = 0;
            lv.nvp = n;
            memcpy(lv.vp, v, n * sizeof(D3D12_VIEWPORT));
        }
    }
    VpOrig(cl)(cl, n, v);
}

void STDMETHODCALLTYPE Hook_RSViewports(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_VIEWPORT* v)
{
    static GhStackSlot slot = {"RSSetViewports", kGhStackNeed};
    if (GhStackLow(slot)) return VpOrig(cl)(cl, n, v);
    return HookBody_RSViewports(cl, n, v);
}
__declspec(noinline) void STDMETHODCALLTYPE HookBody_RSScissors(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RECT* r)
{
    if (g_uiReady && UiScaled() && r && n && n <= 16) {
        if (UiList* u = UiFind(cl)) {
            u->nsc = n;
            memcpy(u->sc, r, n * sizeof(D3D12_RECT));
            if (u->redirected) {
                float sx = float(g_uiW) / float(g_uiLW), sy = float(g_uiH) / float(g_uiLH);
                D3D12_RECT s[16];
                for (UINT i = 0; i < n; i++) {
                    s[i].left = LONG(floorf(float(r[i].left) * sx));
                    s[i].top = LONG(floorf(float(r[i].top) * sy));
                    s[i].right = LONG(ceilf(float(r[i].right) * sx));
                    s[i].bottom = LONG(ceilf(float(r[i].bottom) * sy));
                }
                ScOrig(cl)(cl, n, s);
                return;
            }
        } else {
            UiLastView& lv = UiLastSlot(cl);
            if (lv.list != cl) lv.list = cl, lv.nvp = lv.nsc = 0;
            lv.nsc = n;
            memcpy(lv.sc, r, n * sizeof(D3D12_RECT));
        }
    }
    ScOrig(cl)(cl, n, r);
}

void STDMETHODCALLTYPE Hook_RSScissors(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RECT* r)
{
    static GhStackSlot slot = {"RSSetScissorRects", kGhStackNeed};
    if (GhStackLow(slot)) return ScOrig(cl)(cl, n, r);
    return HookBody_RSScissors(cl, n, r);
}
UiList* UiFind(ID3D12GraphicsCommandList* cl)
{
    for (auto& u : g_uiLists)
        if (u.list == cl) return &u;
    return nullptr;
}
UiList* UiClaim(ID3D12GraphicsCommandList* cl)
{
    for (auto& u : g_uiLists)
        if (!u.list && !InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&u.list), cl, nullptr)) {
            u.redirected = u.cleared = false;
            u.wRedirected = u.wCleared = false;
            u.nvp = u.nsc = 0;
            if (UiScaled()) {
                UiLastView& lv = UiLastSlot(cl);
                if (lv.list == cl) {   // the viewport / scissor this list already has
                    u.nvp = lv.nvp;
                    u.nsc = lv.nsc;
                    memcpy(u.vp, lv.vp, sizeof(u.vp));
                    memcpy(u.sc, lv.sc, sizeof(u.sc));
                }
                UiPatchList(cl, true);
            }
            return &u;
        }
    return nullptr;
}
volatile bool g_vrsChecked, g_vrsOk, g_vrs4x4;
UINT g_vrsTile;
ID3D12Resource* volatile g_vrsImg[2];           // per eye; old ones are kept (GPU may still use them)
volatile LONG g_vrsBinds[2], g_vrsFull, g_vrsUnknown, g_vrsEyeBits, g_vrsEyeOk, g_vrsEyeWrong;
int g_vrsBuiltMode = -1;
float g_vrsBuiltTan[2][4];
float g_eyeTan[2][4];                           // latest render frustum per eye (tan L R U D)
bool g_eyeTanHave[2];
ULONGLONG g_vrsBuiltMs;
ID3D12CommandQueue* g_vrsQueue;
ID3D12CommandAllocator* g_vrsAlloc;
ID3D12GraphicsCommandList* g_vrsList;
ID3D12Fence* g_vrsFence;
UINT64 g_vrsFenceVal;
char g_vrsStatus[96] = "off";

__declspec(noinline) void STDMETHODCALLTYPE HookPost_CreateRTV(ID3D12Device* d, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    RtvInfo ri{};
    if (res) {
        D3D12_RESOURCE_DESC rd = res->GetDesc();
        UINT mip = 0;
        if (desc && (desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D)) mip = desc->Texture2D.MipSlice;
        else if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY) mip = desc->Texture2DArray.MipSlice;
        ri.w = UINT(rd.Width >> mip);
        ri.h = rd.Height >> mip;
        ri.res = res;
        ri.fmt = UINT(desc ? desc->Format : rd.Format);
        ri.samples = rd.SampleDesc.Count;
        if (desc) ri.vd = *desc, ri.hasVd = true;
    }
    AcquireSRWLockExclusive(&g_rtvLock);
    g_rtv[h.ptr] = ri;
    ReleaseSRWLockExclusive(&g_rtvLock);
}

// The game's own view making (not our copied-RTV resync): the OpenXR Toolkit restart waits until it has been quiet a
// second (FH5 Game Pass 2026-12-16: the restart 0.15 s after a resize, the game still making its new views - one went
// into the Toolkit's half-made hook and threw, the game ended)
volatile LONG g_viewCount;
thread_local bool t_inResync;
void STDMETHODCALLTYPE Hook_CreateRTV(ID3D12Device* d, ID3D12Resource* res, const D3D12_RENDER_TARGET_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    if (!t_inResync) InterlockedIncrement(&g_viewCount);
    o_CreateRTV(d, res, desc, h);   // the driver with only this small frame under it
    static GhStackSlot slot = {"CreateRenderTargetView", kGhStackNeedSmall};
    if (!GhStackLow(slot)) HookPost_CreateRTV(d, res, desc, h);
}

// outside meter (issue #11, ghexpo_dx.inc): the exposure pass's output is followed through descriptor copies
volatile LONG g_lumDescN;   // descriptors of it known (0: nothing to follow)
void ExpoNoteCopy(UINT n, SIZE_T dst, SIZE_T src);
__declspec(noinline) void STDMETHODCALLTYPE HookPost_CopyDescSimple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                           D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && g_lumDescN) ExpoNoteCopy(n, dst.ptr, src.ptr);
    bool rtv = type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (!rtv && type != D3D12_DESCRIPTOR_HEAP_TYPE_DSV) return;
    if (!g_rtvInc) g_rtvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!g_dsvInc) g_dsvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    auto& map = rtv ? g_rtv : g_dsv;
    SIZE_T inc = rtv ? g_rtvInc : g_dsvInc;
    AcquireSRWLockExclusive(&g_rtvLock);
    for (UINT i = 0; i < n; i++) {
        auto it = map.find(src.ptr + SIZE_T(i) * inc);
        if (it != map.end()) map[dst.ptr + SIZE_T(i) * inc] = it->second;
    }
    ReleaseSRWLockExclusive(&g_rtvLock);
}
// OpenXR Toolkit: BEFORE the game's copy, each RTV it copies is made in its destination with CreateRenderTargetView, so
// the Toolkit sees it; the game's copy then lands on top - the slot ends exactly as the game wants it. (After the copy,
// 11-14, a slot made from our map - out of date at times in FH4 - and put back a moment later could be bound by another
// thread in between: the game drew into the wrong texture now and then, the exposure meter jumped 6-9 stops.)
void RtvResyncPre(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src)
{
    if (!g_rtvInc) g_rtvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT i = 0; i < n; i += 64) {
        SIZE_T ds[64], ss[64];
        UINT k = n - i < 64 ? n - i : 64;
        for (UINT j = 0; j < k; j++) ds[j] = dst.ptr + SIZE_T(i + j) * g_rtvInc, ss[j] = src.ptr + SIZE_T(i + j) * g_rtvInc;
        RtvResync(d, k, ds, ss);
    }
}
void RtvResync(ID3D12Device* d, UINT n, const SIZE_T* dst, const SIZE_T* src)
{
    struct One { ID3D12Resource* res; D3D12_RENDER_TARGET_VIEW_DESC vd; bool hasVd; SIZE_T h; } todo[64];
    UINT m = 0;
    // A slot that already holds this very view (same texture, same view - the game copies the same slots every frame)
    // is skipped: the Toolkit knows it already. Making them all again cost FH3 ~15% of its frame rate (2026-11-14:
    // 62 pairs/s of 72 at 64% GPU with the Toolkit in).
    static volatile LONG nMade, nSkipped;
    static ULONGLONG lastLog;
    AcquireSRWLockShared(&g_rtvLock);
    for (UINT i = 0; i < n && m < 64; i++) {
        auto it = g_rtv.find(src[i]);
        if (it == g_rtv.end() || !it->second.res) continue;
        auto cur = g_rtv.find(dst[i]);
        if (cur != g_rtv.end() && cur->second.res == it->second.res && cur->second.hasVd == it->second.hasVd &&
            (!it->second.hasVd || !memcmp(&cur->second.vd, &it->second.vd, sizeof(D3D12_RENDER_TARGET_VIEW_DESC)))) {
            InterlockedIncrement(&nSkipped);
            continue;
        }
        todo[m++] = {it->second.res, it->second.vd, it->second.hasVd, dst[i]};
    }
    ReleaseSRWLockShared(&g_rtvLock);
    InterlockedAdd(&nMade, LONG(m));
    if (GetTickCount64() - lastLog > 10000) {
        lastLog = GetTickCount64();
        Log("toolkit (10s): %ld copied RTVs shown to OpenXR Toolkit, %ld already known (skipped)", InterlockedExchange(&nMade, 0), InterlockedExchange(&nSkipped, 0));
    }
    static volatile LONG made;
    for (UINT i = 0; i < m; i++) {
        t_inResync = true;
        d->CreateRenderTargetView(todo[i].res, todo[i].hasVd ? &todo[i].vd : nullptr, D3D12_CPU_DESCRIPTOR_HANDLE{todo[i].h});
        t_inResync = false;
        if (InterlockedIncrement(&made) == 1) Log("toolkit: copied RTVs are made again for OpenXR Toolkit (first one %p)", (void*)todo[i].res);
    }
}

void STDMETHODCALLTYPE Hook_CopyDescSimple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                           D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (g_rtvResync && type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {   // OpenXR Toolkit (see RtvResyncPre)
        static GhStackSlot rslot = {"CopyDescriptorsSimple (OpenXR Toolkit)", kGhStackNeedSmall};
        if (!GhStackLow(rslot)) RtvResyncPre(d, n, dst, src);
    }
    o_CopyDescSimple(d, n, dst, src, type);   // the driver with only this small frame under it
    static GhStackSlot slot = {"CopyDescriptorsSimple", kGhStackNeedSmall};
    if (!GhStackLow(slot)) HookPost_CopyDescSimple(d, n, dst, src, type);
}

// CopyDescriptors (several ranges at once): RTV / DSV slots filled this way were missing from our map, so it could name
// the wrong texture for a slot (2026-11-14, FH4 + OpenXR Toolkit: told that, the Toolkit took and dropped references on
// the wrong textures - pieces of the scene in the wrong places, the exposure meter 4+ stops off). Now tracked like
// CopyDescriptorsSimple, range by range: the Toolkit's view before the copy, the map after.
using CopyDescMFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                             const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
CopyDescMFn o_CopyDescM;
constexpr int SLOT_COPYDESCM = 23;
template <typename F>
void CopyDescRanges(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns,
                    const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE type, F f)
{
    SIZE_T inc = d->GetDescriptorHandleIncrementSize(type);
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < nd && si < ns) {
        UINT dn = dsz ? dsz[di] : 1, sn = ssz ? ssz[si] : 1;
        UINT take = (dn - doff) < (sn - soff) ? (dn - doff) : (sn - soff);
        if (!take) break;
        f(take, D3D12_CPU_DESCRIPTOR_HANDLE{ds[di].ptr + SIZE_T(doff) * inc}, D3D12_CPU_DESCRIPTOR_HANDLE{ss[si].ptr + SIZE_T(soff) * inc});
        doff += take, soff += take;
        if (doff >= dn) di++, doff = 0;
        if (soff >= sn) si++, soff = 0;
    }
}
void STDMETHODCALLTYPE Hook_CopyDescM(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns,
                                      const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    // (only with the Toolkit allowed: without it the map was always enough, and nothing changes)
    bool track = g_rtvResync && (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV) && ds && ss;
    if (track && g_rtvResync && type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {
        static GhStackSlot rslot = {"CopyDescriptors (OpenXR Toolkit)", kGhStackNeedSmall};
        if (!GhStackLow(rslot))
            CopyDescRanges(d, nd, ds, dsz, ns, ss, ssz, type, [&](UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dh, D3D12_CPU_DESCRIPTOR_HANDLE sh) {
                RtvResyncPre(d, n, dh, sh);
            });
    }
    o_CopyDescM(d, nd, ds, dsz, ns, ss, ssz, type);
    static GhStackSlot slot = {"CopyDescriptors", kGhStackNeedSmall};
    if (track && !GhStackLow(slot))
        CopyDescRanges(d, nd, ds, dsz, ns, ss, ssz, type, [&](UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dh, D3D12_CPU_DESCRIPTOR_HANDLE sh) {
            HookPost_CopyDescSimple(d, n, dh, sh, type);
        });
}


// --- frame capture (temporal AA groundwork, logging only) ---------------------------------
// A few times per session, two consecutive stereo frames (one per eye) are recorded: every
// render-target bind (targets, sizes, formats, MSAA, depth buffer), depth / colour clears
// (the depth clear value tells reversed-Z), MSAA resolves, the UI renderer's projection
// calls (where the HUD starts) and the order command lists were executed. Written to
// gh3vr_frames.log. Nothing is changed.
using CreateDSVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_DEPTH_STENCIL_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
using ClearDSVFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS,
                                            FLOAT, UINT8, UINT, const D3D12_RECT*);
using ClearRTVFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT,
                                            const D3D12_RECT*);
using ResolveFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT, ID3D12Resource*, UINT,
                                           DXGI_FORMAT);
using BarrierFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RESOURCE_BARRIER*);
constexpr int SLOT_CREATEDSV = 21, SLOT_CLEARDSV = 47, SLOT_CLEARRTV = 48, SLOT_RESOLVE = 19, SLOT_BARRIER = 26;
BarrierFn o_Barrier;
CreateDSVFn o_CreateDSV;
ClearDSVFn o_ClearDSV;
ClearRTVFn o_ClearRTV;
ResolveFn o_Resolve;
// The image tone mapping really reads. Frame capture 2026-10-03 (FH4VR\cap\A): after the resolve
// FH4 makes the MSAA scene target a shader resource and draws the final scene from it into a
// SECOND full-size R11G11B10 image (single target, with a depth buffer); the resolved image is
// only a side input. Temporal AA on the resolved image never showed. So: the last such image
// bound before the tone-map batch is the one TAA works on (the resolved image if there is none -
// the older pipeline drew into the resolved image itself, which this rule also finds).
ID3D12Resource* volatile g_taaPostScene;
volatile ULONGLONG g_taaPostMs;
ID3D12Resource* g_taaPostChecked;      // last pointer whose flags were looked at
bool g_taaPostCheckedOk;
ID3D12Resource* g_taaPostLogged;
extern volatile LONG64 g_taaRegFrame;
void TaaRegisterPost(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth);   // below

void TaaOnResolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src);   // below
void TaaOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);        // below

enum CapType : uint8_t { CAP_BIND, CAP_CLEAR_DSV, CAP_CLEAR_RTV, CAP_RESOLVE, CAP_EXEC, CAP_UI, CAP_PRESENT, CAP_BARRIER };
struct CapEv {
    CapType type;
    DWORD tid;
    void* list;
    void* a;                 // bind: RT0 resource; clears: resource; resolve: src; exec: queue
    void* b;                 // bind: depth resource; resolve: dst
    UINT w, h, fmt, samples, n;
    UINT dw, dh, dfmt, dsamples;
    float f[4];
};
constexpr LONG kCapMax = 32768;
CapEv* g_cap;                          // allocated at the first capture
volatile LONG g_capN;
volatile bool g_capOn;
int g_capFramesLeft, g_capDone;
LONG64 g_stereoPresents;
constexpr bool kCaptures = false;     // diagnostics; a capture costs a hitch
volatile bool g_capRequest;            // capture hotkey (camhook): one capture of the next two stereo frames
volatile LONG g_taaRunsTotal;         // never reset (stall detection)
extern volatile bool g_taaOn;
const LONG64 kCapAt[3] = {3000, 9000, 18000};   // stereo frames into the session (~20 s, 1 min, 2 min at 144)

CapEv* CapNew(CapType t, void* list)
{
    LONG i = InterlockedIncrement(&g_capN) - 1;
    if (i >= kCapMax) return nullptr;
    CapEv* e = &g_cap[i];
    memset(e, 0, sizeof(*e));
    e->type = t;
    e->tid = GetCurrentThreadId();
    e->list = list;
    return e;
}

bool LookupView(std::unordered_map<SIZE_T, RtvInfo>& map, SIZE_T h, RtvInfo* out)
{
    AcquireSRWLockShared(&g_rtvLock);
    auto it = map.find(h);
    bool ok = it != map.end();
    if (ok) *out = it->second;
    ReleaseSRWLockShared(&g_rtvLock);
    return ok;
}

__declspec(noinline) void STDMETHODCALLTYPE HookPost_CreateDSV(ID3D12Device* d, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    RtvInfo ri{};
    if (res) {
        D3D12_RESOURCE_DESC rd = res->GetDesc();
        UINT mip = desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ? desc->Texture2D.MipSlice : 0;
        ri.w = UINT(rd.Width >> mip);
        ri.h = rd.Height >> mip;
        ri.res = res;
        ri.fmt = UINT(desc ? desc->Format : rd.Format);
        ri.samples = rd.SampleDesc.Count;
    }
    AcquireSRWLockExclusive(&g_rtvLock);
    g_dsv[h.ptr] = ri;
    ReleaseSRWLockExclusive(&g_rtvLock);
}

void STDMETHODCALLTYPE Hook_CreateDSV(ID3D12Device* d, ID3D12Resource* res, const D3D12_DEPTH_STENCIL_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    InterlockedIncrement(&g_viewCount);
    o_CreateDSV(d, res, desc, h);   // the driver with only this small frame under it
    static GhStackSlot slot = {"CreateDepthStencilView", kGhStackNeedSmall};
    if (!GhStackLow(slot)) HookPost_CreateDSV(d, res, desc, h);
}

void CapBind(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts,
             const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    CapEv* e = CapNew(CAP_BIND, cl);
    if (!e) return;
    e->n = n;
    RtvInfo ri{};
    if (n && rts && LookupView(g_rtv, rts[0].ptr, &ri)) {
        e->a = ri.res;
        e->w = ri.w, e->h = ri.h, e->fmt = ri.fmt, e->samples = ri.samples;
    }
    if (dsv && LookupView(g_dsv, dsv->ptr, &ri)) {
        e->b = ri.res;
        e->dw = ri.w, e->dh = ri.h, e->dfmt = ri.fmt, e->dsamples = ri.samples;
    }
}

__declspec(noinline) void STDMETHODCALLTYPE HookPost_ClearDSV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE h,
                                     D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT nr, const D3D12_RECT* r)
{
    if (!g_capOn) return;
    CapEv* e = CapNew(CAP_CLEAR_DSV, cl);
    if (!e) return;
    RtvInfo ri{};
    if (LookupView(g_dsv, h.ptr, &ri)) {
        e->a = ri.res;
        e->dw = ri.w, e->dh = ri.h, e->dfmt = ri.fmt, e->dsamples = ri.samples;
    }
    e->n = UINT(flags);
    e->f[0] = depth;
    e->f[1] = float(stencil);
}

void STDMETHODCALLTYPE Hook_ClearDSV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE h,
                                     D3D12_CLEAR_FLAGS flags, FLOAT depth, UINT8 stencil, UINT nr, const D3D12_RECT* r)
{
    o_ClearDSV(cl, h, flags, depth, stencil, nr, r);   // the driver with only this small frame under it
    static GhStackSlot slot = {"ClearDepthStencilView", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_ClearDSV(cl, h, flags, depth, stencil, nr, r);
}

__declspec(noinline) void STDMETHODCALLTYPE HookPost_ClearRTV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c,
                                     UINT nr, const D3D12_RECT* r)
{
    if (!g_capOn) return;
    CapEv* e = CapNew(CAP_CLEAR_RTV, cl);
    if (!e) return;
    RtvInfo ri{};
    if (LookupView(g_rtv, h.ptr, &ri)) {
        e->a = ri.res;
        e->w = ri.w, e->h = ri.h, e->fmt = ri.fmt, e->samples = ri.samples;
    }
    if (c) memcpy(e->f, c, sizeof(e->f));
}

void STDMETHODCALLTYPE Hook_ClearRTV(ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE h, const FLOAT* c,
                                     UINT nr, const D3D12_RECT* r)
{
    o_ClearRTV(cl, h, c, nr, r);   // the driver with only this small frame under it
    static GhStackSlot slot = {"ClearRenderTargetView", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_ClearRTV(cl, h, c, nr, r);
}

__declspec(noinline) void STDMETHODCALLTYPE HookPost_Resolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, UINT ds, ID3D12Resource* src,
                                    UINT ss, DXGI_FORMAT fmt)
{
    TaaOnResolve(cl, dst, src);
    if (!g_capOn) return;
    CapEv* e = CapNew(CAP_RESOLVE, cl);
    if (!e) return;
    e->a = src;
    e->b = dst;
    e->fmt = UINT(fmt);
    if (src) {
        D3D12_RESOURCE_DESC d = src->GetDesc();
        e->w = UINT(d.Width), e->h = d.Height, e->samples = d.SampleDesc.Count;
    }
}

void STDMETHODCALLTYPE Hook_Resolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, UINT ds, ID3D12Resource* src,
                                    UINT ss, DXGI_FORMAT fmt)
{
    o_Resolve(cl, dst, ds, src, ss, fmt);   // the driver with only this small frame under it
    static GhStackSlot slot = {"ResolveSubresource", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_Resolve(cl, dst, ds, src, ss, fmt);
}

// Barriers on full-resolution resources only (states before/after; the rest is noise).
__declspec(noinline) void STDMETHODCALLTYPE HookPost_Barrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    TaaOnBarrier(cl, n, b);
    if (!g_capOn || !b) return;
    for (UINT i = 0; i < n; i++) {
        ID3D12Resource* r = b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b[i].Transition.pResource
                            : b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV       ? b[i].UAV.pResource
                                                                                 : b[i].Aliasing.pResourceAfter;
        if (!r) continue;
        D3D12_RESOURCE_DESC d = r->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != g_rtW || d.Height != g_rtH) continue;
        CapEv* e = CapNew(CAP_BARRIER, cl);
        if (!e) return;
        e->a = r;
        e->samples = UINT(b[i].Type);
        e->fmt = UINT(b[i].Flags);
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) {
            e->n = b[i].Transition.Subresource;
            e->w = UINT(b[i].Transition.StateBefore);
            e->h = UINT(b[i].Transition.StateAfter);
        }
    }
}

void ExpoBarrierCheck(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);
void STDMETHODCALLTYPE Hook_Barrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    ExpoBarrierCheck(cl, n, b);   // (the exposure pass's output read before the game moves it on)
    o_Barrier(cl, n, b);   // the driver with only this small frame under it
    static GhStackSlot slot = {"ResourceBarrier", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_Barrier(cl, n, b);
}

// compute_barrier (gh3vr.ini, read at start, default 1; FIX 2026-11-13): a full UAV barrier before each of FH3's own
// Dispatch / ExecuteIndirect calls. FH3 has a compute pass that reads what an earlier one wrote with no barrier in between.
// It wins that race while the GPU has room; in VR the compositor shares the full GPU, the order shifts and the lighting
// flickers (the sun goes missing, both eyes) - flat play never shows it. Verified 11-13 at 98 % GPU: flicker only with it
// off, no measurable cost (~10,000 barriers/s). Only calls from the game exe; never inside bundles.
constexpr int SLOT_DISPATCH = 14, SLOT_EXECINDIRECT = 59;
volatile LONG g_computeBarrier = 1, g_cbCount;
uintptr_t g_cbExeLo, g_cbExeHi;
using CbDispatchFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using CbExecIndFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64,
                                             ID3D12Resource*, UINT64);
CbDispatchFn o_CbDispatch;
CbExecIndFn o_CbExecInd;
inline void ComputeBarrier(ID3D12GraphicsCommandList* cl, void* ra)
{
    if (!g_computeBarrier || uintptr_t(ra) < g_cbExeLo || uintptr_t(ra) >= g_cbExeHi) return;
    if (cl->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;   // pResource null: every UAV access before / after
    if (o_Barrier) o_Barrier(cl, 1, &b);
    else cl->ResourceBarrier(1, &b);
    InterlockedIncrement(&g_cbCount);
}
void STDMETHODCALLTYPE Hook_CbDispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z)
{
    ComputeBarrier(cl, _ReturnAddress());
    o_CbDispatch(cl, x, y, z);
}
void STDMETHODCALLTYPE Hook_CbExecInd(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig, UINT n, ID3D12Resource* a,
                                     UINT64 ao, ID3D12Resource* c, UINT64 co)
{
    ComputeBarrier(cl, _ReturnAddress());
    o_CbExecInd(cl, sig, n, a, ao, c, co);
}

void WriteCapture()
{
    wchar_t path[MAX_PATH];
    XrSettingsPath(path);
    wcscpy_s(wcsrchr(path, L'\\') + 1, 32, L"gh3vr_frames.log");
    FILE* f = _wfsopen(path, g_capDone == 1 ? L"w" : L"a", 0x40 /*_SH_DENYNO*/);
    if (!f) return;
    LONG n = g_capN < kCapMax ? g_capN : kCapMax;
    fprintf(f, "=== capture %d: %ld events%s, render %ux%u, back buffers %p %p %p ===\n", g_capDone, n,
            g_capN > kCapMax ? " (TRUNCATED)" : "", g_rtW, g_rtH, (void*)g_backBuf[0], (void*)g_backBuf[1],
            (void*)g_backBuf[2]);
    fprintf(f, "(CPU order; binds / clears belong to a command list, whose GPU order is its EXEC position)\n");
    for (LONG i = 0; i < n; i++) {
        const CapEv& e = g_cap[i];
        switch (e.type) {
        case CAP_BIND:
            fprintf(f, "%5ld t%-5lu L%p BIND  n%u rt0 %p %ux%u f%u s%u | depth %p %ux%u f%u s%u\n", i, e.tid, e.list,
                    e.n, e.a, e.w, e.h, e.fmt, e.samples, e.b, e.dw, e.dh, e.dfmt, e.dsamples);
            break;
        case CAP_CLEAR_DSV:
            fprintf(f, "%5ld t%-5lu L%p CLRDS %p %ux%u f%u s%u flags %u depth %.3f stencil %.0f\n", i, e.tid, e.list,
                    e.a, e.dw, e.dh, e.dfmt, e.dsamples, e.n, e.f[0], e.f[1]);
            break;
        case CAP_CLEAR_RTV:
            fprintf(f, "%5ld t%-5lu L%p CLRRT %p %ux%u f%u s%u color %.3f %.3f %.3f %.3f\n", i, e.tid, e.list, e.a,
                    e.w, e.h, e.fmt, e.samples, e.f[0], e.f[1], e.f[2], e.f[3]);
            break;
        case CAP_RESOLVE:
            fprintf(f, "%5ld t%-5lu L%p RESLV %p (%ux%u s%u) -> %p f%u\n", i, e.tid, e.list, e.a, e.w, e.h, e.samples,
                    e.b, e.fmt);
            break;
        case CAP_EXEC:
            fprintf(f, "%5ld t%-5lu EXEC  queue %p list %p (%u of batch)\n", i, e.tid, e.a, e.list, e.n);
            break;
        case CAP_UI:
            fprintf(f, "%5ld t%-5lu UI    projection aspect %.3f fov %.1f\n", i, e.tid, e.f[0], e.f[1]);
            break;
        case CAP_BARRIER:
            fprintf(f, "%5ld t%-5lu L%p BARR  %p type %u flags %u sub %d  0x%x -> 0x%x\n", i, e.tid, e.list, e.a,
                    e.samples, e.fmt, e.n == D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES ? -1 : int(e.n), e.w, e.h);
            break;
        case CAP_PRESENT:
            fprintf(f, "%5ld t%-5lu PRESENT eye %u  tan L%.3f R%.3f U%.3f D%.3f\n", i, e.tid, e.n, e.f[0], e.f[1],
                    e.f[2], e.f[3]);
            break;
        }
    }
    // properties of every full-resolution resource seen (format / flags decide what a shader may do)
    std::vector<void*> seen;
    for (LONG i = 0; i < n; i++) {
        const CapEv& e = g_cap[i];
        void* rs[2] = {e.a, e.b};
        for (void* r : rs)
            if (r && e.type != CAP_EXEC && e.type != CAP_PRESENT && e.type != CAP_UI &&
                std::find(seen.begin(), seen.end(), r) == seen.end())
                seen.push_back(r);
    }
    fprintf(f, "--- full-resolution resources (format, flags: 1 RT, 2 DS, 4 UAV, 8 DENY_SRV, 0x20 SIMULTANEOUS) ---\n");
    for (void* r : seen) {
        D3D12_RESOURCE_DESC d = static_cast<ID3D12Resource*>(r)->GetDesc();
        if (d.Width != g_rtW || d.Height != g_rtH) continue;
        fprintf(f, "RES %p %llux%u fmt %u samples %u mips %u array %u flags 0x%x layout %u\n", r,
                (unsigned long long)d.Width, d.Height, (UINT)d.Format, d.SampleDesc.Count, d.MipLevels,
                d.DepthOrArraySize, (UINT)d.Flags, (UINT)d.Layout);
    }
    fclose(f);
    Log("frame capture %d written to gh3vr_frames.log (%ld events)", g_capDone, n);
}

// Present hook, before XrOnPresent: arm, count and finish captures.
void CapOnPresent()
{
    EyeRender e;
    bool stereo = XrPeekRenderFrame(&e) && e.eye >= 0;
    if (g_capOn) {
        if (CapEv* c = CapNew(CAP_PRESENT, nullptr)) {
            c->n = stereo ? UINT(e.eye) : 9;
            if (stereo) c->f[0] = e.tanL, c->f[1] = e.tanR, c->f[2] = e.tanU, c->f[3] = e.tanD;
        }
        if (--g_capFramesLeft <= 0) {
            g_capOn = false;
            g_capDone++;
            WriteCapture();
        }
        return;
    }
    // the capture key works on flat screens too (wheelspin / post-race screens, 2026-12-04)
    if (!stereo) {
        if (g_capRequest && o_ClearDSV) {
            g_capRequest = false;
            if (!g_cap) g_cap = static_cast<CapEv*>(VirtualAlloc(nullptr, sizeof(CapEv) * kCapMax, MEM_COMMIT | MEM_RESERVE,
                                                                 PAGE_READWRITE));
            if (!g_cap) return;
            g_capN = 0;
            g_capFramesLeft = 2;
            g_capOn = true;
        }
        return;
    }
    g_stereoPresents++;
    // one capture of a normal frame early on, then up to two when temporal AA has stalled
    // for 60 stereo frames (FH4 skipped the step that triggers it)
    static LONG lastRuns;
    static int stall;
    LONG runs = g_taaRunsTotal;
    stall = (runs == lastRuns && g_taaOn) ? stall + 1 : 0;
    lastRuns = runs;
    bool want = (g_capDone == 0 && g_stereoPresents == kCapAt[0]) || (g_capDone < 3 && stall == 60);
    bool asked = g_capRequest;
    if (asked) g_capRequest = false;
    if (((kCaptures && want) || asked) && o_ClearDSV) {
        if (!g_cap) g_cap = static_cast<CapEv*>(VirtualAlloc(nullptr, sizeof(CapEv) * kCapMax, MEM_COMMIT | MEM_RESERVE,
                                                             PAGE_READWRITE));
        if (!g_cap) return;
        g_capN = 0;
        g_capFramesLeft = 2;   // one left-eye and one right-eye frame
        g_capOn = true;
    }
}

// --- temporal anti-aliasing ----------------------------------------------------------------
// FH4 draws the 3D scene into a 4x MSAA HDR target, resolves it into a single-sample HDR
// image (UAV-capable), rebuilds that image twice more (see Hook_Exec) and then tone-maps it
// into the back buffer and draws the HUD. Our own list runs right before the tone-mapping
// batch: it blends the resolved scene with this eye's
// previous frame (AFR: two game frames ago), reprojected through the scene depth (reverse-Z,
// infinite far) and the exact camera of both frames (EyeRender cam*), and writes the result
// back into the game's image. States there, from the frame captures: scene image and MSAA
// depth both NON_PIXEL|PIXEL_SHADER_RESOURCE. gh3vr.ini anti_aliasing, hotkey.
volatile bool g_taaOn;
volatile bool g_dlssOn;          // upscale=dlss (set at launch)
volatile LONG g_taaRuns, g_taaResets, g_taaSkips, g_taaRelabel;
volatile LONG g_taaOcPasses;   // TAA other-car passes (5 s)
char g_taaStatus[80] = "off";
float g_taaFeedback = 0.9f;
volatile float g_taaSharp = 0.8f;   // gh3vr.ini taa_sharpness, 0 = off
float g_taaNearDist = 1.5f;         // gh3vr.ini taa_near_distance, metres
float g_probeNear;                  // camera near plane of the frame being probed
float g_taaNear = 1.0f;             // gh3vr.ini taa_near: 0 = cockpit like everything else ... 3 (read at start)

struct TaaJob {
    ID3D12GraphicsCommandList* list;
    ID3D12Resource* scene;     // resolved HDR, UAV-capable
    ID3D12Resource* depth;     // MSAA depth of the scene pass
    EyeRender e;
    ULONGLONG ms;
    bool armed;                // its resolve list has been executed
    bool msaa;                 // depth is multisampled (else: MSAA off in FH4's menu)
    bool raw;                  // depth was copied mid-list into g_taaRawDepth (MSAA off, see below)
    bool srDepth;              // the depth is a shader resource (not DEPTH_WRITE) once the job's list has run
    D3D12_RESOURCE_STATES sceneState;   // the scene image's state where TaaRun runs (0: NON_PIXEL|PIXEL_SHADER_RESOURCE)
};
// MSAA off, frames that fill the tone-mapped image with a compute pass: by the end of that list
// the depth memory holds other data (probe 2026-10-01: values up to 1e10), so the depth is copied
// inside the game's list at the barrier that makes it a shader resource - the game reads it right
// there, so it is complete. Kept in COPY_DEST between uses.
ID3D12Resource* g_taaRawDepth;
volatile LONG64 g_taaRawFrame = -1;
SRWLOCK g_taaLock = SRWLOCK_INIT;
TaaJob g_taaJobs[4];
// Each queued job holds references on the game's scene image and depth until it has run or
// been dropped. Ported from the FH5 mod (2026-10-02): there, a settings change freed the game's
// targets while a job for a never-executed command list still pointed at them; a reused list
// object matched it later and TAA ran on freed resources -> driver crash, bugcheck 0x139.
void TaaJobRelease(TaaJob& j)
{
    if (j.scene) j.scene->Release(), j.scene = nullptr;
    if (j.depth) j.depth->Release(), j.depth = nullptr;
}

extern ID3D12Resource* volatile g_taaMsaaRt;
extern ID3D12Resource* volatile g_taaMsaaDepth;

// FH3 (2026-10-28): the game's scene / depth targets below were cached as bare pointers. Canted per-eye made FH3
// rebuild its targets at the new size; the freed depth was then used - recorded into a command list (single-sample
// path: barrier + CopyResource -> the device removed for an invalid call, FH3's own stop) or AddRef'd in TaaRegister
// (an access violation in our DLL). Each cached one is now HELD (a reference of ours) until the next one replaces
// it, swapped under g_taaLock, the lock TaaRegister takes its job references under. (Never a back buffer: holding
// one would block the game's ResizeBuffers.)
void TaaHold(ID3D12Resource* volatile* slot, ID3D12Resource* r)
{
    if (*slot == r) return;
    if (r) r->AddRef();
    AcquireSRWLockExclusive(&g_taaLock);
    ID3D12Resource* old = *slot;
    *slot = r;
    ReleaseSRWLockExclusive(&g_taaLock);
    if (old) old->Release();
}
volatile LONG g_taaJobCount;
ID3D12Resource* volatile g_taaMsaaRt;      // MSAA scene target seen with...
ID3D12Resource* volatile g_taaMsaaDepth;   // ...this depth buffer
// The resolved scene image (ResolveSubresource destination). In some frames FH4 skips that
// resolve and builds the image in its own shader pass instead (frame captures 2026-10-01:
// no resolve in either eye); the compute pass that makes it a UAV runs in both kinds of frame,
// so it registers the TAA job when no resolve did.
ID3D12Resource* volatile g_taaSceneDst;
volatile LONG64 g_taaRegFrame = -1;     // frame number of the last registered job
volatile LONG g_taaUavRegs;
// MSAA off (frame capture 2026-09-28): FH4 draws the scene straight into its single-sample
// HDR image (R11G11B10, UAV-capable - the image the resolve writes with MSAA on) with a
// single-sample depth. Once per frame, at the end of the scene, the depth goes DEPTH_WRITE ->
// shader resource; the list with that barrier plays the part of the resolve list.
// FH4 then copies the scene into a second image of the same kind (COPY_DEST), rebuilds that
// one (compute, then a draw after bloom) and tone-maps it: the counterpart of the resolve
// destination with MSAA on, and the image temporal AA must write (run 4 capture).
ID3D12Resource* volatile g_taaSsRt;
ID3D12Resource* volatile g_taaSsDepth;
ID3D12Resource* volatile g_taaSsScene;
// Lists whose current recording draws into a back buffer (tone mapping, HUD). Cleared when
// the game resets a list (command lists are recycled every frame).
constexpr int kBB = 64;
ID3D12GraphicsCommandList* volatile g_taaBBList[kBB];
// temporal AA chain, per 5 s (diagnostics): resolves of the scene / of something else, MSAA scene
// target changes, depth snapshots, batches with a back-buffer list, armed jobs taken
ID3D12Resource* volatile g_taaBBRes[kBB];            // the back buffer it draws into
using ResetFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandAllocator*, ID3D12PipelineState*);
ResetFn o_ListReset;
constexpr int SLOT_LIST_RESET = 10;
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
CloseFn o_ListClose;
constexpr int SLOT_LIST_CLOSE = 9;

// VR start hold (OpenXR Toolkit allowed): while the session is created the Toolkit hooks the command
// lists, and a game list call that lands in the half-made hook throws (bad_weak_ptr) and kills the game.
// So during Init the game's threads wait at their next Reset, and Init first waits for lists being recorded.
volatile LONG g_xrHoldOn;
DWORD g_xrHoldOwner;
uintptr_t g_xrHoldLo, g_xrHoldHi;        // the game's exe: only its own list calls count and wait (never the runtime's or the Toolkit's)
volatile LONG g_xrHoldWaits;
volatile bool g_xrHoldTrack;             // Toolkit allowed: the game's open lists are tracked
// the game's lists between Reset and Close (by list; a list may be Reset on one thread and closed on another)
SRWLOCK g_openLock = SRWLOCK_INIT;
constexpr int kOpenMax = 512;
void* g_openList[kOpenMax];
volatile LONG g_openCount;
volatile LONG g_listActs;                // the game's Reset + Close calls (the VR start hold waits until they stop)

bool HoldFromGame(void* ra) { return uintptr_t(ra) >= g_xrHoldLo && uintptr_t(ra) < g_xrHoldHi; }
void HoldAtReset(void* ra)
{
    if (!g_xrHoldOn || GetCurrentThreadId() == g_xrHoldOwner || !HoldFromGame(ra)) return;
    InterlockedIncrement(&g_xrHoldWaits);
    ULONGLONG t0 = GetTickCount64();
    while (g_xrHoldOn && GetTickCount64() - t0 < 5000) Sleep(1);
}
void ListOpened(void* cl)
{
    InterlockedIncrement(&g_listActs);
    AcquireSRWLockExclusive(&g_openLock);
    int freeAt = -1;
    bool have = false;
    for (int i = 0; i < kOpenMax; ++i) {
        if (g_openList[i] == cl) { have = true; break; }
        if (!g_openList[i] && freeAt < 0) freeAt = i;
    }
    if (!have && freeAt >= 0) { g_openList[freeAt] = cl; InterlockedIncrement(&g_openCount); }
    ReleaseSRWLockExclusive(&g_openLock);
}
HRESULT STDMETHODCALLTYPE Hook_ListClose(ID3D12GraphicsCommandList* cl)
{
    if (g_xrHoldTrack && HoldFromGame(_ReturnAddress())) InterlockedIncrement(&g_listActs);
    if (g_xrHoldTrack && g_openCount > 0) {
        AcquireSRWLockExclusive(&g_openLock);
        for (int i = 0; i < kOpenMax; ++i)
            if (g_openList[i] == cl) { g_openList[i] = nullptr; InterlockedDecrement(&g_openCount); break; }
        ReleaseSRWLockExclusive(&g_openLock);
    }
    return o_ListClose(cl);
}

struct Taa {
    bool init, failed;
    UINT w, h;
    DXGI_FORMAT sceneFmt;
    ID3D12RootSignature* rs;
    ID3D12PipelineState* pso;
    ID3D12PipelineState* psoDepth;        // depth snapshot
    ID3D12PipelineState* psoDepthSS;      // same, single-sample depth (MSAA off)
    ID3D12PipelineState* psoSharp;        // RCAS sharpening of the AA output
    ID3D12Resource* depth;                // snapshot of the scene depth (R32F), taken at the resolve
    D3D12_RESOURCE_STATES depthState;
    ID3D12DescriptorHeap* heap;
    UINT inc, ring;
    ID3D12Resource* cur;                  // copy of this frame's scene (input)
    ID3D12Resource* outTex;               // FH3: the result, when the game's image takes no UAV (copied over it)
    ID3D12Resource* hist[3];              // pool: each eye's latest + one to write
    D3D12_RESOURCE_STATES histState[3];
    int latest[2] = {-1, -1};
    EyeRender prev[2];
    ID3D12CommandAllocator* alloc[16];   // (kTaaAllocs)
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    UINT64 fenceVal, allocFence[16];
    UINT allocIdx;
    HANDLE ev;
} g_taa;
volatile LONG g_taaRing;
// Descriptor blocks (5 each) for our passes. Each eye frame takes about six (pre-HUD copy, depth copy, motion vectors,
// upscale, HUD). With 32 the ring came round in ~5 eye frames, close to how far the CPU can run ahead of a busy GPU,
// and the Present thread and the render thread both took blocks with a plain ++ (2026-11-06; not the cause of that
// day's corruption - that came with a maxed-out GPU - but a race all the same).
constexpr UINT kTaaBlocks = 512;
// Our own GPU jobs (depth snapshot, TAA, the exposure meter, the upscaler's pre-HUD copy) take an allocator each from
// this ring and wait while the GPU still uses it. 4 were enough for ~2 jobs a frame (1.3.0); with the meter (~3-4 a
// frame) the ring wrapped within a frame and the game's thread waited on the GPU nearly every frame: FH3 fell from 72 to
// ~62 pairs/s at 60% GPU, "CPU-limited" (2026-11-14). 16 keep several frames in flight.
constexpr UINT kTaaAllocs = 16;
volatile LONG g_taaAllocWaits;   // (log: waits per 5 s)
UINT TaaRingBlock() { return (UINT(InterlockedIncrement(&g_taaRing)) % kTaaBlocks) * 5; }

const char kTaaHlsl[] = R"(
cbuffer C : register(b0) {
    float4 A0; float4 A1; float4 A2;   // cur eye -> prev eye rotation rows (xyz)
    float4 T;                          // xyz translation (prev eye space), w = near
    float4 tanCur; float4 tanPrev;     // L R U D
    float4 sz;                         // w, h, 1/w, 1/h
    float4 misc;                       // jitter ndc xy, history valid (2 = car known too), feedback
    float4 B0; float4 B1; float4 B2;   // cur eye -> car-local (xyz rows, w = translation)
    float4 E0; float4 E1; float4 E2;   // car-local -> prev eye
};
Texture2D<float3> Cur : register(t0);
Texture2D<float> Depth : register(t1);          // our snapshot (nearest of the MSAA samples)
Texture2D<float4> Hist : register(t2);
RWTexture2D<float3> OutScene : register(u0);
RWTexture2D<float4> OutHist : register(u1);
SamplerState Lin : register(s0);

float3 Tm(float3 c) { return c / (1.0 + max(c.r, max(c.g, c.b))); }
float3 ITm(float3 c) { return c / max(1e-3, 1.0 - max(c.r, max(c.g, c.b))); }
float3 ToY(float3 c) { return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25))); }
float3 FromY(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }
// The player-car box's road test (chase view, 2026-11-24): the box reaches past the body (0.3 m each side, ~1 m behind a
// short car) and its floor sits a few cm above the measured road, so bumps of road behind the bumper were "car" one
// frame and road the next - TAA dropped their history and the patch looked lighter (FH4). A surface in the box's lowest
// 30 cm that faces straight up (in the box frame, where the road plane is level) is road. Bumpers, skirts and tyre walls
// face back or sideways.
float3 PeAt(int2 q, float d)
{
    float2 uv = (float2(q) + 0.5) * sz.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float3 ray = float3((ndc.x * (tanCur.x + tanCur.y) + tanCur.y - tanCur.x) * 0.5,
                        (ndc.y * (tanCur.z + tanCur.w) + tanCur.z - tanCur.w) * 0.5, 1);
    return ray * (T.w / d);
}
bool RoadLike(int2 q, float3 loc)
{
    if (loc.y > -0.05) return false;   // only the lowest ~13 cm above the road (floor -0.15 = road + margin): a low car's
                                        // sills, splitter and diffuser stay car (30 cm reached them, 2026-11-25)
    int2 last = int2(sz.xy) - 1;
    int2 qx = min(q + int2(1, 0), last), qy = min(q + int2(0, 1), last);
    float d0 = Depth.Load(int3(q, 0)), dx = Depth.Load(int3(qx, 0)), dy = Depth.Load(int3(qy, 0));
    if (!(d0 > 0 && dx > 0 && dy > 0)) return false;
    float3 p0 = PeAt(q, d0);
    float3 tx = PeAt(qx, dx) - p0, ty = PeAt(qy, dy) - p0;
    if (dot(tx, tx) > 0.04 || dot(ty, ty) > 0.04) return false;   // across an edge
    float3 ax = tx.x * B0.xyz + tx.y * B1.xyz + tx.z * B2.xyz;     // into the box frame
    float3 ay = ty.x * B0.xyz + ty.y * B1.xyz + ty.z * B2.xyz;
    float3 n = cross(ax, ay);
    float l = length(n);
    return l > 1e-9 && abs(n.y) > 0.85 * l;
}


// Catmull-Rom history fetch from 5 bilinear taps (keeps the history sharp)
float3 HistCR(float2 uv)
{
    float2 pos = uv * sz.xy;
    float2 c = floor(pos - 0.5) + 0.5;
    float2 f = pos - c;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 o12 = w2 / w12;
    float2 t0 = (c - 1.0) * sz.zw, t3 = (c + 2.0) * sz.zw, t12 = (c + o12) * sz.zw;
    float3 r = Hist.SampleLevel(Lin, float2(t12.x, t0.y), 0).rgb * (w12.x * w0.y)
             + Hist.SampleLevel(Lin, float2(t0.x, t12.y), 0).rgb * (w0.x * w12.y)
             + Hist.SampleLevel(Lin, t12, 0).rgb * (w12.x * w12.y)
             + Hist.SampleLevel(Lin, float2(t3.x, t12.y), 0).rgb * (w3.x * w12.y)
             + Hist.SampleLevel(Lin, float2(t12.x, t3.y), 0).rgb * (w12.x * w3.y);
    float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(0, r / wsum);
}

[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    int2 last = int2(sz.xy) - 1;
    if (p.x > last.x || p.y > last.y) return;
    float3 raw = Cur[p];
    float3 cy = ToY(Tm(raw));
    float3 m1 = 0, m2 = 0, cmin = 1e9, cmax = -1e9;
    float dBest = 0; int2 pBest = p;
    [unroll] for (int y = -1; y <= 1; y++)
    [unroll] for (int x = -1; x <= 1; x++) {
        int2 q = clamp(p + int2(x, y), 0, last);
        float3 s = ToY(Tm(Cur[q]));
        m1 += s; m2 += s * s; cmin = min(cmin, s); cmax = max(cmax, s);
        float d = Depth.Load(int3(q, 0));
        if (d > dBest) { dBest = d; pBest = q; }       // nearest surface (reverse depth)
    }
    float3 outc = raw;
    bool used = false;
    float carHit = 0;   // this pixel moves with the car (stored in the history's alpha; 2 = another car) - from FH5 / FH6, 2026-11-24
    if (misc.z > 2.5 && !(dBest > 0)) return;   // other-car pass: sky is never a car
    if (misc.z > 0.5) {
        // where the nearest surface around p was in this eye's previous frame
        float2 uv = (float2(pBest) + 0.5) * sz.zw;
        float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
        float3 ray = float3((ndc.x * (tanCur.x + tanCur.y) + tanCur.y - tanCur.x) * 0.5,
                            (ndc.y * (tanCur.z + tanCur.w) + tanCur.z - tanCur.w) * 0.5, 1);
        float3 pp, ppC = 0;
        bool dual = false;   // the road round the player's car: also the history moved with the car
        if (dBest > 0) {
            float3 pe = ray * (T.w / dBest);
            pp = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + T.xyz;
            if (misc.z > 2.5) {
                // another car (one pass per car after the main one, 2026-11-23): only the pixels inside its body are
                // written again, moved with the car's own motion (the box of the DLSS / FSR motion vectors)
                float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
                if (!(abs(loc.x) < 1.2 && loc.y > -0.3 && loc.y < 1.8 && abs(loc.z) < 2.8)) return;
                // never inside the player's own car (A carries its eye -> car-local matrix in this pass)
                float3 own = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + float3(A0.w, A1.w, A2.w);
                if (abs(own.x) < 1.25 && own.y > -0.15 && own.y < 1.9 && abs(own.z) < 2.9) return;
                pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
                carHit = 2;
            } else if (misc.z > 1.5) {
                // inside the player car (cabin, wheel, bonnet): it moves with the car
                float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
                if (abs(loc.x) < 1.25 && loc.y > -0.15 && loc.y < 1.9 && abs(loc.z) < 2.9 &&
                    !(misc.z > 2.1 && misc.z < 2.5 && RoadLike(pBest, loc))) {
                    pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
                    carHit = 1;
                } else if (misc.z > 2.1 && misc.z < 2.5 && abs(loc.x) < 2.6 && abs(loc.z) < 4.9 && loc.y > -50.0 && loc.y < 0.15) {   // (any depth: in the air the ground is far below)
                    // Chase view, the road round the car (2026-11-24): the game's contact shadow under and behind the car is
                    // painted on the road but moves with the car. Moved as road, the history held the shadow where the car
                    // was a frame ago and the clamp blotched it (FH4 with TAA). Both histories are fetched below and the one
                    // nearer this frame's pixel is kept: shadow follows the car, road texture the road.
                    ppC = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
                    dual = true;
                }
            }
        }
        else pp = ray.x * A0.xyz + ray.y * A1.xyz + ray.z * A2.xyz;      // sky: direction only
        if (pp.z > 1e-4) {
            float2 xy = pp.xy / pp.z;
            float2 ndcP = float2((2 * xy.x - (tanPrev.y - tanPrev.x)) / (tanPrev.x + tanPrev.y),
                                 (2 * xy.y - (tanPrev.z - tanPrev.w)) / (tanPrev.z + tanPrev.w));
            float2 uvP = float2(ndcP.x * 0.5 + 0.5, 0.5 - ndcP.y * 0.5);
            float2 uvH = (float2(p) + 0.5) * sz.zw + (uvP - uv);
            // car/world must match: in a turn the world slides out from behind the body, and there the history still
            // holds body colour that the colour clamp lets through at the edge (FH6 2026-10-02, here 2026-11-24)
            float hCar = Hist.SampleLevel(Lin, uvH, 0).a;
            if (all(uvH > 0) && all(uvH < 1) && abs(hCar - carHit) < 0.5) {
                float3 hy = ToY(Tm(HistCR(uvH)));
                if (dual && ppC.z > 1e-4) {
                    float2 xyC = ppC.xy / ppC.z;
                    float2 ndcC = float2((2 * xyC.x - (tanPrev.y - tanPrev.x)) / (tanPrev.x + tanPrev.y),
                                         (2 * xyC.y - (tanPrev.z - tanPrev.w)) / (tanPrev.z + tanPrev.w));
                    float2 uvC = (float2(p) + 0.5) * sz.zw + (float2(ndcC.x * 0.5 + 0.5, 0.5 - ndcC.y * 0.5) - uv);
                    if (all(uvC > 0) && all(uvC < 1)) {
                        float3 hyC = ToY(Tm(HistCR(uvC)));
                        if (abs(hyC.x - cy.x) < abs(hy.x - cy.x)) hy = hyC;
                    }
                }
                // Close up (cockpit, gauges) a small reprojection error is many pixels: when the
                // head moves, trust the history less there and clamp it harder (taa_near).
                float fb = abs(misc.w), band = 1.25;
                if (dBest > 0 && T.w / dBest < NEAR_DIST) {
                    float mv = length((uvP - uv) * sz.xy);       // pixels moved since last frame
                    float k = saturate(NEAR_STRENGTH * mv / 6.0);    // taa_near 1: full at 6 px, 2: 3 px
                    fb *= 1.0 - 0.7 * k;
                    band = lerp(1.25, 0.75, k);
                }
                float3 mu = m1 / 9, sig = sqrt(max(0, m2 / 9 - mu * mu));
                float3 lo = max(cmin, mu - band * sig), hi = min(cmax, mu + band * sig);
                hy = clamp(hy, lo, hi);                           // no ghosting from stale history
                float3 r = lerp(cy, hy, fb);
                used = true;
                float3 rgb = saturate(FromY(r));
                outc = ITm(min(rgb, 0.995));
            }
        }
    }
    OutHist[p] = float4(outc, carHit);
    if (misc.w < 0) outc = used ? outc * float3(1, 0.25, 0.25) : outc * float3(0.25, 0.25, 1);   // debug tint
    OutScene[p] = outc;
}

// Sharpening of the temporal AA output: AMD FidelityFX RCAS (FSR 1, MIT licence), on the
// 4-neighbour cross, in the reversible-tonemapped 0..1 range it expects. Reads this frame's
// history (the unsharpened AA result) and writes the game's scene image. misc.w = strength.
[numthreads(8, 8, 1)]
void SH(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    int2 last = int2(sz.xy) - 1;
    if (p.x > last.x || p.y > last.y) return;
    float3 b = Tm(Hist[clamp(p + int2(0, -1), 0, last)].rgb);
    float3 d = Tm(Hist[clamp(p + int2(-1, 0), 0, last)].rgb);
    float3 e = Tm(Hist[p].rgb);
    float3 f = Tm(Hist[clamp(p + int2(1, 0), 0, last)].rgb);
    float3 h = Tm(Hist[clamp(p + int2(0, 1), 0, last)].rgb);
    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));
    float3 hitMin = min(mn4, e) / (4.0 * mx4 + 1e-5);
    float3 hitMax = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0 - 1e-5);
    float3 lobeRGB = max(-hitMin, hitMax);
    // misc.w 0..1: RCAS up to its stock maximum; 1..2: its limit raised (centre gain 4x -> 10x)
    float lim = 0.1875 + 0.0375 * saturate(misc.w - 1.0);
    float lobe = max(-lim, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * saturate(misc.w);
    float3 r = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
    OutScene[p] = ITm(min(saturate(r), 0.995));
}
)";

// Depth snapshot, run right after the scene resolve while the MSAA depth is still the scene's:
// later in the frame FH4 reuses (aliases) that memory for other passes.
const char kDepthHlsl[] = R"(
RWTexture2D<float> OutDepth : register(u0);
#ifdef SINGLE
Texture2D<float> DepthSS : register(t1);
[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    uint w, h;
    DepthSS.GetDimensions(w, h);
    if (id.x >= w || id.y >= h) return;
    OutDepth[id.xy] = DepthSS.Load(int3(id.xy, 0));
}
#else
Texture2DMS<float> DepthMS : register(t1);
[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    uint w, h, n;
    DepthMS.GetDimensions(w, h, n);
    if (id.x >= w || id.y >= h) return;
    float d = 0;
    for (uint i = 0; i < n; i++) d = max(d, DepthMS.Load(int2(id.xy), i));   // nearest (reverse-Z)
    OutDepth[id.xy] = d;
}
#endif
)";

void TaaBarrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b)
{
    if (a == b) return;
    D3D12_RESOURCE_BARRIER br{};
    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    br.Transition.pResource = r;
    br.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    br.Transition.StateBefore = a;
    br.Transition.StateAfter = b;
    l->ResourceBarrier(1, &br);
}

void TaaFree()
{
    Taa& t = g_taa;
    if (t.cur) t.cur->Release();
    if (t.depth) t.depth->Release();
    t.depth = nullptr;
    for (auto*& r : t.hist) {
        if (r) r->Release();
        r = nullptr;
    }
    t.cur = nullptr;
    t.latest[0] = t.latest[1] = -1;
    t.w = t.h = 0;
}

bool TaaInit(ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT sceneFmt)
{
    Taa& t = g_taa;
    if (t.failed) return false;
    if (!t.init) {
        t.init = true;
        ID3DBlob *cs = nullptr, *err = nullptr, *sig = nullptr;
        char nearStr[16];
        char distStr[16];
        sprintf_s(nearStr, "%.2f", g_taaNear);
        sprintf_s(distStr, "%.2f", g_taaNearDist);
        const D3D_SHADER_MACRO defs[] = {{"NEAR_STRENGTH", nearStr}, {"NEAR_DIST", distStr}, {nullptr, nullptr}};
        if (FAILED(D3DCompile(kTaaHlsl, sizeof(kTaaHlsl) - 1, nullptr, defs, nullptr, "CS", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err))) {
            Log("taa: shader compile FAILED: %s", err ? (const char*)err->GetBufferPointer() : "?");
            t.failed = true;
            return false;
        }
        D3D12_DESCRIPTOR_RANGE rg[2] = {};
        rg[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        rg[0].NumDescriptors = 3;
        rg[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        rg[1].NumDescriptors = 2;
        rg[1].OffsetInDescriptorsFromTableStart = 3;
        D3D12_ROOT_PARAMETER rp[2] = {};
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.Num32BitValues = 56;   // 32 (TAA) + 24 (DLSS car motion)
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 2;
        rp[1].DescriptorTable.pDescriptorRanges = rg;
        D3D12_STATIC_SAMPLER_DESC ss{};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.MaxLOD = D3D12_FLOAT32_MAX;
        D3D12_ROOT_SIGNATURE_DESC rsd{2, rp, 1, &ss, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5 * kTaaBlocks,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        bool ok = SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err)) &&
                  SUCCEEDED(dev->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(),
                                                     IID_PPV_ARGS(&t.rs)));
        if (ok) {
            pd.pRootSignature = t.rs;
            pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
            ID3DBlob* dcs = nullptr;
            ok = SUCCEEDED(D3DCompile(kDepthHlsl, sizeof(kDepthHlsl) - 1, nullptr, nullptr, nullptr, "CS", "cs_5_0",
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &dcs, nullptr));
            D3D12_COMPUTE_PIPELINE_STATE_DESC pdd{};
            pdd.pRootSignature = t.rs;
            if (ok) pdd.CS = {dcs->GetBufferPointer(), dcs->GetBufferSize()};
            ok = ok && SUCCEEDED(dev->CreateComputePipelineState(&pdd, IID_PPV_ARGS(&t.psoDepth)));
            if (dcs) dcs->Release();
            dcs = nullptr;
            D3D_SHADER_MACRO single[] = {{"SINGLE", "1"}, {nullptr, nullptr}};
            ok = ok && SUCCEEDED(D3DCompile(kDepthHlsl, sizeof(kDepthHlsl) - 1, nullptr, single, nullptr, "CS",
                                            "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &dcs, nullptr));
            if (ok) pdd.CS = {dcs->GetBufferPointer(), dcs->GetBufferSize()};
            ok = ok && SUCCEEDED(dev->CreateComputePipelineState(&pdd, IID_PPV_ARGS(&t.psoDepthSS)));
            if (dcs) dcs->Release();
            ID3DBlob* scs = nullptr;
            ok = ok && SUCCEEDED(D3DCompile(kTaaHlsl, sizeof(kTaaHlsl) - 1, nullptr, defs, nullptr, "SH", "cs_5_0",
                                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &scs, nullptr));
            if (ok) {
                pdd.CS = {scs->GetBufferPointer(), scs->GetBufferSize()};
                ok = SUCCEEDED(dev->CreateComputePipelineState(&pdd, IID_PPV_ARGS(&t.psoSharp)));
            }
            if (scs) scs->Release();
            ok = ok && SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&t.pso))) &&
                 SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&t.heap))) &&
                 SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&t.fence)));
        }
        for (UINT i = 0; ok && i < kTaaAllocs; i++)
            ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&t.alloc[i])));
        ok = ok && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, t.alloc[0], nullptr,
                                                   IID_PPV_ARGS(&t.list)));
        if (ok) t.list->SetName(L"GrayHorizon TAA");
        if (ok) t.list->Close();
        if (cs) cs->Release();
        if (sig) sig->Release();
        if (err) err->Release();
        if (!ok) {
            Log("taa: pipeline setup FAILED");
            t.failed = true;
            return false;
        }
        t.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        t.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Log("taa: pipeline ready");
    }
    if (t.w == w && t.h == h && t.cur) return true;
    TaaFree();
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Format = sceneFmt;
    bool ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                     nullptr, IID_PPV_ARGS(&t.cur)));
    d.Format = DXGI_FORMAT_R32_FLOAT;
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ok = ok && SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                      IID_PPV_ARGS(&t.depth)));
    t.depthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    for (int i = 0; ok && i < 3; i++) {
        ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, nullptr,
                                                    IID_PPV_ARGS(&t.hist[i])));
        t.histState[i] = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }
    if (!ok) {
        Log("taa: could not allocate %ux%u history (VRAM?) - temporal AA off", w, h);
        TaaFree();
        t.failed = true;
        return false;
    }
    t.w = w, t.h = h, t.sceneFmt = sceneFmt;
    Log("taa: buffers %ux%u (scene format %d)", w, h, (int)sceneFmt);
    return true;
}

// Rotation (row vectors) transposed times another: A = Mc^T * Mp, rows of A.
void TaaMotion(const EyeRender& c, const EyeRender& p, float A[3][4], float T[4])
{
    const float* mc = c.camRot;   // mc[r*3+k]
    const float* mp = p.camRot;
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 3; k++) {
            // (Mc^T)[r][j] = mc[j*3+r]
            double v = 0;
            for (int j = 0; j < 3; j++) v += double(mc[j * 3 + r]) * double(mp[j * 3 + k]);
            A[r][k] = float(v);
        }
        A[r][3] = 0.f;
    }
    double dp[3] = {c.camPos[0] - p.camPos[0], c.camPos[1] - p.camPos[1], c.camPos[2] - p.camPos[2]};
    for (int k = 0; k < 3; k++) {
        double v = 0;
        for (int j = 0; j < 3; j++) v += dp[j] * double(mp[j * 3 + k]);
        T[k] = float(v);
    }
    T[3] = c.camNear;
}

// Our command list (allocator ring) and a fresh block of 5 descriptors in our heap.
// Player-car motion: B = Mc^T Rc^T, b = (camPos - carPos) Rc^T (current eye -> car-local);
// E = Rp Mp, e = (carPos' - camPos') Mp (car-local -> previous eye). False if the car is unknown.
volatile int g_outsideCam;   // camhook (DxSetOutsideCam): 1 hood, 2 bumper, 3 a plain 3D menu, 4 Forzavista - the game's exposure as in the chase view (FH4 2026-12-09)
volatile bool g_chaseOwn;   // camhook: the chase view is on (DxSetChase) - the player vehicle is measured, its box used
void OwnBoxApply(float B[3][4], float E[3][4]);   // below: the player vehicle's measured box (chase view)
bool ChaseRoadTest();   // below: the box floor follows the road (chase view) - the shaders' road test
bool CarMotion(const EyeRender& e, const EyeRender& pv, float B[3][4], float E[3][4])
{
    if (!(e.camValid & 4) || !(pv.camValid & 4)) return false;
    const float *Mc = e.camRot, *Rc = e.carRot, *Mp = pv.camRot, *Rp = pv.carRot;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            double b = 0, x = 0;
            for (int j = 0; j < 3; j++) {
                b += double(Mc[j * 3 + r]) * double(Rc[c * 3 + j]);
                x += double(Rp[r * 3 + j]) * double(Mp[j * 3 + c]);
            }
            B[r][c] = float(b);
            E[r][c] = float(x);
        }
    for (int c = 0; c < 3; c++) {
        double b = 0, x = 0;
        for (int j = 0; j < 3; j++) {
            b += (e.camPos[j] - e.carPos[j]) * double(Rc[c * 3 + j]);
            x += (pv.carPos[j] - pv.camPos[j]) * double(Mp[j * 3 + c]);
        }
        B[c][3] = float(b);
        E[c][3] = float(x);
    }
    OwnBoxApply(B, E);
    return true;
}

// A recenter or a seat move between this eye's two frames (2026-11-18): the game's camera jumps while the head stays, and
// DLSS / FSR / TAA blended the old view into that frame. Each record carries the head both ways - tracked (rp, rq) and
// as the game camera uses it (p, q: turned by the recenter yaw, moved by the recenter point and the seat). Between two
// frames with the same recenter and seat, q = r * rq with the same turn r, and p moved by r applied to rp's move.
bool ViewMapChanged(const EyeRender& e, const EyeRender& pv)
{
    // r = q * conj(rq) for each record (the canted turn is on both, so it cancels)
    auto turn = [](const EyeRender& x, double r[4]) {
        double ax = x.qx, ay = x.qy, az = x.qz, aw = x.qw, bx = -x.rqx, by = -x.rqy, bz = -x.rqz, bw = x.rqw;
        r[0] = aw * bx + ax * bw + ay * bz - az * by;
        r[1] = aw * by - ax * bz + ay * bw + az * bx;
        r[2] = aw * bz + ax * by - ay * bx + az * bw;
        r[3] = aw * bw - ax * bx - ay * by - az * bz;
    };
    double re[4], rp[4];
    turn(e, re), turn(pv, rp);
    double dot = fabs(re[0] * rp[0] + re[1] * rp[1] + re[2] * rp[2] + re[3] * rp[3]);
    if (dot < 0.99999) return true;   // about 0.5 deg
    // the tracked move turned by r: v' = v + 2w (u x v) + 2 u x (u x v), u = r.xyz
    double v[3] = {double(e.rpx) - pv.rpx, double(e.rpy) - pv.rpy, double(e.rpz) - pv.rpz};
    double u[3] = {rp[0], rp[1], rp[2]}, w = rp[3];
    double t[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
    double tt[3] = {u[1] * t[2] - u[2] * t[1], u[2] * t[0] - u[0] * t[2], u[0] * t[1] - u[1] * t[0]};
    double m[3] = {v[0] + 2 * w * t[0] + 2 * tt[0], v[1] + 2 * w * t[1] + 2 * tt[1], v[2] + 2 * w * t[2] + 2 * tt[2]};
    double ex = double(e.px) - pv.px - m[0], ey = double(e.py) - pv.py - m[1], ez = double(e.pz) - pv.pz - m[2];
    return ex * ex + ey * ey + ez * ez > 0.005 * 0.005;   // 5 mm (a seat press is 1 cm)
}
void ViewMapReset(int eye, const char* who)
{
    static ULONGLONG lastMs[2];
    static LONG said;
    ULONGLONG now = GetTickCount64();
    if (now - lastMs[eye & 1] > 500 && said < 50) {
        said++;
        Log("%s: eye %d history reset - view recentered or seat moved", who, eye);
    }
    lastMs[eye & 1] = now;
}

// (diagnostic 2026-11-18, FH3 one-frame jumps with DLSS / TAA, not FSR) the motion the history is moved by, against the
// head's own: between this eye's two frames the cockpit turns / steps in the eye by exactly what the tracked head did,
// unless a record is from the wrong moment - then DLSS and TAA pull last frame's picture from the wrong place.
void MotionDiag(const EyeRender& e, const EyeRender& pv, const char* who)
{
    static LONG said;
    if (said >= 300 || !(e.camValid & 4) || !(pv.camValid & 4)) return;
    auto K = [](const EyeRender& r, double o[3][3]) {   // car-local -> eye
        for (int a = 0; a < 3; a++)
            for (int b = 0; b < 3; b++) {
                double v = 0;
                for (int j = 0; j < 3; j++) v += double(r.carRot[a * 3 + j]) * double(r.camRot[j * 3 + b]);
                o[a][b] = v;
            }
    };
    double Ke[3][3], Kp[3][3];
    K(e, Ke), K(pv, Kp);
    double tr = 0;   // trace(Kp^T Ke)
    for (int a = 0; a < 3; a++)
        for (int j = 0; j < 3; j++) tr += Kp[j][a] * Ke[j][a];
    double c = (tr - 1.0) * 0.5;
    double turn = acos(c > 1.0 ? 1.0 : (c < -1.0 ? -1.0 : c)) * 57.29578;
    double qd = fabs(double(e.rqx) * pv.rqx + double(e.rqy) * pv.rqy + double(e.rqz) * pv.rqz + double(e.rqw) * pv.rqw);
    double head = 2.0 * acos(qd > 1.0 ? 1.0 : qd) * 57.29578;
    double le[3], lp[3];   // the eye in the car's own axes
    for (int a = 0; a < 3; a++) {
        le[a] = lp[a] = 0;
        for (int j = 0; j < 3; j++) {
            le[a] += (e.camPos[j] - e.carPos[j]) * double(e.carRot[a * 3 + j]);
            lp[a] += (pv.camPos[j] - pv.carPos[j]) * double(pv.carRot[a * 3 + j]);
        }
    }
    double step = sqrt((le[0] - lp[0]) * (le[0] - lp[0]) + (le[1] - lp[1]) * (le[1] - lp[1]) + (le[2] - lp[2]) * (le[2] - lp[2]));
    double hx = e.rpx - pv.rpx, hy = e.rpy - pv.rpy, hz = e.rpz - pv.rpz, hstep = sqrt(hx * hx + hy * hy + hz * hz);
    if (fabs(turn - head) <= 1.0 && fabs(step - hstep) <= 0.02) return;
    said++;
    double cm[3] = {e.carPos[0] - pv.carPos[0], e.carPos[1] - pv.carPos[1], e.carPos[2] - pv.carPos[2]};
    Log("motion: JUMP (%s) eye %d frame %u->%u: cockpit turned %.2f deg in the eye, head %.2f | eye stepped %.3f m in the car "
        "(right %.3f up %.3f fwd %.3f), head %.3f | car moved %.3f m",
        who, e.eye, pv.frameNo, e.frameNo, turn, head, step, le[0] - lp[0], le[1] - lp[1], le[2] - lp[2], hstep,
        sqrt(cm[0] * cm[0] + cm[1] * cm[1] + cm[2] * cm[2]));
}

// The other-car passes: the player car's eye -> car-local matrix (B, same layout) in the A slot, so they skip the
// player's own car; unknown car: a matrix that puts every pixel far outside its box (2026-11-23).
void OwnCarIntoA(const float (*ownB)[4], float A[3][4])
{
    if (ownB) {
        memcpy(A, ownB, sizeof(float) * 12);
        return;
    }
    memset(A, 0, sizeof(float) * 12);
    A[0][3] = 1.0e6f;
}

// Another car, by its slots in this frame's and the previous frame's records: the same two transforms.
volatile LONG g_ocOn = 1;         // gh3vr.ini other_cars (re-read every 5 s)
volatile LONG g_ocPasses, g_ocUnmatched;
bool OtherCarMotion(const EyeRender& e, int i, const EyeRender& pv, float B[3][4], float E[3][4])
{
    int j = -1;
    for (int q = 0; q < pv.nCars && q < kOtherCars; q++)
        if (pv.ocId[q] == e.ocId[i]) j = q;
    if (j < 0) return false;
    const float *Mc = e.camRot, *Rc = e.ocRot[i], *Mp = pv.camRot, *Rp = pv.ocRot[j];
    const double *Pc = e.ocPos[i], *Pp = pv.ocPos[j];
    double mx = Pc[0] - Pp[0], my = Pc[1] - Pp[1], mz = Pc[2] - Pp[2];
    if (mx * mx + my * my + mz * mz > 9.0) return false;   // > 3 m in two frames: respawned / another car in the object
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) {
            double b = 0, x = 0;
            for (int k = 0; k < 3; k++) {
                b += double(Mc[k * 3 + r]) * double(Rc[c * 3 + k]);
                x += double(Rp[r * 3 + k]) * double(Mp[k * 3 + c]);
            }
            B[r][c] = float(b);
            E[r][c] = float(x);
        }
    for (int c = 0; c < 3; c++) {
        double b = 0, x = 0;
        for (int k = 0; k < 3; k++) {
            b += (e.camPos[k] - Pc[k]) * double(Rc[c * 3 + k]);
            x += (Pp[k] - pv.camPos[k]) * double(Mp[k * 3 + c]);
        }
        B[c][3] = float(b);
        E[c][3] = float(x);
    }
    return true;
}

ID3D12GraphicsCommandList* TaaBegin(UINT* ai, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu,
                                    ID3D12PipelineState* pso)
{
    Taa& t = g_taa;
    *ai = t.allocIdx++ % kTaaAllocs;
    if (t.fence->GetCompletedValue() < t.allocFence[*ai]) {
        InterlockedIncrement(&g_taaAllocWaits);
        t.fence->SetEventOnCompletion(t.allocFence[*ai], t.ev);
        // (was 100 ms, then the allocator was reset anyway - undefined while the GPU still runs its commands: under a
        // maxed GPU a hitch could make our TAA / upscaler / depth jobs run half-overwritten commands. 2 s, then say so.)
        if (WaitForSingleObject(t.ev, 2000) != WAIT_OBJECT_0 && t.fence->GetCompletedValue() < t.allocFence[*ai]) {
            static volatile LONG late;
            if (InterlockedIncrement(&late) <= 5) Log("gpu jobs: an allocator was still in use after 2 s - reused anyway (GPU hung?)");
        }
    }
    GhResetList(t.alloc[*ai], t.list, pso, "the mod's GPU job list (TAA / upscaler / depth)");
    UINT base = TaaRingBlock();
    *cpu = t.heap->GetCPUDescriptorHandleForHeapStart();
    cpu->ptr += SIZE_T(base) * t.inc;
    *gpu = t.heap->GetGPUDescriptorHandleForHeapStart();
    gpu->ptr += UINT64(base) * t.inc;
    return t.list;
}

void TaaSubmit(ID3D12CommandQueue* q, UINT ai, const char* what = "the mod's TAA / depth list")
{
    Taa& t = g_taa;
    if (GhCloseList(t.list, what)) {
        ID3D12CommandList* lists[] = {t.list};
        o_Exec(q, 1, lists);   // the original: our queue use must not change "the game queue"
        GhDevCheck(what);
    }
    q->Signal(t.fence, ++t.fenceVal);
    t.allocFence[ai] = t.fenceVal;
}

// ---- other cars' size from depth (2026-11-23) -------------------------------------------------------------------
// The other-car box (|x| < 1.2, -0.3 < y < 1.8, |z| < 2.8, car-local) fits a car; a bus or a semi's trailer stuck out
// of it and was moved as static scenery (torn in TAA, the warp and DLSS / FSR). Right after the depth snapshot, one
// pass per nearby car counts the solid surface in its own frame: 48 length bins (0.5 m, -12..12 m) x 20 height bins
// (0.25 m, 0..5 m), only within 1.35 m of its middle line and above 0.5 m (no road). Read back a few frames later:
// the box grows front and back through unbroken bins beyond the car's middle, then up through unbroken rows over that
// length - a gap of half a metre (the car behind, a bridge over the roof) stops it. Grown only when two readings in a
// row agree, shrunk slowly (a part hidden for a moment). The box goes into the car's matrices (OcBoxApply): the box
// test in every shader stays the car box, in stretched coordinates.
const char kCarSizeHlsl[] = R"(
cbuffer C : register(b0) {
    float4 B0; float4 B1; float4 B2;   // eye -> car-local (xyz rows, w = translation)
    float4 tanE;                       // tan left, right, up, down
    float4 sz;                         // depth w, h, 1/w, 1/h
    float4 misc;                       // jitter ndc xy, near plane, car slot
};
Texture2D<float> Depth : register(t1);
RWByteAddressBuffer Hist : register(u0);
[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (p.x >= int(sz.x) || p.y >= int(sz.y)) return;
    float d = Depth.Load(int3(p, 0));
    if (!(d > 0)) return;
    float2 uv = (float2(p) + 0.5) * sz.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float3 ray = float3((ndc.x * (tanE.x + tanE.y) + tanE.y - tanE.x) * 0.5,
                        (ndc.y * (tanE.z + tanE.w) + tanE.z - tanE.w) * 0.5, 1);
    float3 pe = ray * (misc.z / d);
    float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
    if (!(abs(loc.x) < 1.35 && loc.y > 0.5 && loc.y < 5.0 && abs(loc.z) < 12.0)) return;
    uint zb = min(47u, uint((loc.z + 12.0) * 2.0));
    uint yb = min(19u, uint(loc.y * 4.0));
    Hist.InterlockedAdd(((uint(misc.w) * 48u + zb) * 20u + yb) * 4u, 1u);
}
)";
// The road around the player's vehicle in the chase view (2026-11-24): every 4th pixel each way, the solid surface in a
// ring round the vehicle (beside it 1.4..3.2 m out, before and behind it 3..6 m), its height in the vehicle's frame in
// 1 cm bins (-1.5..0.5 m), per quarter (left / right x behind / in front), with the x and z sums (cm) per bin for where
// the samples lay. GroundAnalyze fits the road plane to the four quarters' most common height.
const char kGroundHlsl[] = R"(
cbuffer C : register(b0) {
    float4 B0; float4 B1; float4 B2;   // eye -> vehicle-local (xyz rows, w = translation)
    float4 tanE;                       // tan left, right, up, down
    float4 sz;                         // depth w, h, 1/w, 1/h
    float4 misc;                       // jitter ndc xy, near plane, byte offset of the ground bins
};
Texture2D<float> Depth : register(t1);
RWByteAddressBuffer Hist : register(u0);
[numthreads(8, 8, 1)]
void CS(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy) * 4;
    if (p.x >= int(sz.x) || p.y >= int(sz.y)) return;
    float d = Depth.Load(int3(p, 0));
    if (!(d > 0)) return;
    float2 uv = (float2(p) + 0.5) * sz.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float3 ray = float3((ndc.x * (tanE.x + tanE.y) + tanE.y - tanE.x) * 0.5,
                        (ndc.y * (tanE.z + tanE.w) + tanE.z - tanE.w) * 0.5, 1);
    float3 pe = ray * (misc.z / d);
    float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
    float ax = abs(loc.x), az = abs(loc.z);
    bool beside = ax > 1.4 && ax < 3.2 && az < 3.0;
    bool ends = ax < 3.2 && az >= 3.0 && az < 6.0;
    if (!(beside || ends) || !(loc.y > -1.5 && loc.y < 0.5)) return;
    uint q = (loc.x < 0 ? 0u : 1u) + (loc.z < 0 ? 0u : 2u);
    uint yb = min(199u, uint((loc.y + 1.5) * 100.0));
    uint at = uint(misc.w) + (q * 200u + yb) * 12u;
    Hist.InterlockedAdd(at, 1u);
    Hist.InterlockedAdd(at + 4u, uint(int(round(loc.x * 100.0))));
    Hist.InterlockedAdd(at + 8u, uint(int(round(loc.z * 100.0))));
}
)";
constexpr int kCsZ = 48, kCsY = 20, kCsSlots = 4;
constexpr int kGrQ = 4, kGrY = 200;
constexpr UINT kCsCarsBytes = UINT(kOtherCars + 1) * kCsZ * kCsY * 4;   // + the player's own vehicle (chase view)
constexpr UINT kCsBytes = kCsCarsBytes + UINT(kGrQ * kGrY * 3 * 4);       // + the road round it (chase view)
struct CarSizeSlot {
    ID3D12Resource* rb;
    UINT64 fence;
    bool busy;
    bool ground;   // the road round the player's vehicle was measured too (chase view)
    bool ownRoad;  // the player's vehicle was measured in heights above the road (else above its origin)
    int eye;       // the eye this depth was drawn for (the road diagnostic)
    int n;
    unsigned long long id[kOtherCars + 1];
};
struct CarSize {
    bool init, failed;
    ID3D12PipelineState* pso;
    ID3D12PipelineState* psoG;   // the road round the player's vehicle (null: not measured)
    ID3D12Resource *uav, *zero;
    CarSizeSlot s[kCsSlots];
} g_cs;
struct OcBoxE {
    float zmin = -2.8f, zmax = 2.8f, top = 1.8f;      // the box now
    float pzmin = -2.8f, pzmax = 2.8f, ptop = 1.8f;   // the last reading
    ULONGLONG ms = 0;
};
std::map<unsigned long long, OcBoxE> g_ocBox;
SRWLOCK g_ocBoxLock = SRWLOCK_INIT;
volatile LONG g_ocSizeOn = 1;          // gh6vr.ini other_cars_size
volatile LONG g_csReads, g_csNoView;   // (5 s) readings used, cars too hidden to measure
constexpr unsigned long long kOwnBoxId = ~0ull;   // g_ocBox key of the player's own vehicle (chase view)

bool CarSizeInit(ID3D12Device* dev)
{
    CarSize& c = g_cs;
    if (c.failed) return false;
    if (c.init) return true;
    c.init = true;
    ID3DBlob *cs = nullptr, *err = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kCarSizeHlsl, sizeof(kCarSizeHlsl) - 1, nullptr, nullptr, nullptr, "CS", "cs_5_0",
                                   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err));
    if (!ok) Log("car size: shader compile FAILED: %s", err ? (const char*)err->GetBufferPointer() : "?");
    if (ok) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = g_taa.rs;
        pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        ok = SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&c.pso)));
    }
    if (ok) {   // the road round the player's vehicle (chase view): without it the box floor stays as it was
        ID3DBlob *gs = nullptr, *gerr = nullptr;
        if (SUCCEEDED(D3DCompile(kGroundHlsl, sizeof(kGroundHlsl) - 1, nullptr, nullptr, nullptr, "CS", "cs_5_0",
                                 D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &gs, &gerr))) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC gd{};
            gd.pRootSignature = g_taa.rs;
            gd.CS = {gs->GetBufferPointer(), gs->GetBufferSize()};
            if (FAILED(dev->CreateComputePipelineState(&gd, IID_PPV_ARGS(&c.psoG)))) c.psoG = nullptr;
        } else {
            Log("road plane: shader compile FAILED: %s", gerr ? (const char*)gerr->GetBufferPointer() : "?");
        }
        if (gs) gs->Release();
        if (gerr) gerr->Release();
        Log("road plane: %s", c.psoG ? "ready (the chase view's car box floor follows the road)" : "FAILED - fixed box floor");
    }
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = kCsBytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES hp{};
    if (ok) {
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&c.uav)));
        bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    }
    if (ok) {
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                                    nullptr, IID_PPV_ARGS(&c.zero)));
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (ok && SUCCEEDED(c.zero->Map(0, &none, &p))) {
            memset(p, 0, kCsBytes);
            c.zero->Unmap(0, nullptr);
        } else {
            ok = false;
        }
    }
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    for (int i = 0; ok && i < kCsSlots; i++)
        ok = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&c.s[i].rb)));
    if (cs) cs->Release();
    if (err) err->Release();
    if (!ok) {
        Log("car size: setup FAILED - other cars keep the car box");
        c.failed = true;
        return false;
    }
    Log("car size: ready (other cars' box from depth; other_cars_size=0 turns it off)");
    return true;
}

// One car's reading (h: 48 x 20 counts) into its box.
void CarSizeAnalyze(const UINT* h, unsigned long long id, ULONGLONG now)
{
    UINT col[kCsZ];
    UINT coreMax = 0, coreSum = 0;
    for (int z = 0; z < kCsZ; z++) {
        UINT s = 0;
        for (int y = 2; y < kCsY; y++) s += h[z * kCsY + y];
        col[z] = s;
        if (z >= 19 && z <= 28) coreSum += s, coreMax = s > coreMax ? s : coreMax;   // z -2.5..2.5 m: the car itself
    }
    if (coreSum < 40) {   // too far, hidden or off screen: nothing to learn
        InterlockedIncrement(&g_csNoView);
        return;
    }
    const UINT thr = coreMax / 25 > 3 ? coreMax / 25 : 3;
    int zl = 19, zh = 28;
    while (zh + 1 < kCsZ && col[zh + 1] >= thr) zh++;
    while (zl - 1 >= 0 && col[zl - 1] >= thr) zl--;
    UINT row[kCsY] = {}, rowCore = 0;
    for (int y = 2; y < kCsY; y++) {
        for (int z = zl; z <= zh; z++) row[y] += h[z * kCsY + y];
        if (y <= 6) rowCore = row[y] > rowCore ? row[y] : rowCore;   // 0.5..1.75 m: the car's body
    }
    const UINT thrRow = rowCore / 25 > 3 ? rowCore / 25 : 3;
    int yh = 6;
    while (yh + 1 < kCsY && row[yh + 1] >= thrRow) yh++;
    float mzmax = zh > 28 ? (std::max)(2.8f, -12.f + float(zh + 1) * 0.5f + 0.2f) : 2.8f;
    float mzmin = zl < 19 ? (std::min)(-2.8f, -12.f + float(zl) * 0.5f - 0.2f) : -2.8f;
    float mtop = yh > 6 ? (std::max)(1.8f, float(yh + 1) * 0.25f + 0.15f) : 1.8f;
    float kShrink = 0.01f;   // per reading (~1 m/s at 90 readings a second)
    if (id == kOwnBoxId) {
        // The player's own vehicle (chase view) does not change size while driving: a tree crown, a ledge or a car
        // behind read for a moment as body made a normal car 5-9 m (FH3 / FH4, 2026-11-24) and its box swallowed the
        // road round it. Bigger only after kOwnBigRun readings in a row say so (a truck: about half a second), never
        // past a lorry's size, and back to the car box quickly.
        static int bigRun;
        bool big = mzmax - mzmin > 6.4f || mtop > 2.2f;
        bool sane = mzmax - mzmin < 16.f && mtop < 4.5f;
        bigRun = big && sane ? bigRun + 1 : 0;
        if (bigRun < 40) mzmin = -2.8f, mzmax = 2.8f, mtop = 1.8f;
        kShrink = 0.05f;
    }
    AcquireSRWLockExclusive(&g_ocBoxLock);
    OcBoxE& b = g_ocBox[id];
    // grow: to what this reading AND the last one both show
    float gzmax = (std::min)(mzmax, b.pzmax), gzmin = (std::max)(mzmin, b.pzmin), gtop = (std::min)(mtop, b.ptop);
    b.zmax = gzmax > b.zmax ? gzmax : (std::max)(mzmax, b.zmax - kShrink);
    b.zmin = gzmin < b.zmin ? gzmin : (std::min)(mzmin, b.zmin + kShrink);
    b.top = gtop > b.top ? gtop : (std::max)(mtop, b.top - kShrink);
    b.pzmax = mzmax, b.pzmin = mzmin, b.ptop = mtop;
    b.ms = now;
    if (g_ocBox.size() > 256)   // forget cars not measured for 10 s
        for (auto it = g_ocBox.begin(); it != g_ocBox.end();)
            it = now - it->second.ms > 10000 ? g_ocBox.erase(it) : std::next(it);
    ReleaseSRWLockExclusive(&g_ocBoxLock);
    InterlockedIncrement(&g_csReads);
}

// The road plane in the player vehicle's frame (chase view): y = g0 + gx x + gz z (m). GroundAnalyze writes it from
// each reading (the TAA list's collect), OwnBoxApply puts the box floor g_chaseMargin above it.
struct GroundE {
    bool have, pend;
    float g0, gx, gz;      // the plane now
    float pg0;             // a reading 25 cm+ off, waiting for a second one to agree
    int nq;                // quarters used in the last reading
    ULONGLONG ms;
    // Where the road usually is under this car (a slow average while it stays near). Off by more than kRoadNear - a jump,
    // a big bump - the car is airborne: the box keeps the usual height and the warp's apron is off, back only after
    // kRoadBackMs near again (2026-11-24: on big jumps the falling road dragged the box down and the apron flickered on
    // and off as readings came and went - the road under the car jittered for half a second).
    // Airborne (nearNow false) only with the road BELOW the usual height, or nothing at all in the ring's band. Off road -
    // grass, gravel, bushes: no clear surface, or a "road" read well above the car origin - the car is still on the
    // ground: the apron stays on, the box keeps the usual height (useNow false: this reading is not believed for the box).
    // (FH5 2026-11-26: a minute off road found no road plane, the apron switched to its airborne band and the ground round
    // the car moved with the car; some readings put the road 34 cm above the car origin.)
    bool restHave, nearNow, useNow;
    float rest;
    ULONGLONG nearSince, farSince;   // (far for 3 s with good readings: the usual height was learnt wrong - learn again)
    int farN;                        // readings since farSince (the relearn wants steady readings, not a few bushes)
    ULONGLONG seen;                  // the last reading of any kind (plane or not)
} g_ground;
constexpr float kRoadNear = 0.12f;   // back on the road under this...
constexpr float kRoadAir = 0.25f;    // ...airborne only past this (FH4's road reads +-10 cm on bumps: 0.12 both ways
                                     // switched the apron off again and again - its car shadow doubled, 2026-11-24)
volatile LONG g_grAir;               // (5 s) times the car went airborne
double g_grEyeSum[2]; LONG g_grEyeN[2];   // (5 s) the road height per eye (collect thread)
constexpr ULONGLONG kRoadBackMs = 300;
volatile LONG g_grReads, g_grMiss;      // (5 s) readings used / with no road found
volatile float g_chaseMargin = 0.03f;   // camhook (chase_floor_margin): the box floor this far above the road

void GroundAnalyze(const UINT* h, ULONGLONG now, int eye)
{
    // Where most of what the ring sees lies - any surface, grass and bushes too (-9: nothing in its -1.5..0.5 m band):
    // the airborne test when no road plane is found.
    UINT all = 0;
    for (int i = 0; i < kGrQ * kGrY; i++) all += h[i * 3];
    float coarse = -9.f;
    if (all >= 30) {
        UINT acc = 0;
        for (int b = 0; b < kGrY && coarse < -8.f; b++) {
            for (int q = 0; q < kGrQ; q++) acc += h[(q * kGrY + b) * 3];
            if (acc * 2 > all) coarse = -1.5f + (b + 0.5f) * 0.01f;
        }
    }
    auto noPlane = [&](bool low) {
        InterlockedIncrement(&g_grMiss);
        AcquireSRWLockExclusive(&g_ocBoxLock);
        GroundE& g = g_ground;
        g.seen = now;
        g.useNow = false;
        if (g.restHave) {
            low = low || coarse < g.rest - (g.nearNow ? kRoadAir : kRoadNear);
            if (g.nearNow && low) InterlockedIncrement(&g_grAir);
            if (!low && !g.nearNow) g.nearSince = now;
            g.nearNow = !low;
        }
        ReleaseSRWLockExclusive(&g_ocBoxLock);
    };
    float px[kGrQ], py[kGrQ], pz[kGrQ];
    int n = 0;
    for (int q = 0; q < kGrQ; q++) {
        const UINT* H = h + q * kGrY * 3;
        UINT total = 0;
        for (int b = 0; b < kGrY; b++) total += H[b * 3];
        if (total < 30) continue;
        int m = -1;
        UINT best = 0;
        for (int b = 2; b < kGrY - 2; b++) {
            UINT w = H[(b - 2) * 3] + H[(b - 1) * 3] + H[b * 3] + H[(b + 1) * 3] + H[(b + 2) * 3];
            if (w > best) best = w, m = b;
        }
        if (m < 0 || best * 10 < total * 3) continue;   // no surface that dominates (a wall, a rail, grass...)
        double cnt = 0, sy = 0, sx = 0, sz = 0;
        for (int b = (std::max)(0, m - 3); b <= (std::min)(kGrY - 1, m + 3); b++) {
            UINT c = H[b * 3];
            cnt += c;
            sy += double(c) * (-1.5 + (b + 0.5) * 0.01);
            sx += double(int(H[b * 3 + 1]));
            sz += double(int(H[b * 3 + 2]));
        }
        if (cnt < 1) continue;
        px[n] = float(sx / cnt / 100.0), py[n] = float(sy / cnt), pz[n] = float(sz / cnt / 100.0);
        n++;
    }
    // Robustness (FH4 2026-11-24: one quarter alone read the road 1.47 m below the car - a drop beside it - and the box
    // floor went with it): quarters more than 15 cm from the others' median are dropped, two must remain, and a road
    // more than 0.9 m below / 0.4 m above the car origin is not believed.
    if (n >= 2) {
        float srt[kGrQ];
        for (int i = 0; i < n; i++) srt[i] = py[i];
        std::sort(srt, srt + n);
        float med = n & 1 ? srt[n / 2] : 0.5f * (srt[n / 2 - 1] + srt[n / 2]);
        int k = 0;
        for (int i = 0; i < n; i++)
            if (fabsf(py[i] - med) <= 0.15f) px[k] = px[i], py[k] = py[i], pz[k] = pz[i], k++;
        n = k;
    }
    if (n < 2) {
        noPlane(false);
        return;
    }
    float g0 = 0, gx = 0, gz = 0;
    bool fit = false;
    if (n >= 3) {   // least squares y = g0 + gx x + gz z
        double S[3][4] = {};
        for (int i = 0; i < n; i++) {
            double r[3] = {1.0, px[i], pz[i]};
            for (int a = 0; a < 3; a++) {
                for (int b = 0; b < 3; b++) S[a][b] += r[a] * r[b];
                S[a][3] += r[a] * py[i];
            }
        }
        bool okSolve = true;
        for (int c = 0; c < 3 && okSolve; c++) {   // Gauss-Jordan with partial pivoting
            int piv = c;
            for (int r = c + 1; r < 3; r++)
                if (fabs(S[r][c]) > fabs(S[piv][c])) piv = r;
            if (fabs(S[piv][c]) < 1e-6) {
                okSolve = false;
                break;
            }
            for (int k = 0; k < 4; k++) std::swap(S[c][k], S[piv][k]);
            for (int r = 0; r < 3; r++) {
                if (r == c) continue;
                double f = S[r][c] / S[c][c];
                for (int k = 0; k < 4; k++) S[r][k] -= f * S[c][k];
            }
        }
        if (okSolve) {
            g0 = float(S[0][3] / S[0][0]), gx = float(S[1][3] / S[1][1]), gz = float(S[2][3] / S[2][2]);
            fit = fabsf(gx) < 0.15f && fabsf(gz) < 0.15f;   // under ~8.5 degrees against the car
        }
    }
    if (!fit) {   // one or two quarters, or no sane fit: a level road at their mean height
        g0 = 0, gx = 0, gz = 0;
        for (int i = 0; i < n; i++) g0 += py[i];
        g0 /= float(n);
    }
    if (eye == 0 || eye == 1) g_grEyeSum[eye] += g0, g_grEyeN[eye]++;
    if (g0 < -0.9f || g0 > 0.4f) {
        noPlane(g0 < 0.f);   // far above the road: airborne; a road above the car: not believed (bushes...)
        return;
    }
    AcquireSRWLockExclusive(&g_ocBoxLock);
    GroundE& g = g_ground;
    g.seen = now;
    if (!g.have || now - g.ms > 1000) {
        g.g0 = g0, g.gx = gx, g.gz = gz, g.have = true, g.pend = false;
    } else if (fabsf(g0 - g.g0) > 0.25f) {   // a jump: only once a second reading agrees
        if (g.pend && fabsf(g0 - g.pg0) < 0.1f) {
            g.g0 = g0, g.gx = gx, g.gz = gz, g.pend = false;
        } else {
            g.pend = true, g.pg0 = g0;
            ReleaseSRWLockExclusive(&g_ocBoxLock);
            return;
        }
    } else {
        g.g0 += 0.5f * (g0 - g.g0), g.gx += 0.5f * (gx - g.gx), g.gz += 0.5f * (gz - g.gz);
        g.pend = false;
    }
    g.nq = n;
    g.ms = now;
    if (!g.restHave) g.rest = g.g0, g.restHave = true;
    float up = g.g0 - g.rest;   // the road against its usual height: above (+) / below (-)
    bool use = fabsf(up) < (g.useNow ? kRoadAir : kRoadNear);     // believed for the box
    bool onRoad = -up < (g.nearNow ? kRoadAir : kRoadNear);       // not airborne ('near' is a Windows macro)
    if (g.nearNow && !onRoad) InterlockedIncrement(&g_grAir);
    if (use) g.farSince = 0, g.farN = 0;
    else if (!g.farSince) g.farSince = now, g.farN = 1;
    else if (++g.farN >= 150 && now - g.farSince > 3000) g.rest = g.g0, g.farSince = 0, g.farN = 0, use = onRoad = true;
    if (use) g.rest += 0.01f * (g.g0 - g.rest);   // ~1 s at 90 readings a second, only while believed
    if (onRoad && !g.nearNow) g.nearSince = now;
    g.nearNow = onRoad;
    g.useNow = use;
    ReleaseSRWLockExclusive(&g_ocBoxLock);
    InterlockedIncrement(&g_grReads);
}

void CarSizeCollect()
{
    CarSize& c = g_cs;
    UINT64 done = g_taa.fence->GetCompletedValue();
    ULONGLONG now = GetTickCount64();
    for (auto& s : c.s) {
        if (!s.busy || s.fence > done) continue;
        void* p = nullptr;
        D3D12_RANGE rr{0, kCsBytes};
        if (SUCCEEDED(s.rb->Map(0, &rr, &p))) {
            for (int i = 0; i < s.n; i++) {
                // the player's vehicle measured against the origin (no road plane yet) is not mixed with road heights
                if (s.id[i] == kOwnBoxId && !s.ownRoad) continue;
                CarSizeAnalyze(static_cast<const UINT*>(p) + i * kCsZ * kCsY, s.id[i], now);
            }
            if (s.ground) GroundAnalyze(static_cast<const UINT*>(p) + kCsCarsBytes / 4, now, s.eye);
            D3D12_RANGE none{0, 0};
            s.rb->Unmap(0, &none);
        }
        s.busy = false;
    }
}

// In TaaDepthCopy's list, after the snapshot (t.depth is a shader resource, our root signature and heap are set):
// the counting passes and the copy to a readback slot. Returns the slot (CarSizeSubmitted after the submit) or -1.
int CarSizeRecord(ID3D12GraphicsCommandList* l, ID3D12Device* dev, const EyeRender& e)
{
    Taa& t = g_taa;
    // the player's own vehicle too while in the chase view (chase_view=3d): the camera sees all of it (2026-11-24)
    const bool own = g_chaseOwn && (e.camValid & 4);
    if (!g_ocSizeOn || (e.camValid & 3) != 3 || (!own && (!g_ocOn || e.nCars <= 0))) return -1;
    if (!CarSizeInit(dev)) return -1;
    CarSizeCollect();
    CarSize& c = g_cs;
    int si = -1;
    for (int i = 0; i < kCsSlots && si < 0; i++)
        if (!c.s[i].busy) si = i;
    if (si < 0) return -1;
    CarSizeSlot& s = c.s[si];
    struct { float B[3][4]; float tan[4]; float sz[4]; float misc[4]; } k{};
    int idx[kOtherCars], n = 0;
    for (int i = 0; g_ocOn && i < e.nCars && i < kOtherCars; i++) {
        const double* P = e.ocPos[i];
        double dx = P[0] - e.camPos[0], dy = P[1] - e.camPos[1], dz = P[2] - e.camPos[2];
        if (dx * dx + dy * dy + dz * dz < 80.0 * 80.0) idx[n++] = i;
    }
    if (!n && !own) return -1;
    UINT base = TaaRingBlock();
    D3D12_CPU_DESCRIPTOR_HANDLE h = t.heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(base) * t.inc;
    D3D12_GPU_DESCRIPTOR_HANDLE g = t.heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += UINT64(base) * t.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateShaderResourceView(nullptr, &sv, h);   // t0 unused
    h.ptr += t.inc;
    dev->CreateShaderResourceView(t.depth, &sv, h);
    h.ptr += t.inc;
    dev->CreateShaderResourceView(nullptr, &sv, h);   // t2 unused
    h.ptr += t.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC bv{};
    bv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    bv.Format = DXGI_FORMAT_R32_TYPELESS;
    bv.Buffer.NumElements = kCsBytes / 4;
    bv.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    dev->CreateUnorderedAccessView(c.uav, nullptr, &bv, h);
    h.ptr += t.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateUnorderedAccessView(nullptr, nullptr, &uv, h);   // u1 unused
    // (the counting buffer rests in COPY_DEST between frames)
    l->CopyBufferRegion(c.uav, 0, c.zero, 0, kCsBytes);
    TaaBarrier(l, c.uav, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    l->SetPipelineState(c.pso);
    l->SetComputeRootDescriptorTable(1, g);
    k.tan[0] = e.tanL, k.tan[1] = e.tanR, k.tan[2] = e.tanU, k.tan[3] = e.tanD;
    k.sz[0] = float(t.w), k.sz[1] = float(t.h), k.sz[2] = 1.f / float(t.w), k.sz[3] = 1.f / float(t.h);
    k.misc[0] = e.jitNdc[0], k.misc[1] = e.jitNdc[1], k.misc[2] = e.camNear;
    const float* Mc = e.camRot;
    for (int m = 0; m < n; m++) {
        int i = idx[m];
        const float* Rc = e.ocRot[i];
        const double* P = e.ocPos[i];
        for (int r = 0; r < 3; r++) {
            for (int cc = 0; cc < 3; cc++) {
                double b = 0;
                for (int q = 0; q < 3; q++) b += double(Mc[q * 3 + r]) * double(Rc[cc * 3 + q]);
                k.B[r][cc] = float(b);
            }
            double b = 0;
            for (int q = 0; q < 3; q++) b += (e.camPos[q] - P[q]) * double(Rc[r * 3 + q]);
            k.B[r][3] = float(b);
        }
        k.misc[3] = float(m);
        s.id[m] = e.ocId[i];
        l->SetComputeRoot32BitConstants(0, 24, &k, 0);
        l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    }
    if (own) {   // the player's vehicle: same pass, its own (chase-raised) frame, the slot after the other cars
        const float* Rc = e.carRot;
        const double* P = e.carPos;
        for (int r = 0; r < 3; r++) {
            for (int cc = 0; cc < 3; cc++) {
                double b = 0;
                for (int q = 0; q < 3; q++) b += double(Mc[q * 3 + r]) * double(Rc[cc * 3 + q]);
                k.B[r][cc] = float(b);
            }
            double b = 0;
            for (int q = 0; q < 3; q++) b += (e.camPos[q] - P[q]) * double(Rc[r * 3 + q]);
            k.B[r][3] = float(b);
        }
        k.misc[3] = float(n);
        s.id[n] = kOwnBoxId;
        // Heights above the measured road, not above the car origin: on a slope the road behind / ahead rose past the
        // 0.5 m line and was counted as body - a normal car read 8 m long, its box (and the warp's shadow apron) grew
        // over the road and world shadows there doubled, worst at half rate (2026-11-24). y' = y - road(x, z).
        float keepB[3][4];
        memcpy(keepB, k.B, sizeof(keepB));
        s.ownRoad = false;
        {
            AcquireSRWLockShared(&g_ocBoxLock);
            GroundE g = g_ground;
            ReleaseSRWLockShared(&g_ocBoxLock);
            if (g.have && GetTickCount64() - g.ms < 600 && g.useNow) {
                // loc_y' = loc_y - gx loc_x - gz loc_z - g0, with loc_k = sum_c pe_c B[c][k] + B[k][3]
                for (int c = 0; c < 3; c++) k.B[c][1] = keepB[c][1] - g.gx * keepB[c][0] - g.gz * keepB[c][2];
                k.B[1][3] = keepB[1][3] - g.gx * keepB[0][3] - g.gz * keepB[2][3] - g.g0;
                s.ownRoad = true;
            }
        }
        l->SetComputeRoot32BitConstants(0, 24, &k, 0);
        l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
        memcpy(k.B, keepB, sizeof(keepB));   // the road pass below wants the vehicle's own frame
        n++;
        if (c.psoG) {   // the road round it, same frame (every 4th pixel each way)
            l->SetPipelineState(c.psoG);
            k.misc[3] = float(kCsCarsBytes);
            l->SetComputeRoot32BitConstants(0, 24, &k, 0);
            l->Dispatch((t.w / 4 + 8) / 8, (t.h / 4 + 8) / 8, 1);
        }
    }
    s.ground = own && c.psoG;
    s.eye = e.eye;
    s.n = n;
    TaaBarrier(l, c.uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(s.rb, 0, c.uav, 0, kCsBytes);
    TaaBarrier(l, c.uav, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    return si;
}
void CarSizeSubmitted(int si)
{
    if (si < 0) return;
    g_cs.s[si].fence = g_taa.fenceVal;
    g_cs.s[si].busy = true;
}

// Bigger than a car (a van at most stays in the car box): 6.4 m long or 2.2 m high
inline bool OcBoxBig(const OcBoxE& b) { return b.zmax - b.zmin > 6.4f || b.top > 2.2f; }

// The car's box into its matrices: loc' = S loc + t puts the measured box onto the car box the shaders test
// (|x| < 1.2, -0.3 < y < 1.8, |z| < 2.8); E takes loc' back (E' = E S^-1, e' = e - E S^-1 t). Same motion, bigger box.
void OcBoxApply(unsigned long long id, float B[3][4], float E[3][4])
{
    if (!g_ocSizeOn) return;
    AcquireSRWLockShared(&g_ocBoxLock);
    auto it = g_ocBox.find(id);
    bool have = it != g_ocBox.end();
    OcBoxE b = have ? it->second : OcBoxE{};
    ReleaseSRWLockShared(&g_ocBoxLock);
    if (!have || !OcBoxBig(b)) return;   // a car: the car box as it was
    float hx = 1.65f;   // a bus is ~2.55 m wide and its mirrors stick out ~0.3 m more (1.35: the mirrors juddered, 11-23)
    float s[3] = {1.2f / hx, 2.1f / (b.top + 0.3f), 5.6f / (b.zmax - b.zmin)};
    float tt[3] = {0.f, -0.3f + 0.3f * s[1], -2.8f - b.zmin * s[2]};
    // The shaders read these rows by input component: loc_k = sum_c pe_c B[c][k] + B[k][3] and
    // pp_k = sum_c loc_c E[c][k] + E[k][3] (fix 2026-11-23: the first version scaled them the other way round - a grown
    // car's pixels were sent elsewhere, TAA showed the sky through its body)
    for (int k = 0; k < 3; k++) {
        for (int c = 0; c < 3; c++) B[c][k] *= s[k];
        B[k][3] = B[k][3] * s[k] + tt[k];
    }
    float et[3];
    for (int k = 0; k < 3; k++) {
        double d = 0;
        for (int c = 0; c < 3; c++) d += double(tt[c]) * E[c][k] / s[c];
        et[k] = float(d);
    }
    for (int k = 0; k < 3; k++) E[k][3] -= et[k];
    for (int c = 0; c < 3; c++)
        for (int k = 0; k < 3; k++) E[c][k] /= s[c];
}

// ---- the player's own vehicle's box in the chase view (2026-11-24) ---------------------------------------------
// The player-car box (|x| < 1.25, -0.15 < y < 1.9, |z| < 2.9 in its frame) fits a car; a big truck (Mercedes) seen from
// the chase camera ghosted all over. While in the chase view the vehicle is measured like the other cars (CarSizeRecord,
// id kOwnBoxId) and, when bigger than a car, its box goes into the player-car matrices (CarMotion, the warp): the same
// motion, the shaders' box test in stretched coordinates. Never in the cockpit (the eye inside: the box as it was).
// The camera is behind the vehicle, so its z in the stretched frame stays below -2.9 (the eye-centred box rule in the
// TAA shader keeps the box on the origin).
void OwnBoxApply(float B[3][4], float E[3][4])
{
    if (!g_chaseOwn) return;
    AcquireSRWLockShared(&g_ocBoxLock);
    auto it = g_ocBox.find(kOwnBoxId);
    bool big = g_ocSizeOn && it != g_ocBox.end() && OcBoxBig(it->second);
    OcBoxE bx = big ? it->second : OcBoxE{};
    GroundE g = g_ground;
    ReleaseSRWLockShared(&g_ocBoxLock);
    ULONGLONG nowA = GetTickCount64();
    bool fresh = g.have && nowA - g.ms < 600 && g.useNow;
    bool road = fresh || g.restHave;   // airborne / no reading: the usual road height under this car
    if (!fresh && g.restHave) g.g0 = g.rest, g.gx = 0.f, g.gz = 0.f;
    big = big && road;   // its height is above the road (measured that way only while the road is known)
    if (!big && !road) return;
    // loc' = M loc + t (vehicle-local -> the shaders' box coordinates): the road plane plus the margin onto the box
    // floor (-0.15), stretched for a big vehicle. Any affine works as long as B and E get the same one: the motion is
    // unchanged, only the box test moves (2026-11-24: road plane, chase view).
    float P0 = road ? g.g0 + g_chaseMargin : -0.15f, gx = road ? g.gx : 0.f, gz = road ? g.gz : 0.f;
    float sx = 1.f, sy = 1.f, sz = 1.f, tz = 0.f;
    if (big) {
        sx = 1.25f / 1.65f;   // as for a bus: ~2.55 m wide plus the mirrors
        sz = 5.8f / (bx.zmax - bx.zmin);
        tz = -2.9f - bx.zmin * sz;
        sy = 2.05f / (std::max)(0.5f, bx.top + 0.1f - g_chaseMargin);   // bx.top: above the road
    }
    const float M[3][3] = {{sx, 0.f, 0.f}, {-sy * gx, sy, -sy * gz}, {0.f, 0.f, sz}};
    const float t[3] = {0.f, -sy * P0 - 0.15f, tz};
    // B: loc_k = sum_c pe_c B[c][k] + B[k][3]  ->  L[k][c] = B[c][k]
    float L[3][3], bb[3];
    for (int k = 0; k < 3; k++) {
        bb[k] = B[k][3];
        for (int c = 0; c < 3; c++) L[k][c] = B[c][k];
    }
    for (int k = 0; k < 3; k++) {
        float tb = t[k];
        for (int j = 0; j < 3; j++) tb += M[k][j] * bb[j];
        B[k][3] = tb;
        for (int c = 0; c < 3; c++) {
            float v = 0.f;
            for (int j = 0; j < 3; j++) v += M[k][j] * L[j][c];
            B[c][k] = v;
        }
    }
    // E: pp_k = sum_c loc_c E[c][k] + E[k][3]  ->  G[k][c] = E[c][k]; G' = G M^-1, e' = e - G' t
    float det = M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) - M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) +
                M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0]);
    if (fabsf(det) < 1e-6f) return;
    float Mi[3][3];
    Mi[0][0] = (M[1][1] * M[2][2] - M[1][2] * M[2][1]) / det;
    Mi[0][1] = (M[0][2] * M[2][1] - M[0][1] * M[2][2]) / det;
    Mi[0][2] = (M[0][1] * M[1][2] - M[0][2] * M[1][1]) / det;
    Mi[1][0] = (M[1][2] * M[2][0] - M[1][0] * M[2][2]) / det;
    Mi[1][1] = (M[0][0] * M[2][2] - M[0][2] * M[2][0]) / det;
    Mi[1][2] = (M[0][2] * M[1][0] - M[0][0] * M[1][2]) / det;
    Mi[2][0] = (M[1][0] * M[2][1] - M[1][1] * M[2][0]) / det;
    Mi[2][1] = (M[0][1] * M[2][0] - M[0][0] * M[2][1]) / det;
    Mi[2][2] = (M[0][0] * M[1][1] - M[0][1] * M[1][0]) / det;
    float G[3][3], e[3];
    for (int k = 0; k < 3; k++) {
        e[k] = E[k][3];
        for (int c = 0; c < 3; c++) G[k][c] = E[c][k];
    }
    for (int k = 0; k < 3; k++) {
        float Gn[3];
        for (int c = 0; c < 3; c++) {
            float v = 0.f;
            for (int j = 0; j < 3; j++) v += G[k][j] * Mi[j][c];
            Gn[c] = v;
        }
        float te = 0.f;
        for (int c = 0; c < 3; c++) te += Gn[c] * t[c], E[c][k] = Gn[c];
        E[k][3] = e[k] - te;
    }
}

bool ChaseRoadTest()
{
    if (!g_chaseOwn) return false;
    AcquireSRWLockShared(&g_ocBoxLock);
    bool r = g_ground.restHave;
    ReleaseSRWLockShared(&g_ocBoxLock);
    return r;
}

void CarSizeReport(const wchar_t* ini)
{
    LONG on = GetPrivateProfileIntW(L"settings", L"other_cars_size", 1, ini) != 0;
    if (on != g_ocSizeOn) Log("other cars' size from depth: %s (other_cars_size)", on ? "on" : "off");
    g_ocSizeOn = on;
    LONG rd = InterlockedExchange(&g_csReads, 0), nv = InterlockedExchange(&g_csNoView, 0);
    if (!rd && !nv && !g_chaseOwn) return;
    int big = 0;
    float len = 0, top = 0;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockShared(&g_ocBoxLock);
    for (auto& kv : g_ocBox) {
        const OcBoxE& b = kv.second;
        if (now - b.ms > 2000 || !OcBoxBig(b)) continue;
        big++;
        len = (std::max)(len, b.zmax - b.zmin), top = (std::max)(top, b.top);
    }
    ReleaseSRWLockShared(&g_ocBoxLock);
    if (g_chaseOwn) {
        AcquireSRWLockShared(&g_ocBoxLock);
        auto it = g_ocBox.find(kOwnBoxId);
        bool have = it != g_ocBox.end();
        OcBoxE ob = have ? it->second : OcBoxE{};
        ReleaseSRWLockShared(&g_ocBoxLock);
        Log("car size: own vehicle (chase view) %s - %.1f..%.1f m long, %.1f m high%s", have ? "measured" : "not measured yet",
            ob.zmin, ob.zmax, ob.top, have && OcBoxBig(ob) ? ": BIGGER than the car box, its own box in use" : ": the car box");
        AcquireSRWLockShared(&g_ocBoxLock);
        GroundE g = g_ground;
        ReleaseSRWLockShared(&g_ocBoxLock);
        LONG gr = InterlockedExchange(&g_grReads, 0), gm = InterlockedExchange(&g_grMiss, 0);
        LONG ga = InterlockedExchange(&g_grAir, 0);
        double e0 = g_grEyeN[0] ? g_grEyeSum[0] / g_grEyeN[0] : 0.0, e1 = g_grEyeN[1] ? g_grEyeSum[1] / g_grEyeN[1] : 0.0;
        g_grEyeSum[0] = g_grEyeSum[1] = 0.0, g_grEyeN[0] = g_grEyeN[1] = 0;
        if (g.have)
            Log("road plane (5s): %ld readings, %ld without road; road %+.3f m at the car origin, slope %+.3f across / %+.3f "
                "along (%d quarters) - box floor %+.3f m (margin %+.2f); usual %+.3f, airborne %ld times; per eye %+.3f / %+.3f",
                gr, gm, g.g0, g.gx, g.gz, g.nq,
                (g.useNow && GetTickCount64() - g.ms < 600 ? g.g0 : g.rest) + g_chaseMargin, g_chaseMargin, g.rest, ga, e0, e1);
        if (g.restHave)
            Log("road plane: now %s", !g.nearNow ? "AIRBORNE (apron band to the ground below)"
                                      : g.useNow ? "on the road (box floor on the road plane)"
                                                 : "off road / no clear road (box floor at the usual height, apron on)");
        else
            Log("road plane (5s): not found yet (%ld readings without road) - box floor as before", gm);
    }
    if (big) Log("car size (5s): %ld readings (%ld cars too hidden), %d car(s) bigger than the car box now - longest %.1f m, highest %.1f m", rd, nv, big, len, top);
    else Log("car size (5s): %ld readings (%ld cars too hidden), every car within the car box", rd, nv);
}

// Right after the resolve list: snapshot the scene depth (MSAA depth is DEPTH_WRITE there).
// afr_warp without an upscaler (2026-11-14, as FH6 2026-11-13): the warp needs the scene depth, which only TAA and the
// upscalers snapshot. With neither on, the depth is snapshotted on its own (as with the upscaler: the same capture, jobs
// dropped after the snapshot), no TAA runs and nothing is jittered (jitter follows TAA / the upscaler). Set by xrhook.
volatile bool g_warpDepth;
volatile LONG g_depthSeq;        // scene depth snapshots taken (xrhook: is g_taa.depth this frame's?)
// The outside exposure meter (ghexpo_dx.inc MeterRun) reads the same snapshot: with no TAA, upscaler or warp it never ran
// and the mod wrote no exposure at all (FH3 2026-11-14: car bias read, nothing written until TAA went on). So the depth
// is also snapshotted whenever the exposure hooks are in.
extern volatile LONG g_xpOn;
inline bool DepthWanted() { return g_warpDepth || g_xpOn; }
inline bool DepthOnly() { return DepthWanted() && !g_taaOn && !g_dlssOn; }
inline bool TaaCapture() { return g_taaOn || g_dlssOn || DepthWanted(); }
void TaaDepthCopy(ID3D12CommandQueue* q, const TaaJob& j)
{
    Taa& t = g_taa;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC sd = j.scene->GetDesc();
    if (!TaaInit(dev, UINT(sd.Width), sd.Height, sd.Format)) {
        dev->Release();
        return;
    }
    UINT ai;
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    ID3D12GraphicsCommandList* l = TaaBegin(&ai, &h, &g, j.msaa ? t.psoDepth : t.psoDepthSS);
    D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
    nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nv.Texture2D.MipLevels = 1;
    nv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateShaderResourceView(nullptr, &nv, h);   // t0 unused
    h.ptr += t.inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC dv{};
    dv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    dv.ViewDimension = j.msaa ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    dv.Texture2D.MipLevels = j.msaa ? 0 : 1;
    ID3D12Resource* src = j.raw ? g_taaRawDepth : j.depth;
    D3D12_RESOURCE_DESC dd = src->GetDesc();
    dv.Format = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
              : dd.Format == DXGI_FORMAT_R32_TYPELESS     ? DXGI_FORMAT_R32_FLOAT
                                                          : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    dev->CreateShaderResourceView(src, &dv, h);
    h.ptr += t.inc;
    dev->CreateShaderResourceView(nullptr, &nv, h);   // t2 unused
    h.ptr += t.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateUnorderedAccessView(t.depth, nullptr, &uv, h);
    h.ptr += t.inc;
    dev->CreateUnorderedAccessView(nullptr, nullptr, &uv, h);   // u1 unused
    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // depth is still DEPTH_WRITE after the resolve list (MSAA off: after the scene copy)
    D3D12_RESOURCE_STATES srcState = j.raw ? D3D12_RESOURCE_STATE_COPY_DEST
                                     : j.srDepth ? D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                                                         D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
                                                 : D3D12_RESOURCE_STATE_DEPTH_WRITE;   // (srDepth: job from the final-scene draw)
    TaaBarrier(l, src, srcState, kSrv);
    TaaBarrier(l, t.depth, t.depthState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {t.heap};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(t.rs);
    l->SetComputeRootDescriptorTable(1, g);
    l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    TaaBarrier(l, src, kSrv, srcState);
    TaaBarrier(l, t.depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrv);
    t.depthState = kSrv;
    int csSlot = CarSizeRecord(l, dev, j.e);   // other cars' size from this depth (2026-11-23)
    TaaSubmit(q, ai, "the mod's depth snapshot + car size list");
    CarSizeSubmitted(csSlot);
    InterlockedIncrement(&g_depthSeq);
    dev->Release();
}

// Right before tone mapping: blend with this eye's history, write back into the scene image.
// Diagnostics: every 2 s, the centre row of our depth snapshot is read back and summarised
// in the log (read 2 s later, when the GPU is long done with it).
struct DepthProbe { ID3D12Resource* rb; float* map; UINT pitch, w; bool pending, msaa; ULONGLONG last; float camNear; } g_probe;

void DepthProbeRecord(ID3D12GraphicsCommandList* l, ID3D12Device* dev, bool msaa)
{
    DepthProbe& p = g_probe;
    Taa& t = g_taa;
    ULONGLONG now = GetTickCount64();
    if (now - p.last < 2000 || !t.depth) return;
    p.last = now;
    if (p.pending && p.map) {
        float mn = 1e30f, mx = -1e30f;
        UINT zeros = 0, bad = 0;
        for (UINT x = 0; x < p.w; x++) {
            float v = p.map[x];
            if (!(v == v) || v > 1e10f || v < -1e10f) { bad++; continue; }
            if (v == 0.f) zeros++;
            mn = v < mn ? v : mn;
            mx = v > mx ? v : mx;
        }
        Log("taa: depth probe (%s): centre row %u px: min %.6f max %.6f, %u zero, %u NaN/huge; samples %.5f %.5f %.5f %.5f %.5f",
            p.msaa ? "MSAA" : "no MSAA", p.w, mn, mx, zeros, bad, p.map[p.w / 8], p.map[p.w / 4], p.map[p.w / 2],
            p.map[p.w * 3 / 4], p.map[p.w * 7 / 8]);
        // tape measure: distance to what is straight ahead (reverse depth: z = near / d), nearest of +-8 px
        float dc = 0.f;
        for (UINT x = p.w / 2 - 8; x <= p.w / 2 + 8; x++)
            if (p.map[x] == p.map[x] && p.map[x] < 1e10f && p.map[x] > dc) dc = p.map[x];
        if (dc > 0.f && p.camNear > 0.f) Log("taa: straight ahead %.2f m (taa_near reaches %.2f m)", p.camNear / dc, g_taaNearDist);
    }
    if (p.rb && p.w != t.w) {   // (live render size, 2026-12-04: the row was the first size's - a copy past the edge)
        DxRetire(p.rb);
        p.rb = nullptr, p.map = nullptr, p.pending = false;
    }
    if (!p.rb) {
        p.w = t.w;
        p.pitch = (t.w * 4 + 255) & ~255u;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = p.pitch;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                IID_PPV_ARGS(&p.rb))) ||
            FAILED(p.rb->Map(0, nullptr, reinterpret_cast<void**>(&p.map)))) {
            p.last = ~0ull >> 1;   // give up
            return;
        }
    }
    p.camNear = g_probeNear;
    TaaBarrier(l, t.depth, t.depthState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = p.rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_FLOAT, p.w, 1, 1, p.pitch};
    src.pResource = t.depth;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_BOX box{0, t.h / 2, 0, p.w, t.h / 2 + 1, 1};
    l->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    TaaBarrier(l, t.depth, D3D12_RESOURCE_STATE_COPY_SOURCE, t.depthState);
    p.pending = true;
    p.msaa = msaa;
}

void TaaRun(ID3D12CommandQueue* q, const TaaJob& j)
{
    Taa& t = g_taa;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC sd = j.scene->GetDesc();
    bool ok = TaaInit(dev, UINT(sd.Width), sd.Height, sd.Format);
    if (!ok) {
        dev->Release();
        return;
    }
    // FH3 (2026-10-28): the image FH3 tone-maps (its final-scene image, frame capture) takes no UAV - the result goes
    // into a texture of ours of the same kind and is copied over the game's image afterwards
    bool direct = (sd.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
    if (!direct) {
        D3D12_RESOURCE_DESC od = t.outTex ? t.outTex->GetDesc() : D3D12_RESOURCE_DESC{};
        if (t.outTex && (od.Width != sd.Width || od.Height != sd.Height || od.Format != sd.Format)) t.outTex->Release(), t.outTex = nullptr;
        if (!t.outTex) {
            D3D12_RESOURCE_DESC nd = sd;
            nd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            nd.Alignment = 0;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &nd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                                    IID_PPV_ARGS(&t.outTex)))) {
                t.outTex = nullptr;
                dev->Release();
                return;
            }
            Log("taa: the game's image takes no UAV - result texture %ux%u (format %d), copied over it", UINT(sd.Width), sd.Height, sd.Format);
        }
    }
    ID3D12Resource* target = direct ? j.scene : t.outTex;   // what the passes write
    int eye = j.e.eye & 1;
    // history usable: same eye, the frame right before (AFR: two game frames), camera known,
    // no cut (teleport, car change, rewind, menu)
    const EyeRender& pv = t.prev[eye];
    bool valid = t.latest[eye] >= 0 && (j.e.camValid & 3) == 3 && (pv.camValid & 3) == 3 &&
                 j.e.frameNo - pv.frameNo <= 2;
    if (valid) {
        double dx = j.e.camPos[0] - pv.camPos[0], dy = j.e.camPos[1] - pv.camPos[1], dz = j.e.camPos[2] - pv.camPos[2];
        float fw = j.e.camRot[2] * pv.camRot[2] + j.e.camRot[5] * pv.camRot[5] + j.e.camRot[8] * pv.camRot[8];
        // 5 m between an eye's two frames is ~470 km/h at 50 fps: the history was thrown away again and again near top
        // speed (FH6 Jesko / F80, pulsing bright pixels, 2026-12-11). With the car known: the camera's move OFF the car's
        // own (5 m), and 60 m in all (a teleport).
        double histLim = 25.0;
        if ((j.e.camValid & 4) && (pv.camValid & 4)) {
            double ox = dx - (j.e.carPos[0] - pv.carPos[0]), oy = dy - (j.e.carPos[1] - pv.carPos[1]), oz = dz - (j.e.carPos[2] - pv.carPos[2]);
            if (ox * ox + oy * oy + oz * oz <= 25.0) histLim = 3600.0;
        }
        if (dx * dx + dy * dy + dz * dz > histLim || fw < 0.85f) valid = false;
    }
    if (valid && ViewMapChanged(j.e, pv)) valid = false, ViewMapReset(eye, "taa");
    if (!valid && t.latest[eye] >= 0) InterlockedIncrement(&g_taaResets);
    if (valid) MotionDiag(j.e, pv, "taa");
    int out = 0;
    while (out == t.latest[0] || out == t.latest[1]) out++;
    int in = valid ? t.latest[eye] : (out + 1) % 3;   // bound but not sampled when invalid

    UINT ai;
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    ID3D12GraphicsCommandList* l = TaaBegin(&ai, &h, &g, t.pso);
    int tmSlot = g_tmTaa.Begin(l, q);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = t.sceneFmt;
    dev->CreateShaderResourceView(t.cur, &sv, h);
    h.ptr += t.inc;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateShaderResourceView(t.depth, &sv, h);   // snapshot taken at the resolve
    h.ptr += t.inc;
    sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    dev->CreateShaderResourceView(t.hist[in], &sv, h);
    h.ptr += t.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = sd.Format;
    dev->CreateUnorderedAccessView(target, nullptr, &uv, h);
    h.ptr += t.inc;
    uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    dev->CreateUnorderedAccessView(t.hist[out], nullptr, &uv, h);

    const D3D12_RESOURCE_STATES kScene = j.sceneState ? j.sceneState : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    g_probeNear = j.e.camNear;
    DepthProbeRecord(l, dev, j.msaa);
    TaaBarrier(l, j.scene, kScene, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TaaBarrier(l, t.hist[in], t.histState[in], kSrv);
    t.histState[in] = kSrv;
    l->CopyResource(t.cur, j.scene);
    TaaBarrier(l, t.cur, D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
    if (direct) TaaBarrier(l, j.scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    TaaBarrier(l, t.hist[out], t.histState[out], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    struct { float A[3][4]; float T[4]; float tc[4]; float tp[4]; float sz[4]; float misc[4]; float B[3][4]; float E[3][4]; } k{};
    if (valid) TaaMotion(j.e, pv, k.A, k.T);
    bool car = valid && g_outsideCam < 2 && CarMotion(j.e, pv, k.B, k.E);   // (bumper, forzavista: no car box)
    k.tc[0] = j.e.tanL, k.tc[1] = j.e.tanR, k.tc[2] = j.e.tanU, k.tc[3] = j.e.tanD;
    k.tp[0] = pv.tanL, k.tp[1] = pv.tanR, k.tp[2] = pv.tanU, k.tp[3] = pv.tanD;
    k.sz[0] = float(t.w), k.sz[1] = float(t.h), k.sz[2] = 1.f / float(t.w), k.sz[3] = 1.f / float(t.h);
    k.misc[0] = j.e.jitNdc[0], k.misc[1] = j.e.jitNdc[1], k.misc[2] = car ? ((ChaseRoadTest() || g_outsideCam == 1) ? 2.25f : 2.f) : (valid ? 1.f : 0.f), k.misc[3] = g_taaFeedback;
    ID3D12DescriptorHeap* heaps[] = {t.heap};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(t.rs);
    l->SetComputeRoot32BitConstants(0, 56, &k, 0);
    l->SetComputeRootDescriptorTable(1, g);
    l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    if (valid && g_ocOn) {
        // other cars (2026-11-23): their pixels again, with each car's own movement (they were treated as scenery:
        // smear / flicker on passing cars with TAA). Same constants as the main pass, car matrices swapped.
        auto kc = k;
        kc.misc[2] = 3.f;
        OwnCarIntoA(car ? k.B : nullptr, kc.A);
        for (int i = 0; i < j.e.nCars && i < kOtherCars; i++) {
            if (!OtherCarMotion(j.e, i, pv, kc.B, kc.E)) continue;
            OcBoxApply(j.e.ocId[i], kc.B, kc.E);
            D3D12_RESOURCE_BARRIER sb[2] = {};
            sb[0].Type = sb[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            sb[0].UAV.pResource = j.scene;
            sb[1].UAV.pResource = t.hist[out];
            l->ResourceBarrier(2, sb);
            l->SetComputeRoot32BitConstants(0, 56, &kc, 0);
            l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
            InterlockedIncrement(&g_taaOcPasses);
        }
    }

    TaaBarrier(l, t.hist[out], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrv);
    t.histState[out] = kSrv;
    float sharp = g_taaSharp;
    if (sharp > 0.001f) {
        // second pass: sharpened copy of this frame's AA result -> the scene image
        D3D12_RESOURCE_BARRIER ub{};
        ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        ub.UAV.pResource = target;
        l->ResourceBarrier(1, &ub);
        D3D12_CPU_DESCRIPTOR_HANDLE h2 = t.heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE g2 = t.heap->GetGPUDescriptorHandleForHeapStart();
        UINT base2 = TaaRingBlock();
        h2.ptr += SIZE_T(base2) * t.inc;
        g2.ptr += UINT64(base2) * t.inc;
        sv.Format = t.sceneFmt;
        dev->CreateShaderResourceView(t.cur, &sv, h2);
        h2.ptr += t.inc;
        sv.Format = DXGI_FORMAT_R32_FLOAT;
        dev->CreateShaderResourceView(t.depth, &sv, h2);
        h2.ptr += t.inc;
        sv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        dev->CreateShaderResourceView(t.hist[out], &sv, h2);
        h2.ptr += t.inc;
        uv.Format = sd.Format;
        dev->CreateUnorderedAccessView(target, nullptr, &uv, h2);
        h2.ptr += t.inc;
        uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        dev->CreateUnorderedAccessView(nullptr, nullptr, &uv, h2);
        k.misc[3] = sharp;
        l->SetPipelineState(t.psoSharp);
        l->SetComputeRoot32BitConstants(0, 32, &k, 0);
        l->SetComputeRootDescriptorTable(1, g2);
        l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    }
    if (direct) {
        TaaBarrier(l, j.scene, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScene);
    } else {   // our result over the game's image (still COPY_SOURCE from the input copy)
        TaaBarrier(l, t.outTex, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        TaaBarrier(l, j.scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyResource(j.scene, t.outTex);
        TaaBarrier(l, j.scene, D3D12_RESOURCE_STATE_COPY_DEST, kScene);
        TaaBarrier(l, t.outTex, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    TaaBarrier(l, t.cur, kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    g_tmTaa.End(l, tmSlot);
    TaaSubmit(q, ai, "the mod's TAA list");
    t.latest[eye] = out;
    t.prev[eye] = j.e;
    InterlockedIncrement(&g_taaRuns);
    InterlockedIncrement(&g_taaRunsTotal);
    dev->Release();
}

// Recording thread: the scene resolve of a stereo frame -> remember its list.
void TaaRegister(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth, bool msaa,
                 bool raw = false);

// A scene image never seen before = the game rebuilt its targets (settings change, MSAA on/off):
// nothing queued for the old ones may run, and the history belongs to the old image. A few
// recent images are remembered so a game alternating between two (FH5 Reflections Extreme)
// doesn't reset every frame.
void TaaNoteSceneImage(ID3D12Resource* r)
{
    static ID3D12Resource* known[4];
    static int knownNext;
    for (ID3D12Resource* k : known)
        if (k == r) return;
    known[knownNext++ & 3] = r;
    int dropped = 0;
    AcquireSRWLockExclusive(&g_taaLock);
    for (auto& o : g_taaJobs)
        if (o.list) {
            o.list = nullptr;
            TaaJobRelease(o);
            InterlockedDecrement(&g_taaJobCount);
            dropped++;
        }
    ReleaseSRWLockExclusive(&g_taaLock);
    g_taa.latest[0] = g_taa.latest[1] = -1;
    Log("taa: scene image %p (new game targets) - %d queued job(s) dropped, history reset", (void*)r, dropped);
}

void TaaOnResolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src)
{
    if (!TaaCapture() || g_taa.failed || !src || !dst) return;
    if (src != g_taaMsaaRt || !g_taaMsaaDepth) {
        return;
    }
    if (g_taaSceneDst != dst) TaaNoteSceneImage(dst);
    TaaHold(&g_taaSceneDst, dst);
    TaaRegister(cl, dst, g_taaMsaaDepth, true);
}

// MSAA off: the list that copies the scene into the tone-mapped image plays the resolve
// list's part. The depth is still DEPTH_WRITE after it; by the time the game makes it a
// shader resource (end of that batch) its memory already holds other data (probe, run 4d).
void TaaAddTmList(ID3D12GraphicsCommandList* cl);
void TaaAddDepthList(ID3D12GraphicsCommandList* cl);
void TaaOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    ID3D12Resource* sceneDst = g_taaSceneDst;
    if (TaaCapture() && !g_taa.failed && b && sceneDst && g_taaMsaaDepth) {
        for (UINT i = 0; i < n; i++)
            if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == sceneDst &&
                b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                EyeRender e;
                if (XrPeekRenderFrame(&e) && e.eye >= 0 && LONG64(e.frameNo) != g_taaRegFrame) {
                    InterlockedIncrement(&g_taaUavRegs);
                    TaaRegister(cl, sceneDst, g_taaMsaaDepth, true);
                }
                return;
            }
    }
    ID3D12Resource* depth = g_taaSsDepth;
    if (!TaaCapture() || g_taa.failed || !depth || !b || !g_taaSsRt) return;
    for (UINT i = 0; i < n; i++) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        ID3D12Resource* r = b[i].Transition.pResource;
        if (b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_DEST && r && r != g_taaSsRt && r != g_taaSsScene) {
            D3D12_RESOURCE_DESC d = r->GetDesc();
            if (d.Width == g_rtW && d.Height == g_rtH && d.SampleDesc.Count == 1 &&
                d.Format == DXGI_FORMAT_R11G11B10_FLOAT && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
                Log("taa: MSAA off - scene copy %p (tone-mapped image)", (void*)r);
                TaaNoteSceneImage(r);
                TaaHold(&g_taaSsScene, r);
            }
        }
    }
    for (UINT i = 0; i < n; i++)
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == depth &&
            b[i].Transition.StateBefore == D3D12_RESOURCE_STATE_DEPTH_WRITE &&
            (b[i].Transition.StateAfter & (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))) {
            if (!g_dlssOn) TaaAddDepthList(cl);   // FH3 (see g_taaDepthList)
            EyeRender e;
            // only frames nothing has registered yet (the copy path registers earlier in the frame)
            if (!XrPeekRenderFrame(&e) || e.eye < 0 || LONG64(e.frameNo) == g_taaRegFrame) break;
            if (g_taaRawDepth) {   // resolution changed
                D3D12_RESOURCE_DESC a = g_taaRawDepth->GetDesc(), c = depth->GetDesc();
                if (a.Width != c.Width || a.Height != c.Height || a.Format != c.Format) {
                    // the GPU may still be running last frame's TAA on it (and queued jobs hold
                    // their own reference): retired, released 30 presents later (DxRetire)
                    DxRetire(g_taaRawDepth);
                    g_taaRawDepth = nullptr;
                }
            }
            if (!g_taaRawDepth) {
                ID3D12Device* dev = nullptr;
                if (SUCCEEDED(cl->GetDevice(IID_PPV_ARGS(&dev)))) {
                    D3D12_RESOURCE_DESC dd = depth->GetDesc();
                    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                           nullptr, IID_PPV_ARGS(&g_taaRawDepth))))
                        g_taaRawDepth = nullptr;
                    Log("taa: MSAA off - mid-list depth copy %s (%llux%u format %u)", g_taaRawDepth ? "ready" : "FAILED",
                        dd.Width, dd.Height, UINT(dd.Format));
                    dev->Release();
                }
                if (!g_taaRawDepth) break;
            }
            D3D12_RESOURCE_BARRIER t{};
            t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            t.Transition.pResource = depth;
            t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            t.Transition.StateBefore = b[i].Transition.StateAfter;
            t.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
            o_Barrier(cl, 1, &t);
            cl->CopyResource(g_taaRawDepth, depth);
            t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
            t.Transition.StateAfter = b[i].Transition.StateAfter;
            o_Barrier(cl, 1, &t);
            g_taaRawFrame = LONG64(e.frameNo);
            // MSAA off: FH4 only copies the scene into the "tone-mapped image" when something in
            // view needs that copy, and the job used to hang on that copy - temporal AA went on and
            // off with the direction the car faced (captures 2026-10-03, FH4VR\cap\stock). The list
            // that makes the depth a pixel + non-pixel shader resource is the one that then draws
            // the final scene, every frame: the job goes on it, with the depth copied just above.
            if (b[i].Transition.StateAfter == (D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)) {
                ID3D12Resource* ps = g_taaPostScene;
                if (ps && GetTickCount64() - g_taaPostMs < 500) {
                    TaaRegister(cl, ps, depth, false, true);
                }
            }
            break;
        }
    ID3D12Resource* scene = g_taaSsScene;
    if (!scene) return;
    // FH3: that copy is a side input (frame capture 2026-10-28); the final-scene image above is the one tone-mapped
    if (g_taaPostScene && GetTickCount64() - g_taaPostMs < 500) return;
    for (UINT i = 0; i < n; i++)
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == scene &&
            b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_DEST) {
            TaaRegister(cl, scene, depth, false);
            return;
        }
    // Some frames fill the tone-mapped image with a compute pass instead of the copy (frame
    // captures 2026-10-01: same list, same place, as a UAV), so that registers when no copy did.
    for (UINT i = 0; i < n; i++)
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == scene &&
            b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            EyeRender e;
            if (XrPeekRenderFrame(&e) && e.eye >= 0 && LONG64(e.frameNo) != g_taaRegFrame &&
                LONG64(e.frameNo) == g_taaRawFrame) {   // no valid depth: no TAA rather than flicker
                InterlockedIncrement(&g_taaUavRegs);
                TaaRegister(cl, scene, depth, false, true);
            }
            return;
        }
}

void TaaRegister(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth, bool msaa, bool raw);
// a job hung on the list that draws the final scene (MSAA depth = shader resource after it)
void TaaRegisterPost(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth)
{
    TaaRegister(cl, dst, depth, true, false);
    AcquireSRWLockExclusive(&g_taaLock);
    for (auto& j : g_taaJobs)
        if (j.list == cl && !j.armed && j.scene == dst) j.srDepth = true;
    ReleaseSRWLockExclusive(&g_taaLock);
}

void TaaRegister(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth, bool msaa, bool raw)
{
    D3D12_RESOURCE_DESC d = dst->GetDesc();
    if (d.Width != g_rtW || d.Height != g_rtH) {   // (FH3: an image without UAV is written through a copy - TaaRun)
        return;
    }
    EyeRender e;
    if (!XrPeekRenderFrame(&e)) {
        return;
    }
    if (e.eye < 0) {
        return;
    }
    g_taaRegFrame = LONG64(e.frameNo);
    AcquireSRWLockExclusive(&g_taaLock);
    // FH3: a depth that is no longer the held one (replaced since the caller read it), or of another size: no job
    if (depth && depth != g_taaMsaaDepth && depth != g_taaSsDepth) {
        ReleaseSRWLockExclusive(&g_taaLock);
        InterlockedIncrement(&g_taaSkips);
        return;
    }
    if (depth) {
        D3D12_RESOURCE_DESC dd = depth->GetDesc();
        if (dd.Width != g_rtW || dd.Height != g_rtH) {
            ReleaseSRWLockExclusive(&g_taaLock);
            InterlockedIncrement(&g_taaSkips);
            return;
        }
    }
    ULONGLONG now = GetTickCount64();
    int slot = -1;
    for (int i = 0; i < 4; i++)
        if (!g_taaJobs[i].list || now - g_taaJobs[i].ms > 500 || g_taaJobs[i].list == cl) slot = i;
    if (slot >= 0) {
        if (g_taaJobs[slot].list) InterlockedDecrement(&g_taaJobCount);   // replaced (stale or same list)
        TaaJobRelease(g_taaJobs[slot]);
        dst->AddRef();
        if (depth) depth->AddRef();
        g_taaJobs[slot] = {cl, dst, depth, e, now, false, msaa, raw, false};
        InterlockedIncrement(&g_taaJobCount);
    } else {
        InterlockedIncrement(&g_taaSkips);
    }
    ReleaseSRWLockExclusive(&g_taaLock);
}

// Exec: a batch with the resolve list arms its job; the next batch that draws into a back
// buffer (tone mapping) runs it first.
void TaaArm(ID3D12CommandList* cl)
{
    AcquireSRWLockExclusive(&g_taaLock);
    for (auto& j : g_taaJobs)
        if (j.list && static_cast<ID3D12CommandList*>(j.list) == cl) j.armed = true;
    ReleaseSRWLockExclusive(&g_taaLock);
}

void MeterRun(ID3D12CommandQueue* q, const TaaJob& j);   // ghexpo_dx.inc
bool TaaFindUnarmed(ID3D12CommandList* cl, TaaJob* out)
{
    bool found = false;
    AcquireSRWLockShared(&g_taaLock);
    for (auto& j : g_taaJobs)
        if (j.list && !j.armed && static_cast<ID3D12CommandList*>(j.list) == cl) {
            *out = j;
            found = true;
        }
    ReleaseSRWLockShared(&g_taaLock);
    return found;
}

bool TaaTakeArmed(TaaJob* out)
{
    bool found = false;
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_taaLock);
    for (auto& j : g_taaJobs)
        if (j.list && j.armed) {
            if (now - j.ms < 200 && (!found || j.e.frameNo > out->e.frameNo)) {
                if (found) TaaJobRelease(*out);   // an older one taken earlier in this loop
                *out = j;                         // its references go to the caller
                j.scene = j.depth = nullptr;
                found = true;
            } else {
                TaaJobRelease(j);
            }
            j.list = nullptr;               // taken, or too old
            InterlockedDecrement(&g_taaJobCount);
        }
    ReleaseSRWLockExclusive(&g_taaLock);
    return found;
}

// FH3 (frame captures 2026-10-28): the final-scene image is tone-mapped a batch before the back-buffer lists -
// temporal AA there came after the picture was made (no effect, no taa_debug tint). TAA runs right after the list
// that holds the job (the scene depth made readable) when that list also draws the final-scene image (this set,
// marked at the bind) - HookBody_Exec, on the image while it is still a render target.
ID3D12GraphicsCommandList* volatile g_taaTmList[64];
volatile LONG g_taaTmRuns, g_taaTmMiss, g_taaBBRuns;
int g_taaDepthListsThisFrame;   // FH3: lists that made the scene depth readable since the last Present (render thread)
   // where the jobs ran / tone-mapping lists with no job ready
bool TaaIsTmList(ID3D12CommandList* cl)
{
    for (auto* l : g_taaTmList)
        if (l && static_cast<ID3D12CommandList*>(l) == cl) return true;
    return false;
}
// ... and lists that make the scene depth readable (the job's list is the first; the one that draws the final-scene
// image makes it readable again - recognised by that when its bind was not, about 2 frames in 3)
ID3D12GraphicsCommandList* volatile g_taaDepthList[64];
volatile LONG g_taaDepthNext, g_taaTmNext;   // ring positions: a list FH3 never resets again kept its slot, the
                                            // 16 slots filled up and new marks only got in now and then
                                            // (2026-10-28: TAA too late in ~60% of frames) - the oldest goes
bool TaaIsDepthList(ID3D12CommandList* cl)
{
    for (auto* l : g_taaDepthList)
        if (l && static_cast<ID3D12CommandList*>(l) == cl) return true;
    return false;
}
void TaaAddDepthList(ID3D12GraphicsCommandList* cl)
{
    if (TaaIsDepthList(cl)) return;
    g_taaDepthList[(InterlockedIncrement(&g_taaDepthNext) & 0x7FFFFFFF) % 64] = cl;
}
void TaaAddTmList(ID3D12GraphicsCommandList* cl)
{
    if (TaaIsTmList(cl)) return;
    g_taaTmList[(InterlockedIncrement(&g_taaTmNext) & 0x7FFFFFFF) % 64] = cl;
}

bool TaaIsBBList(ID3D12CommandList* cl)
{
    for (auto* l : g_taaBBList)
        if (l && static_cast<ID3D12CommandList*>(l) == cl) return true;
    return false;
}

void TaaAddBBList(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb)
{
    if (TaaIsBBList(cl)) return;
    for (int i = 0; i < kBB; i++)
        if (!g_taaBBList[i] &&
            !InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&g_taaBBList[i]), cl, nullptr)) {
            g_taaBBRes[i] = bb;
            return;
        }
}

// With the upscaler nothing takes armed jobs: a job is done once its depth snapshot is taken.
void TaaCancelList(ID3D12GraphicsCommandList* cl)
{
    AcquireSRWLockExclusive(&g_taaLock);
    for (auto& o : g_taaJobs)
        if (o.list == cl && !o.armed) {
            o.list = nullptr;
            TaaJobRelease(o);
            InterlockedDecrement(&g_taaJobCount);
        }
    ReleaseSRWLockExclusive(&g_taaLock);
}

ID3D12Resource* TaaBBRes(ID3D12CommandList* cl)
{
    for (int i = 0; i < kBB; i++)
        if (g_taaBBList[i] && static_cast<ID3D12CommandList*>(g_taaBBList[i]) == cl) return g_taaBBRes[i];
    return nullptr;
}

__declspec(noinline) HRESULT STDMETHODCALLTYPE HookBody_ListReset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* a,
                                         ID3D12PipelineState* ps)
{
    for (auto& l : g_taaBBList)
        if (l == cl) InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&l), nullptr, cl);
    for (auto& l : g_taaTmList)
        if (l == cl) InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&l), nullptr, cl);
    for (auto& l : g_taaDepthList)
        if (l == cl) InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&l), nullptr, cl);
    for (auto& u : g_uiLists)
        if (u.list == cl) {
            u.redirected = u.cleared = false;
            u.wRedirected = u.wCleared = false;
            u.nvp = u.nsc = 0;
            u.list = nullptr;
        }
    t_uiFov = 0.f, t_uiWorld = false;   // a new list on this thread: no UI phase yet
    t_uiAny = false;
    if (g_uiReady && UiScaled()) {
        UiLastView& lv = UiLastSlot(cl);
        if (lv.list == cl) lv.list = nullptr;
    }
    HRESULT hr = o_ListReset(cl, a, ps);
    if (g_uiReady && UiScaled()) UiPatchList(cl, false);   // a known UI list: Reset may have put the driver's functions back
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_ListReset(ID3D12GraphicsCommandList* cl, ID3D12CommandAllocator* a,
                                         ID3D12PipelineState* ps)
{
    static GhStackSlot slot = {"command list Reset", kGhStackNeedSmall};
    void* ra = _ReturnAddress();
    HoldAtReset(ra);
    HRESULT hr = GhStackLow(slot) ? o_ListReset(cl, a, ps) : HookBody_ListReset(cl, a, ps);
    if (SUCCEEDED(hr) && g_xrHoldTrack && HoldFromGame(ra)) ListOpened(cl);
    return hr;
}

// --- upscaling: NVIDIA DLSS ------------------------------------------------------------------
// With upscale=dlss FH4 renders at a fraction of the headset size. The tone-mapping batch is
// split after its first list that draws into the back buffer (the tone map) and that image is
// saved ("pre-HUD"); the rest of the batch draws the HUD. At present, per eye: motion vectors
// from our depth snapshot and both frames' cameras, DLSS rebuilds the pre-HUD image at the
// headset size, and the HUD (final - pre-HUD, bilinear) is laid over it. Without DLSS (other
// GPUs, missing nvngx_dlss.dll) the final image is scaled bilinearly. Contains NVIDIA DLSS.
const char kDlssHlsl[] = R"(
cbuffer C : register(b0) {
    float4 A0; float4 A1; float4 A2;   // cur eye -> prev eye rotation rows
    float4 T;                          // translation, w = near
    float4 tanCur; float4 tanPrev;
    float4 sz;                         // pass size: w, h, 1/w, 1/h
    float4 misc;                       // MV: jitter ndc xy, mv sign, w = car known   HUD: x = no DLSS, y = sharpening
    float4 B0; float4 B1; float4 B2;   // cur eye -> car-local (xyz rows, w = translation)
    float4 E0; float4 E1; float4 E2;   // car-local -> prev eye (xyz rows, w = translation)
};
Texture2D<float4> T0 : register(t0);
#ifdef HUDPASS
Texture2D<float4> Dlss : register(t1);
#define TDlss(p) Dlss.Load(int3(p, 0))
#else
Texture2D<float> Depth : register(t1);
#endif
Texture2D<float4> T2 : register(t2);
#ifdef HUDPASS
RWTexture2D<float4> Out : register(u0);
RWTexture2D<uint> Bad : register(u1);   // dlss_guard: [eye] sampled broken pixels (cumulative)
#else
RWTexture2D<float2> OutMV : register(u0);
#endif
SamplerState Lin : register(s0);

#ifndef HUDPASS
// The player-car box's road test (chase view, 2026-11-24): the box reaches past the body (0.3 m each side, ~1 m behind a
// short car) and its floor sits a few cm above the measured road, so bumps of road behind the bumper were "car" one
// frame and road the next - TAA dropped their history and the patch looked lighter (FH4). A surface in the box's lowest
// 30 cm that faces straight up (in the box frame, where the road plane is level) is road. Bumpers, skirts and tyre walls
// face back or sideways.
float3 PeAt(int2 q, float d)
{
    float2 uv = (float2(q) + 0.5) * sz.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float3 ray = float3((ndc.x * (tanCur.x + tanCur.y) + tanCur.y - tanCur.x) * 0.5,
                        (ndc.y * (tanCur.z + tanCur.w) + tanCur.z - tanCur.w) * 0.5, 1);
    return ray * (T.w / d);
}
bool RoadLike(int2 q, float3 loc)
{
    if (loc.y > -0.05) return false;   // only the lowest ~13 cm above the road (floor -0.15 = road + margin): a low car's
                                        // sills, splitter and diffuser stay car (30 cm reached them, 2026-11-25)
    int2 last = int2(sz.xy) - 1;
    int2 qx = min(q + int2(1, 0), last), qy = min(q + int2(0, 1), last);
    float d0 = Depth.Load(int3(q, 0)), dx = Depth.Load(int3(qx, 0)), dy = Depth.Load(int3(qy, 0));
    if (!(d0 > 0 && dx > 0 && dy > 0)) return false;
    float3 p0 = PeAt(q, d0);
    float3 tx = PeAt(qx, dx) - p0, ty = PeAt(qy, dy) - p0;
    if (dot(tx, tx) > 0.04 || dot(ty, ty) > 0.04) return false;   // across an edge
    float3 ax = tx.x * B0.xyz + tx.y * B1.xyz + tx.z * B2.xyz;     // into the box frame
    float3 ay = ty.x * B0.xyz + ty.y * B1.xyz + ty.z * B2.xyz;
    float3 n = cross(ax, ay);
    float l = length(n);
    return l > 1e-9 && abs(n.y) > 0.85 * l;
}

// motion vector per render pixel: previous position - current position, in render pixels
[numthreads(8, 8, 1)]
void MV(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (p.x >= int(sz.x) || p.y >= int(sz.y)) return;
    float d = Depth.Load(int3(p, 0));
    float2 uv = (float2(p) + 0.5) * sz.zw;
    float2 ndc = float2(uv.x * 2 - 1, 1 - uv.y * 2) - misc.xy;
    float2 uvU = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
    float3 ray = float3((ndc.x * (tanCur.x + tanCur.y) + tanCur.y - tanCur.x) * 0.5,
                        (ndc.y * (tanCur.z + tanCur.w) + tanCur.z - tanCur.w) * 0.5, 1);
    float3 pp;
    if (misc.w > 1.5 && !(d > 0)) return;
    if (d > 0) {
        float3 pe = ray * (T.w / d);
        pp = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + T.xyz;       // static world
        if (misc.w > 1.5) {
            // another car (one pass per car, after the main one): only the pixels inside its body are rewritten
            float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
            if (!(abs(loc.x) < 1.2 && loc.y > -0.3 && loc.y < 1.8 && abs(loc.z) < 2.8)) return;
            // never inside the player's own car (A carries its eye -> car-local matrix in this pass; 2026-11-23)
            float3 own = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + float3(A0.w, A1.w, A2.w);
            if (abs(own.x) < 1.25 && own.y > -0.15 && own.y < 1.9 && abs(own.z) < 2.9) return;
            pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
        } else if (misc.w > 0.5) {
            // inside the player car's body: it moves with the car (cockpit, bonnet, mirrors)
            float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
            if (abs(loc.x) < 1.25 && loc.y > -0.15 && loc.y < 1.9 && abs(loc.z) < 2.9 &&
                !(abs(misc.w - 1.25) < 0.1 && RoadLike(p, loc)))
                pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
        }
    }
    else pp = ray.x * A0.xyz + ray.y * A1.xyz + ray.z * A2.xyz;
    float2 mv = 0;
    if (pp.z > 1e-4) {
        float2 xy = pp.xy / pp.z;
        float2 ndcP = float2((2 * xy.x - (tanPrev.y - tanPrev.x)) / (tanPrev.x + tanPrev.y),
                             (2 * xy.y - (tanPrev.z - tanPrev.w)) / (tanPrev.z + tanPrev.w));
        float2 uvP = float2(ndcP.x * 0.5 + 0.5, 0.5 - ndcP.y * 0.5);
        mv = (uvP - uvU) * sz.xy * misc.z;
    }
    // DLSS / FSR take these at their word: an infinite or huge vector would pull history from anywhere (TAA's colour
    // clamp hides it). No real movement crosses the picture in a frame. (A guard, 2026-11-06 - not what fixed that day.)
    if (!(abs(mv.x) <= sz.x && abs(mv.y) <= sz.y)) mv = 0;
    OutMV[p] = mv;
}
#else

// Catmull-Rom from 5 bilinear taps (sharper than bilinear, no blockiness); t is game-sized
float4 CR(Texture2D<float4> t, float2 uv)
{
    float tw, th;
    t.GetDimensions(tw, th);
    float2 ts = float2(tw, th), its = 1.0 / ts;
    float2 pos = uv * ts;
    float2 c = floor(pos - 0.5) + 0.5;
    float2 f = pos - c;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 o12 = w2 / w12;
    float2 t0 = (c - 1.0) * its, t3 = (c + 2.0) * its, t12 = (c + o12) * its;
    float4 r = t.SampleLevel(Lin, float2(t12.x, t0.y), 0) * (w12.x * w0.y)
             + t.SampleLevel(Lin, float2(t0.x, t12.y), 0) * (w0.x * w12.y)
             + t.SampleLevel(Lin, t12, 0) * (w12.x * w12.y)
             + t.SampleLevel(Lin, float2(t3.x, t12.y), 0) * (w3.x * w12.y)
             + t.SampleLevel(Lin, float2(t12.x, t3.y), 0) * (w12.x * w3.y);
    float wsum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return saturate(r / wsum);
}

// Sharpening of the upscaler's image: AMD FidelityFX RCAS (FSR 1, MIT licence) on the 4-neighbour
// cross. misc.y = strength: 0..1 up to RCAS's stock maximum, 1..2 its limit raised.
float3 Sharp(int2 p, float3 e)
{
    if (misc.y < 0.001) return e;
    int2 last = int2(sz.xy) - 1;
    float3 b = TDlss(clamp(p + int2(0, -1), 0, last)).rgb;
    float3 d = TDlss(clamp(p + int2(-1, 0), 0, last)).rgb;
    float3 f = TDlss(clamp(p + int2(1, 0), 0, last)).rgb;
    float3 h = TDlss(clamp(p + int2(0, 1), 0, last)).rgb;
    float3 mn4 = min(min(b, d), min(f, h));
    float3 mx4 = max(max(b, d), max(f, h));
    float3 hitMin = min(mn4, e) / (4.0 * mx4 + 1e-5);
    float3 hitMax = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0 - 1e-5);
    float3 lobeRGB = max(-hitMin, hitMax);
    float lim = 0.1875 + 0.0375 * saturate(misc.y - 1.0);
    float lobe = max(-lim, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * saturate(misc.y);
    return saturate((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0));
}

// headset image: DLSS output (or the game image scaled) + what the game drew over the frame
[numthreads(8, 8, 1)]
void HUD(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (p.x >= int(sz.x) || p.y >= int(sz.y)) return;
    float2 uv = (float2(p) + 0.5) * sz.zw;
    float4 o;
    if (misc.x > 0.5) {
        o = T2.SampleLevel(Lin, uv, 0);
        if (misc.z > 0.5 && misc.z < 1.5) {                 // plain scaling: the tag layer over it (2: the world alone, for the warp)
            float4 u = CR(T0, uv);
            o.rgb = saturate(o.rgb * (1.0 - saturate(u.a)) + max(u.rgb, 0.0));
        }
    } else {
        // The UI exists only at the game's (smaller) size. Adding (final - pre-HUD) onto the DLSS
        // image let the difference between the rebuilt scene and the raw low-res one show through
        // wherever the game draws over the frame - with a full-screen overlay (vignette) that is
        // every hard edge (FH5, 2026-10-03). So: estimate the overlay's opacity a per pixel (the
        // smallest alpha that explains the change in every channel with a colour inside 0..1)
        // and blend over the DLSS image:  out = dlss * (1 - a) + pre * a + (fin - pre)
        float a;
        float3 h;                                           // overlay colour premultiplied by a
        if (misc.z > 1.5) {                                 // nothing laid over it: the warp's world-only picture
            a = 0.0;
            h = 0.0;
        } else if (misc.z > 0.5) {
            // T0 = the tag layer (world-space UI at the game size, its own alpha)
            float4 u = CR(T0, uv);
            a = saturate(u.a);
            h = max(u.rgb, 0.0);
        } else {
            float3 fin = CR(T2, uv).rgb, pre = CR(T0, uv).rgb;
            float3 d = fin - pre;
            float3 room = lerp(pre, 1.0 - pre, step(0.0, d));  // how far a channel could move
            float3 ac = abs(d) / max(room, 1e-3);
            a = saturate(max(ac.r, max(ac.g, ac.b)));
            h = d + pre * a;
        }
        o = TDlss(p);
        // dlss_guard (2026-11-13): an eye's upscaler history can end up broken - pure black / pure white (NaN / inf in the
        // 8-bit output) - and stays so until a reset while the game's frame is fine. Pixels pure black or white where the
        // game's frame clearly is not are counted (1 in 256, for the CPU to reset that eye) and replaced by the game's pixel.
        float3 gm = T2.SampleLevel(Lin, uv, 0).rgb;
        float mxo = max(o.r, max(o.g, o.b)), mno = min(o.r, min(o.g, o.b));
        float lg = dot(gm, float3(0.3, 0.59, 0.11));
        bool bad = (mxo <= 0.0 && lg > 0.12) || (mno >= 1.0 && lg < 0.75);
        if (bad) {
            if (((p.x | p.y) & 15) == 0) InterlockedAdd(Bad[uint2(uint(misc.w) & 1, 0)], 1);
            if (misc.w < 1.5) o.rgb = gm;
        }
        o.rgb = saturate(Sharp(p, o.rgb) * (1.0 - a) + h);
        o.a = 1;
    }
    Out[p] = o;
}
#endif
)";

struct Dlss {
    int mode;                          // 0 off, 1 dlss
    UINT ow, oh;                       // headset image size
    float scale;
    bool tried, ngxOk, failed;
    NVSDK_NGX_Parameter* params;
    NVSDK_NGX_Handle* feat[2];
    UINT featW, featH;
    ID3D12PipelineState *psoMV, *psoHUD;
    ID3D12Resource *preHud, *finalLow, *mv, *outDlss, *outFinal;
    D3D12_RESOURCE_STATES preHudState;
    UINT lw, lh;                       // game (render) size of the low-res buffers
    volatile LONG preHudSeq;           // bumped when a pre-HUD copy is queued
    LONG usedSeq;
    EyeRender prev[2];
    bool havePrev[2];
    char status[96] = "off";
    volatile LONG evals, fallbacks, resets;
    float jitSign = 1.f, mvSign = 1.f;
    ID3D12Resource *bad, *badRb;       // dlss_guard: counter texture (2x1 R32_UINT) + readback ring (8 x 256 bytes)
    const UINT* badMap;
    UINT badSlot;
    // AMD FSR (mode 2): amd_fidelityfx_loader_dx12.dll picks the upscaler (FSR 4 on RDNA 4,
    // FSR 3.1 elsewhere) from amd_fidelityfx_upscaler_dx12.dll
    bool fsrTried, fsrOk;
    PfnFfxCreateContext ffxCreate;
    PfnFfxDestroyContext ffxDestroy;
    PfnFfxQuery ffxQuery;
    PfnFfxDispatch ffxDispatch;
    ffxContext fctx[2];
    char fsrVersion[48];
    ULONGLONG lastMs[2];
    // DLSS model: gh3vr.ini dlss_preset (0 = NVIDIA's default, K for Quality: the transformer
    // model; -1 = auto, picked by GPU). dlss_bench=1 rotates K / M / E every 20 s and logs each
    // one's cost.
    int preset;
    bool bench;
    int benchIdx;
    ULONGLONG benchT;
} g_dl;

const int kBenchPresets[3] = {NVSDK_NGX_DLSS_Hint_Render_Preset_K, NVSDK_NGX_DLSS_Hint_Render_Preset_M,
                              NVSDK_NGX_DLSS_Hint_Render_Preset_E};
char PresetLetter(int p) { return p <= 0 ? '-' : char('A' + p - 1); }

// dlss_preset=auto: NVIDIA's default (K, the transformer model) on RTX 40 / 50, the older CNN
// model E on RTX 20 / 30, where tensor throughput is lower and K costs far more (on a 5090 K
// took 1.6 ms per eye frame, E 0.75 ms).
int AutoPreset(ID3D12Device* dev)
{
    DXGI_ADAPTER_DESC1 ad{};
    IDXGIFactory4* f = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) {
        IDXGIAdapter1* a = nullptr;
        if (SUCCEEDED(f->EnumAdapterByLuid(dev->GetAdapterLuid(), IID_PPV_ARGS(&a)))) {
            a->GetDesc1(&ad);
            a->Release();
        }
        f->Release();
    }
    const wchar_t* p = wcsstr(ad.Description, L"RTX ");
    int model = p ? _wtoi(p + 4) : 0;             // 2080, 3080, 4090, 5090 ... (RTX A4000 etc.: 0)
    int series = model >= 1000 && model < 10000 ? model / 1000 : 0;
    int preset = series == 2 || series == 3 ? NVSDK_NGX_DLSS_Hint_Render_Preset_E : 0;
    Log("dlss: dlss_preset=auto: %ls -> %s", ad.Description,
        preset ? "E (RTX 20 / 30: the lighter model)" : "NVIDIA's default for the nvngx_dlss.dll in the game folder (the transformer model from version 310 on)");
    return preset;
}

void DlssSetStatus(const char* s);
const char* UpName() { return g_dl.mode == 2 ? "FSR" : "DLSS"; }

void FsrMessage(uint32_t type, const wchar_t* msg)
{
    Log("fsr: %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", msg);
}

bool FsrInit()
{
    Dlss& d = g_dl;
    if (d.fsrTried) return d.fsrOk;
    d.fsrTried = true;
    wchar_t path[MAX_PATH];
    // The loader finds the upscaler by its name alone - in the game's folder, not beside itself. Installed the Store
    // way (FH3ArcFix launcher), the mod's files are in the launcher's folder: no provider, every create failed 2
    // ("unknown desc type", a tester 2026-10-28). Loaded here first by its full path, the name finds this copy.
    XrModulePath(path, L"amd_fidelityfx_upscaler_dx12.dll");
    if (!LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
        Log("fsr: %ls could not be loaded (error %lu)", path, GetLastError());
    XrModulePath(path, L"amd_fidelityfx_loader_dx12.dll");
    HMODULE m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) {
        Log("fsr: %ls not found (error %lu) - plain scaling", path, GetLastError());
        DlssSetStatus("FSR not available (amd_fidelityfx_*.dll missing) - plain scaling");
        return false;
    }
    d.ffxCreate = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(m, "ffxCreateContext"));
    d.ffxDestroy = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(m, "ffxDestroyContext"));
    d.ffxQuery = reinterpret_cast<PfnFfxQuery>(GetProcAddress(m, "ffxQuery"));
    d.ffxDispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(m, "ffxDispatch"));
    if (!d.ffxCreate || !d.ffxDestroy || !d.ffxQuery || !d.ffxDispatch) {
        Log("fsr: loader has no FFX API exports - plain scaling");
        DlssSetStatus("FSR not available - plain scaling");
        return false;
    }
    d.fsrOk = true;
    Log("fsr: loader ready");
    return true;
}

bool FsrCreate(ID3D12Device* dev, int eye, UINT lw, UINT lh)
{
    Dlss& d = g_dl;
    ffxCreateContextDescUpscaleVersion ver{};
    ver.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver.version = FFX_UPSCALER_VERSION;
    ffxCreateBackendDX12Desc be{};
    be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
    be.header.pNext = &ver.header;
    be.device = dev;
    ffxCreateContextDescUpscale cd{};
    cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    cd.header.pNext = &be.header;
    // the input is the tone-mapped (gamma) image, like DLSS gets
    cd.flags = FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_DEPTH_INFINITE |
               FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
    cd.maxRenderSize = {lw, lh};
    cd.maxUpscaleSize = {d.ow, d.oh};
    cd.fpMessage = FsrMessage;
    ffxReturnCode_t r = d.ffxCreate(&d.fctx[eye], &cd.header, nullptr);
    if (r != FFX_API_RETURN_OK) {
        Log("fsr: create context (eye %d, %ux%u -> %ux%u) failed %u - plain scaling", eye, lw, lh, d.ow, d.oh, r);
        d.fctx[eye] = nullptr;
        d.fsrOk = false;
        DlssSetStatus("FSR create failed - plain scaling");
        return false;
    }
    ffxQueryGetProviderVersion pv{};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    if (d.ffxQuery(&d.fctx[eye], &pv.header) == FFX_API_RETURN_OK && pv.versionName)
        strncpy_s(d.fsrVersion, pv.versionName, _TRUNCATE);
    Log("fsr: eye %d ready (%ux%u -> %ux%u), upscaler %s", eye, lw, lh, d.ow, d.oh, d.fsrVersion);
    sprintf_s(d.status, "FSR %s %.0f%%: %ux%u -> %ux%u", d.fsrVersion, d.scale * 100.f, lw, lh, d.ow, d.oh);
    return true;
}

void DlssSetStatus(const char* s) { strcpy_s(g_dl.status, s); }

// FH3: NGX's own messages into the log (its init failed 0xbad00002 in the sandbox, 2026-10-28; this says why)
void NVSDK_CONV NgxLog(const char* message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
{
    static volatile LONG n;
    if (InterlockedIncrement(&n) > 300 || !message) return;   // (300: init is logged verbose - DlssInitNgx)
    char line[600];
    strncpy_s(line, message, _TRUNCATE);
    for (size_t i = strlen(line); i && (line[i - 1] == '\n' || line[i - 1] == '\r'); i--) line[i - 1] = 0;
    Log("ngx: %s", line);
}

// FH3: NGX asks Windows where ProgramData is (its models are in ProgramData\NVIDIA\NGX\models), and inside FH3's
// AppContainer Windows refuses that question: SHGetKnownFolderPath(FOLDERID_ProgramData) = E_ACCESSDENIED, although
// the environment has ProgramData=C:\ProgramData and the models folder is readable (2026-10-28) - so NGX init failed
// ("NGXGetPath failed to obtain path to models", 0xbad00002). The NGX DLLs' imports of SHGetKnownFolderPath and
// SHGetFolderPathW are redirected as they load (a loader notification for any "*nvngx*" module): when Windows refuses
// the ProgramData question, the answer comes from the environment. Everything else passes through untouched.
using SHGetKnownFolderPathFn = HRESULT(WINAPI*)(REFKNOWNFOLDERID, DWORD, HANDLE, PWSTR*);
using SHGetFolderPathWFn = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
SHGetKnownFolderPathFn r_SHGetKnownFolderPath;
SHGetFolderPathWFn r_SHGetFolderPathW;
volatile LONG g_ngxFolderAnswers;

HRESULT WINAPI Hook_SHGetKnownFolderPath(REFKNOWNFOLDERID id, DWORD f, HANDLE t, PWSTR* out)
{
    HRESULT hr = r_SHGetKnownFolderPath(id, f, t, out);
    if (FAILED(hr) && out && IsEqualGUID(id, FOLDERID_ProgramData)) {
        wchar_t pd[MAX_PATH];
        DWORD n = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
        if (n && n < MAX_PATH) {
            size_t bytes = (n + 1) * sizeof(wchar_t);
            *out = static_cast<PWSTR>(CoTaskMemAlloc(bytes));
            if (*out) {
                memcpy(*out, pd, bytes);
                if (InterlockedIncrement(&g_ngxFolderAnswers) <= 3) Log("dlss: NGX asked for ProgramData (Windows: 0x%08lx) - answered %ls", hr, pd);
                hr = S_OK;
            }
        }
    }
    return hr;
}

HRESULT WINAPI Hook_SHGetFolderPathW(HWND w, int csidl, HANDLE t, DWORD f, LPWSTR path)
{
    HRESULT hr = r_SHGetFolderPathW(w, csidl, t, f, path);
    if (FAILED(hr) && path && (csidl & 0xFF) == CSIDL_COMMON_APPDATA && GetEnvironmentVariableW(L"ProgramData", path, MAX_PATH)) {
        if (InterlockedIncrement(&g_ngxFolderAnswers) <= 3) Log("dlss: NGX asked for the common app data folder (Windows: 0x%08lx) - answered %ls", hr, path);
        hr = S_OK;
    }
    return hr;
}

int PatchNgxImports(BYTE* b)
{
    struct { const char* name; void* fn; } want[] = {{"SHGetKnownFolderPath", (void*)&Hook_SHGetKnownFolderPath},
                                                      {"SHGetFolderPathW", (void*)&Hook_SHGetFolderPathW}};
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(b + reinterpret_cast<IMAGE_DOS_HEADER*>(b)->e_lfanew);
    int n = 0;
    auto patch = [&](ULONGLONG* iat, const ULONGLONG* names) {
        for (size_t i = 0; names[i]; i++) {
            if (names[i] >> 63) continue;
            const char* fn = reinterpret_cast<const char*>(b + (names[i] & 0xFFFFFFFF) + 2);
            for (auto& w : want)
                if (!strcmp(fn, w.name) && iat[i] != reinterpret_cast<ULONGLONG>(w.fn)) {
                    DWORD old;
                    if (VirtualProtect(&iat[i], 8, PAGE_READWRITE, &old)) {
                        iat[i] = reinterpret_cast<ULONGLONG>(w.fn);
                        VirtualProtect(&iat[i], 8, old, &old);
                        n++;
                    }
                }
        }
    };
    auto& dd = nt->OptionalHeader.DataDirectory;
    if (dd[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress)
        for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(b + dd[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress); d->Name; d++)
            patch(reinterpret_cast<ULONGLONG*>(b + d->FirstThunk),
                  reinterpret_cast<const ULONGLONG*>(b + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk)));
    if (dd[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress)
        for (auto* d = reinterpret_cast<IMAGE_DELAYLOAD_DESCRIPTOR*>(b + dd[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress); d->DllNameRVA; d++)
            patch(reinterpret_cast<ULONGLONG*>(b + d->ImportAddressTableRVA), reinterpret_cast<const ULONGLONG*>(b + d->ImportNameTableRVA));
    return n;
}

int PatchNgxGuarded(BYTE* b)
{
    __try {
        return PatchNgxImports(b);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

// the loader's notification (ntdll LdrRegisterDllNotification): every DLL as it is mapped, before its code runs
struct NgxUnicodeString { USHORT Length, MaximumLength; PWSTR Buffer; };
struct NgxDllNotification { ULONG Flags; const NgxUnicodeString* FullDllName; const NgxUnicodeString* BaseDllName; PVOID DllBase; ULONG SizeOfImage; };
using NgxNotifyFn = VOID(CALLBACK*)(ULONG reason, const NgxDllNotification* data, PVOID ctx);
using LdrRegisterDllNotificationFn = LONG(NTAPI*)(ULONG flags, NgxNotifyFn cb, PVOID ctx, PVOID* cookie);

VOID CALLBACK NgxDllLoaded(ULONG reason, const NgxDllNotification* d, PVOID)
{
    if (reason != 1 || !d || !d->BaseDllName || !d->BaseDllName->Buffer) return;   // 1 = loaded
    std::wstring name(d->BaseDllName->Buffer, d->BaseDllName->Length / sizeof(wchar_t));
    for (auto& c : name) c = wchar_t(towlower(c));
    if (name.find(L"nvngx") == std::wstring::npos) return;
    int n = PatchNgxGuarded(static_cast<BYTE*>(d->DllBase));
    Log("dlss: %ls loaded - %d known-folder import(s) redirected (the sandbox refuses NGX the ProgramData folder)", name.c_str(), n);
}

void NgxFolderFix()
{
    static bool done;
    if (done) return;
    done = true;
    HMODULE sh = LoadLibraryW(L"shell32.dll");
    r_SHGetKnownFolderPath = reinterpret_cast<SHGetKnownFolderPathFn>(GetProcAddress(sh, "SHGetKnownFolderPath"));
    r_SHGetFolderPathW = reinterpret_cast<SHGetFolderPathWFn>(GetProcAddress(sh, "SHGetFolderPathW"));
    auto reg = reinterpret_cast<LdrRegisterDllNotificationFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "LdrRegisterDllNotification"));
    PVOID cookie = nullptr;
    LONG st = r_SHGetKnownFolderPath && r_SHGetFolderPathW && reg ? reg(0, &NgxDllLoaded, nullptr, &cookie) : -1;
    Log("dlss: watching for NGX's DLLs to answer their ProgramData question (0x%08lx)", st);
}

bool DlssInitNgx(ID3D12Device* dev)
{
    Dlss& d = g_dl;
    if (d.tried) return d.ngxOk;
    d.tried = true;
    wchar_t dir[MAX_PATH];
    XrModulePath(dir, L"x");
    *wcsrchr(dir, L'\\') = 0;                   // the game folder: nvngx_dlss.dll lives there
    const wchar_t* paths[] = {dir};
    NVSDK_NGX_FeatureCommonInfo fi{};
    fi.PathListInfo.Path = paths;
    fi.PathListInfo.Length = 1;
    fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;   // FH3: NgxLog (was OFF)
    fi.LoggingInfo.LoggingCallback = NgxLog;
    fi.LoggingInfo.DisableOtherLoggingSinks = true;
    // NGX's own application-data folder (its logs / cache): FH3's sandbox can't write the game folder, so the mod's data
    // folder (LocalState) - with the game folder there, init failed 0xbad00002 (2026-10-28). nvngx_dlss.dll is still
    // looked for in the game folder (the path list above).
    wchar_t data[MAX_PATH];
    XrDataDir(data);
    NgxFolderFix();
    // FH3: with its driver part loaded, NGX still failed on "NGXGetPath failed to obtain path to models" - the models
    // are in %ProgramData%\NVIDIA\NGX\models (read access for FH3's package granted, no change), and NVIDIA's registry
    // key is readable by every sandboxed app. So: what the process's environment says, and the known folder; a missing
    // ProgramData / ALLUSERSPROFILE is filled in from the known folder before NGX starts.
    {
        wchar_t pd[MAX_PATH] = L"", au[MAX_PATH] = L"", kf[MAX_PATH] = L"";
        DWORD n1 = GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH), n2 = GetEnvironmentVariableW(L"ALLUSERSPROFILE", au, MAX_PATH);
        PWSTR k = nullptr;
        HRESULT hk = SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &k);
        if (SUCCEEDED(hk) && k) wcscpy_s(kf, k);
        if (k) CoTaskMemFree(k);
        DWORD attr = GetFileAttributesW(L"C:\\ProgramData\\NVIDIA\\NGX\\models");
        Log("dlss: environment ProgramData='%ls' ALLUSERSPROFILE='%ls', known folder '%ls' (0x%08lx), models folder %s (%lu)",
            n1 ? pd : L"(none)", n2 ? au : L"(none)", kf, hk, attr == INVALID_FILE_ATTRIBUTES ? "NOT readable" : "readable",
            attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0);
        const wchar_t* fill = kf[0] ? kf : L"C:\\ProgramData";
        if (!n1) SetEnvironmentVariableW(L"ProgramData", fill);
        if (!n2) SetEnvironmentVariableW(L"ALLUSERSPROFILE", fill);
        if (!n1 || !n2) Log("dlss: environment filled in: ProgramData / ALLUSERSPROFILE = %ls", fill);
    }
    // A Store tester (launcher install, 2026-10-28) had 0xbad00002 right after NGX's driver part loaded, where this PC
    // goes on - the paths it gets go into the log, NGX tells more (verbose), and two other data folders are tried
    // before giving up (the same error once came from a data folder the sandbox could not write).
    auto canWrite = [](const wchar_t* folder) {
        wchar_t probe[MAX_PATH];
        swprintf_s(probe, L"%s\\gh_ngx_probe.tmp", folder);
        HANDLE h = CreateFileW(probe, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) return GetLastError();
        CloseHandle(h);
        return DWORD(0);
    };
    {
        wchar_t dll[MAX_PATH];
        swprintf_s(dll, L"%s\\nvngx_dlss.dll", dir);
        DWORD w = canWrite(data);
        Log("dlss: NGX data folder %ls (%s %lu), nvngx_dlss.dll looked for in %ls (%s)", data, w ? "NOT writable" : "writable", w, dir,
            GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES ? "NOT there" : "there");
    }
    fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;   // (diagnostics: see above)
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID("5f3c9a2e-7d41-4b8e-9a6f-0c2d4e6f8a1b",
                                                            NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", data, dev, &fi);
    for (int alt = 0; alt < 2 && unsigned(r) == 0xbad00002u; alt++) {
        wchar_t other[MAX_PATH];
        if (alt == 0) {
            XrDataDir(other);
            wcscat_s(other, L"\\NGX");
            CreateDirectoryW(other, nullptr);
        } else {
            DWORD n = GetTempPathW(MAX_PATH, other);
            if (n && other[n - 1] == L'\\') other[n - 1] = 0;
        }
        NVSDK_NGX_D3D12_Shutdown1(dev);
        Log("dlss: NGX init failed 0x%08x - trying the data folder %ls (writable: %s)", (unsigned)r, other, canWrite(other) ? "no" : "yes");
        r = NVSDK_NGX_D3D12_Init_with_ProjectID("5f3c9a2e-7d41-4b8e-9a6f-0c2d4e6f8a1b", NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", other, dev, &fi);
    }
    if (unsigned(r) == 0xbad00002u) {
        // the same tester, verbose: NGX's driver part refuses without a word, whatever the data folder. What else
        // differs: NVIDIA's registry key as the sandbox sees it, and the project-id way in - the application-id one next.
        static const wchar_t* kKeys[] = {L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"SOFTWARE\\NVIDIA Corporation\\Global"};
        for (const wchar_t* k : kKeys) {
            HKEY h = nullptr;
            LONG e = RegOpenKeyExW(HKEY_LOCAL_MACHINE, k, 0, KEY_READ, &h);
            if (h) RegCloseKey(h);
            Log("dlss: registry HKLM\\%ls: %s (%ld)", k, e == ERROR_SUCCESS ? "readable" : e == ERROR_FILE_NOT_FOUND ? "not there" : "NOT readable", e);
        }
        NVSDK_NGX_D3D12_Shutdown1(dev);
        r = NVSDK_NGX_D3D12_Init(0x47483356ull /* "GH3V" */, data, dev, &fi);
        Log("dlss: NGX init with an application id instead of the project id: 0x%08x", (unsigned)r);
    }
    fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
    if (NVSDK_NGX_FAILED(r)) {
        Log("dlss: NGX init failed 0x%08x (not an NVIDIA RTX GPU / driver?) - plain scaling", (unsigned)r);
        DlssSetStatus("not available (NGX init) - plain scaling");
        return false;
    }
    if (NVSDK_NGX_FAILED(NVSDK_NGX_D3D12_GetCapabilityParameters(&d.params)) || !d.params) {
        Log("dlss: no capability parameters - plain scaling");
        DlssSetStatus("not available - plain scaling");
        return false;
    }
    int avail = 0, needDrv = 0;
    NVSDK_NGX_Parameter_GetI(d.params, NVSDK_NGX_Parameter_SuperSampling_Available, &avail);
    NVSDK_NGX_Parameter_GetI(d.params, NVSDK_NGX_Parameter_SuperSampling_NeedsUpdatedDriver, &needDrv);
    if (!avail) {
        Log("dlss: DLSS not available (needs newer driver: %d, nvngx_dlss.dll in %ls?) - plain scaling", needDrv, dir);
        DlssSetStatus(needDrv ? "needs a newer NVIDIA driver - plain scaling" : "not available - plain scaling");
        return false;
    }
    d.ngxOk = true;
    Log("dlss: NGX ready, DLSS available");
    return true;
}

// dlss_guard (gh3vr.ini, read at start, default 1): see the HUD shader. 1 = broken pixels replaced + that eye's history
// reset when they show up, 0 = only counted (for the log).
volatile LONG g_dlssGuard = 1, g_guardBad[2], g_guardResets[2];
bool DlssGuardCheck(int eye)   // at this eye's evaluate: true = reset its history now
{
    Dlss& d = g_dl;
    if (!d.badMap || d.badSlot < 8) return false;
    static UINT seen[2];
    static int cool[2];
    const UINT* r = d.badMap + (((d.badSlot - 6) & 7) * 128);   // written 6 HUD passes ago (512-byte slots: D3D12 placement alignment)
    UINT v = r[eye & 1];
    UINT n = v - seen[eye & 1];
    seen[eye & 1] = v;
    if (!n) return false;
    InterlockedAdd(&g_guardBad[eye & 1], LONG(n));
    if (cool[eye & 1] > 0) { cool[eye & 1]--; return false; }   // (counts from before the last reset still coming in)
    if (!g_dlssGuard || n < 24) return false;
    cool[eye & 1] = 6;
    InterlockedIncrement(&g_guardResets[eye & 1]);
    return true;
}

bool DlssMakeTex(ID3D12Device* dev, ID3D12Resource** r, UINT w, UINT h, DXGI_FORMAT f, bool uav,
                 D3D12_RESOURCE_STATES st)
{
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    return SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(r)));
}

// Buffers for game size lw x lh (format of the back buffer) and the headset size.
bool DlssResources(ID3D12Device* dev, UINT lw, UINT lh, DXGI_FORMAT fmt)
{
    Dlss& d = g_dl;
    if (d.failed) return false;
    // a picture under 640 px is not the game's frame (FH6's loading screen draws a 200x200 one, 2026-11-19): skip that
    // frame instead of rebuilding the buffers for it - the rebuild freed buffers the GPU could still be using, and in
    // FH6 turned the HUD layer off for the rest of the run
    if (lw < 640 || lh < 640) {
        static volatile LONG said;
        if (InterlockedIncrement(&said) <= 3) Log("dlss: %ux%u picture skipped (smaller than 640 - not the game's frame)", lw, lh);
        return false;
    }
    if (!d.psoMV) {
        // pipelines share the temporal AA's root signature (32 constants + 3 SRV / 2 UAV table)
        if (!g_taa.rs) return false;
        D3D_SHADER_MACRO hud[] = {{"HUDPASS", "1"}, {nullptr, nullptr}};
        ID3DBlob *a = nullptr, *b = nullptr, *err = nullptr;
        bool ok = SUCCEEDED(D3DCompile(kDlssHlsl, sizeof(kDlssHlsl) - 1, nullptr, nullptr, nullptr, "MV", "cs_5_0",
                                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &a, &err)) &&
                  SUCCEEDED(D3DCompile(kDlssHlsl, sizeof(kDlssHlsl) - 1, nullptr, hud, nullptr, "HUD", "cs_5_0",
                                       D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &b, &err));
        if (ok) {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = g_taa.rs;
            pd.CS = {a->GetBufferPointer(), a->GetBufferSize()};
            ok = SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&d.psoMV)));
            pd.CS = {b->GetBufferPointer(), b->GetBufferSize()};
            ok = ok && SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&d.psoHUD)));
        } else {
            Log("dlss: shader compile FAILED: %s", err ? (const char*)err->GetBufferPointer() : "?");
        }
        if (a) a->Release();
        if (b) b->Release();
        if (err) err->Release();
        if (!ok) {
            d.failed = true;
            DlssSetStatus("FAILED (shaders, see gh3vr.log)");
            return false;
        }
    }
    if (d.lw == lw && d.lh == lh && d.preHud) return true;
    // (retired, not released: the mod's eye-image list may still read the old ones - live render / headset size, 2026-12-04)
    for (ID3D12Resource** r : {&d.preHud, &d.finalLow, &d.mv, &d.outDlss, &d.outFinal})
        if (*r) DxRetire(*r), *r = nullptr;
    bool ok = DlssMakeTex(dev, &d.preHud, lw, lh, fmt, false, D3D12_RESOURCE_STATE_COPY_DEST) &&
              DlssMakeTex(dev, &d.finalLow, lw, lh, fmt, false, D3D12_RESOURCE_STATE_COPY_DEST) &&
              DlssMakeTex(dev, &d.mv, lw, lh, DXGI_FORMAT_R16G16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
              DlssMakeTex(dev, &d.outDlss, d.ow, d.oh, fmt, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
              DlssMakeTex(dev, &d.outFinal, d.ow, d.oh, fmt, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (ok && !d.bad) {   // dlss_guard (kept across size changes)
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = 8 * 512;   // slots 512 apart: D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT (only Windows 11 relaxes it - GitHub #27)
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* m = nullptr;
        if (DlssMakeTex(dev, &d.bad, 2, 1, DXGI_FORMAT_R32_UINT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
            SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                   IID_PPV_ARGS(&d.badRb))) &&
            SUCCEEDED(d.badRb->Map(0, nullptr, &m)) && m) {
            memset(m, 0, 8 * 512);
            d.badMap = static_cast<const UINT*>(m);
        } else {
            Log("dlss_guard: could not create its counter - guard off");
            if (d.badRb) d.badRb->Release(), d.badRb = nullptr;
            if (d.bad) d.bad->Release(), d.bad = nullptr;
            d.badMap = nullptr;
        }
    }
    if (!ok) {
        Log("dlss: could not allocate buffers - off");
        d.failed = true;
        DlssSetStatus("FAILED (buffers)");
        return false;
    }
    d.preHudState = D3D12_RESOURCE_STATE_COPY_DEST;
    d.lw = lw, d.lh = lh;
    Log("dlss: buffers %ux%u -> %ux%u (format %d)", lw, lh, d.ow, d.oh, (int)fmt);
    return true;
}

// Exec, between the tone-mapping list and the HUD lists: save the pre-HUD image.
// The back buffer is NON_PIXEL|PIXEL_SHADER_RESOURCE there (frame captures).
void DlssPreHud(ID3D12CommandQueue* q, ID3D12Resource* bb)
{
    Dlss& d = g_dl;
    if (!g_taa.list || !bb) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    if (!DlssResources(dev, UINT(bd.Width), bd.Height, bd.Format)) {
        dev->Release();
        return;
    }
    UINT ai;
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    ID3D12GraphicsCommandList* l = TaaBegin(&ai, &h, &g, nullptr);
    const D3D12_RESOURCE_STATES kBBState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                           D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    TaaBarrier(l, bb, kBBState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TaaBarrier(l, d.preHud, d.preHudState, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(d.preHud, bb);
    TaaBarrier(l, bb, D3D12_RESOURCE_STATE_COPY_SOURCE, kBBState);
    TaaBarrier(l, d.preHud, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    d.preHudState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    TaaSubmit(q, ai, "the mod's pre-HUD copy list");
    InterlockedIncrement(&d.preHudSeq);
    dev->Release();
}

NVSDK_NGX_PerfQuality_Value DlssQuality(float s)
{
    if (s >= 0.99f) return NVSDK_NGX_PerfQuality_Value_DLAA;
    if (s >= 0.64f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    if (s >= 0.56f) return NVSDK_NGX_PerfQuality_Value_Balanced;
    if (s >= 0.45f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
}

// One block of 5 descriptors in the temporal AA's heap: t0 t1 t2 u0 u1 (null where absent).
D3D12_GPU_DESCRIPTOR_HANDLE DlssTable(ID3D12Device* dev, ID3D12Resource* t0, DXGI_FORMAT f0, ID3D12Resource* t1,
                                      DXGI_FORMAT f1, ID3D12Resource* t2, DXGI_FORMAT f2, ID3D12Resource* u0,
                                      DXGI_FORMAT fu, ID3D12Resource* u1 = nullptr)
{
    Taa& t = g_taa;
    UINT base = TaaRingBlock();
    D3D12_CPU_DESCRIPTOR_HANDLE h = t.heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(base) * t.inc;
    D3D12_GPU_DESCRIPTOR_HANDLE g = t.heap->GetGPUDescriptorHandleForHeapStart();
    g.ptr += UINT64(base) * t.inc;
    ID3D12Resource* srv[3] = {t0, t1, t2};
    DXGI_FORMAT sf[3] = {f0, f1, f2};
    for (int i = 0; i < 3; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Texture2D.MipLevels = 1;
        sv.Format = sf[i] != DXGI_FORMAT_UNKNOWN ? sf[i] : DXGI_FORMAT_R8G8B8A8_UNORM;
        dev->CreateShaderResourceView(srv[i], &sv, h);
        h.ptr += t.inc;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    uv.Format = fu != DXGI_FORMAT_UNKNOWN ? fu : DXGI_FORMAT_R8G8B8A8_UNORM;
    dev->CreateUnorderedAccessView(u0, nullptr, &uv, h);
    h.ptr += t.inc;
    if (u1) uv.Format = DXGI_FORMAT_R32_UINT;
    dev->CreateUnorderedAccessView(u1, nullptr, &uv, h);
    return g;
}

__declspec(noinline) void STDMETHODCALLTYPE HookBody_OMSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts,
                                    BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    bool uiBind = false;   // this bind belongs to the HUD list: no foveated rendering on it
    {
        // HUD layer: the flat-HUD phase's binds of the back buffer go to our texture
        UiList* ul = g_uiReady ? UiFind(cl) : nullptr;
        bool redir = false, wredir = false, keepDepth = false;
        RtvInfo r0{};
        if (g_uiReady && n == 1 && rts && LookupView(g_rtv, rts[0].ptr, &r0) && r0.res && r0.w == g_uiLW && r0.h == g_uiLH &&
            r0.samples == 1 && UiRedirectWanted()) {
            RtvInfo dd{};
            bool depth = dsv && LookupView(g_dsv, dsv->ptr, &dd) && dd.res;
            // FH3: name tags / markers are drawn like its flat HUD - into the full-size R10G10B10A2 target with the
            // game's depth bound (they hide behind things): redirected with the depth kept
            bool fh3World = depth && r0.fmt == DXGI_FORMAT_R10G10B10A2_UNORM && dd.w == r0.w && dd.h == r0.h;
            if ((!depth || fh3World) && t_uiWorld) {
                if (g_wuOn && g_wuLayer) {   // (FH3's layers are at the game size: UiScaled() is false)
                    keepDepth = fh3World;
                    if (!ul) {
                        ul = UiClaim(cl);
                        if (!ul) InterlockedIncrement(&g_uiNoSlot);
                    }
                    wredir = ul != nullptr;
                }
                if (!wredir) InterlockedIncrement(&g_uiWorldBinds);
            }
            // FH3: the flat HUD binds the full-size R10G10B10A2 target WITH the scene's depth buffer (FH4 drew it into the
            // back buffer without one): that bind is redirected too, the depth kept (the HUD's pipelines expect one).
            // Not with an upscaler yet (the layer is then the headset's size, the depth the game's).
            bool fh3Hud = depth && r0.fmt == DXGI_FORMAT_R10G10B10A2_UNORM && dd.w == r0.w && dd.h == r0.h && !UiScaled();
            if ((!depth || fh3Hud) && t_uiFov > 0.f && !t_uiWorld) {
                if (!ul) {
                    ul = UiClaim(cl);
                    if (!ul) InterlockedIncrement(&g_uiNoSlot);
                }
                redir = ul != nullptr;
                keepDepth = redir && fh3Hud;
            }
        }
        uiBind = redir || ul != nullptr;
        if (ul && (redir || wredir) && !ul->wCleared && g_wuLayer && g_wuOn) {
            // one UI list per frame: the tag layer is wiped at the list's first UI bind of either kind
            const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
            o_ClearRTV(cl, g_wuRtv, zero, 0, nullptr);
            ul->wCleared = true;
            InterlockedIncrement(&g_wuRedirs);
        }
        if (wredir) {
            // world-space UI: into the tag layer, at the game's own size (no viewport change)
            if (ul->redirected) {
                ul->redirected = false;
                if (UiScaled()) UiApplyView(cl, *ul, false);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE sub = g_wuRtv;
            o_OMSetRT(cl, 1, &sub, FALSE, keepDepth ? dsv : nullptr);   // FH3: with the game's depth (see fh3World)
            ul->wRedirected = true;
        } else if (redir) {
            D3D12_CPU_DESCRIPTOR_HANDLE sub = g_uiRtv;
            o_OMSetRT(cl, 1, &sub, FALSE, keepDepth ? dsv : nullptr);   // FH3: with the game's depth (see fh3Hud)
            if (!ul->cleared) {   // one UI list per frame: wiped at its first flat-HUD bind
                const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
                o_ClearRTV(cl, sub, zero, 0, nullptr);
                ul->cleared = true;
                InterlockedIncrement(&g_uiRedirs);
            }
            ul->redirected = true;
            g_uiRedirMs = GetTickCount64();
            if (UiScaled()) UiApplyView(cl, *ul, true);
        } else {
            o_OMSetRT(cl, n, rts, single, dsv);
            if (ul && ul->redirected) {
                ul->redirected = false;
                if (UiScaled()) UiApplyView(cl, *ul, false);
            }
        }
    }
    if (g_capOn) CapBind(cl, n, rts, dsv);
    if (TaaCapture() && n && rts && dsv) {
        // the MSAA scene target and the depth drawn with it (temporal AA inputs)
        RtvInfo r{}, d{};
        bool haveR = LookupView(g_rtv, rts[0].ptr, &r), haveD = haveR && LookupView(g_dsv, dsv->ptr, &d);
        // (its depth buffer is D32_FLOAT; the main scene's is D32_FLOAT_S8X24 - with MSAA off that is
        // what tells the final-scene image from the scene target itself, frame captures 2026-10-03)
        if (haveD && n == 1 && r.res && r.samples == 1 && r.w == g_rtW && r.h == g_rtH && r.fmt == DXGI_FORMAT_R11G11B10_FLOAT &&
            d.res && d.samples == 1 && d.fmt == DXGI_FORMAT_D32_FLOAT) {
            if (g_taaPostChecked != r.res) {
                g_taaPostChecked = r.res;
                // FH3: its final-scene image (the one it tone-maps, frame capture 2026-10-28) takes no UAV; TaaRun
                // writes it through a copy
                g_taaPostCheckedOk = true;
                Log("taa: final-scene image %p (%s UAV) - the image tone mapping reads", (void*)r.res,
                    (r.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) ? "with" : "without");
            }
            if (g_taaPostCheckedOk) {
                TaaHold(&g_taaPostScene, r.res);
                TaaAddTmList(cl);   // FH3: a list that draws the final-scene image (TAA may run after it)
                g_taaPostMs = GetTickCount64();
                // FH4 only resolves the MSAA scene when something needs the resolved image; on
                // other frames (long stretches while driving) there is no resolve to hang the job
                // on, and temporal AA stopped. The final-scene draw happens every frame: a frame
                // nothing registered yet gets its job here. In this list the game has already
                // made the MSAA depth a shader resource.
                EyeRender fe;
                if (!g_taa.failed && g_taaMsaaDepth && XrPeekRenderFrame(&fe) && fe.eye >= 0 && LONG64(fe.frameNo) != g_taaRegFrame) {
                    TaaRegisterPost(cl, r.res, g_taaMsaaDepth);
                }
            }
        }
        if (haveD && r.samples > 1 && r.w == g_rtW && r.h == g_rtH && d.w == g_rtW && d.h == g_rtH) {
            TaaHold(&g_taaMsaaRt, r.res);
            TaaHold(&g_taaMsaaDepth, d.res);
        } else if (haveD && r.res && r.samples == 1 && r.w == g_rtW && r.h == g_rtH &&
                   r.fmt == DXGI_FORMAT_R11G11B10_FLOAT && d.res && d.samples == 1 && d.w == g_rtW && d.h == g_rtH &&
                   d.fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT &&   // the main scene depth (other passes use D32)
                   (r.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            if (g_taaSsRt != r.res || g_taaSsDepth != d.res)
                Log("taa: MSAA off - scene %p, depth %p (single-sample)", (void*)r.res, (void*)d.res);
            TaaHold(&g_taaSsRt, r.res);
            TaaHold(&g_taaSsDepth, d.res);
        }
    }
    if (TaaCapture() && n && rts) {
        RtvInfo r{};
        if (LookupView(g_rtv, rts[0].ptr, &r) && r.res &&
            (r.res == g_backBuf[0] || r.res == g_backBuf[1] || r.res == g_backBuf[2] || r.res == g_backBuf[3]) &&
            true)
            TaaAddBBList(cl, r.res);
    }
    if (!g_vrsOk) return;
    // command lists this thread turned VRS on for (a list is recorded by one thread at a time)
    thread_local ID3D12GraphicsCommandList* t_on[8];
    int slot = -1;
    for (int i = 0; i < 8; i++)
        if (t_on[i] == cl) slot = i;
    int eye = -1;
    // (not on the HUD: the rate image left the map and speedo in the corners pixelated with TAA, FH6 2026-10-07)
    if (g_foveated && n && rts && g_rtW && !uiBind) {
        RtvInfo ri{};
        AcquireSRWLockShared(&g_rtvLock);
        auto it = g_rtv.find(rts[0].ptr);
        bool found = it != g_rtv.end();
        if (found) ri = it->second;
        ReleaseSRWLockShared(&g_rtvLock);
        if (!found) {
            InterlockedIncrement(&g_vrsUnknown);
        } else if (ri.w == g_rtW && ri.h == g_rtH) {
            bool back = false;
            for (auto* b : g_backBuf) back |= b == ri.res;
            EyeRender e;
            if (!back) {
                InterlockedIncrement(&g_vrsFull);
                if (XrPeekRenderFrame(&e) && e.eye >= 0) eye = e.eye;
            }
        }
    }
    ID3D12Resource* img = eye >= 0 ? g_vrsImg[eye] : nullptr;
    if (!img && slot < 0) return;
    ID3D12GraphicsCommandList5* c5 = nullptr;
    if (FAILED(cl->QueryInterface(IID_PPV_ARGS(&c5)))) return;
    if (img) {
        static const D3D12_SHADING_RATE_COMBINER comb[2] = {D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                                                            D3D12_SHADING_RATE_COMBINER_OVERRIDE};
        c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, comb);
        c5->RSSetShadingRateImage(img);
        {   // GitHub #27: what the first binds go into (a bind into a list that can't take it would be an invalid call)
            static volatile LONG said;
            if (InterlockedIncrement(&said) <= 3)
                Log("foveated rendering: bind %ld - eye %d rate image %p into the game's list %p (type %d)", said, eye, (void*)img,
                    (void*)cl, int(cl->GetType()));
        }
        if (slot < 0) {
            for (int i = 0; i < 8 && slot < 0; i++)
                if (!t_on[i]) slot = i;
            if (slot < 0) slot = 0;
            t_on[slot] = cl;
        }
        InterlockedIncrement(&g_vrsBinds[eye]);
        InterlockedOr(&g_vrsEyeBits, 1 << eye);
    } else {
        c5->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
        c5->RSSetShadingRateImage(nullptr);
        t_on[slot] = nullptr;
    }
    c5->Release();
}

void STDMETHODCALLTYPE Hook_OMSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts,
                                    BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    static GhStackSlot slot = {"OMSetRenderTargets", kGhStackNeed};
    if (GhStackLow(slot)) return o_OMSetRT(cl, n, rts, single, dsv);
    return HookBody_OMSetRT(cl, n, rts, single, dsv);
}

// shading rate for a view direction this many degrees off the eye's forward axis
D3D12_SHADING_RATE RateFor(float deg, int mode)
{
    static const float inner[4] = {0, 40.f, 30.f, 22.f}, mid[4] = {0, 60.f, 50.f, 40.f};
    if (deg < inner[mode]) return D3D12_SHADING_RATE_1X1;
    if (deg < mid[mode] || !g_vrs4x4) return D3D12_SHADING_RATE_2X2;
    return D3D12_SHADING_RATE_4X4;
}

ID3D12Resource* MakeRateImage(ID3D12Device* dev, const float* tan, int mode)
{
    UINT tw = (g_rtW + g_vrsTile - 1) / g_vrsTile, th = (g_rtH + g_vrsTile - 1) / g_vrsTile;
    UINT pitch = (tw + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    D3D12_HEAP_PROPERTIES hpDef{D3D12_HEAP_TYPE_DEFAULT}, hpUp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = tw;
    td.Height = th;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R8_UINT;
    td.SampleDesc.Count = 1;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = UINT64(pitch) * th;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource *img = nullptr, *up = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hpDef, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&img))) ||
        FAILED(dev->CreateCommittedResource(&hpUp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
                                            nullptr, IID_PPV_ARGS(&up)))) {
        if (img) img->Release();
        return nullptr;
    }
    uint8_t* p = nullptr;
    up->Map(0, nullptr, reinterpret_cast<void**>(&p));
    float sx = tan[0] + tan[1], sy = tan[2] + tan[3];
    for (UINT y = 0; y < th; y++) {
        float ty = tan[2] - (float(y) + 0.5f) * float(g_vrsTile) / float(g_rtH) * sy;
        for (UINT x = 0; x < tw; x++) {
            float tx = -tan[0] + (float(x) + 0.5f) * float(g_vrsTile) / float(g_rtW) * sx;
            float deg = atanf(sqrtf(tx * tx + ty * ty)) * 57.29578f;
            p[size_t(y) * pitch + x] = uint8_t(RateFor(deg, mode));
        }
    }
    up->Unmap(0, nullptr);

    GhResetList(g_vrsAlloc, g_vrsList, nullptr, "the mod's foveated rate-image upload");
    D3D12_TEXTURE_COPY_LOCATION dstL{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, srcL{up};
    srcL.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcL.PlacedFootprint.Footprint = {DXGI_FORMAT_R8_UINT, tw, th, 1, pitch};
    g_vrsList->CopyTextureRegion(&dstL, 0, 0, 0, &srcL, nullptr);
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = img;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_SHADING_RATE_SOURCE;
    g_vrsList->ResourceBarrier(1, &b);
    if (GhCloseList(g_vrsList, "the mod's foveated rate-image upload")) {
        ID3D12CommandList* lists[] = {g_vrsList};
        o_Exec(g_vrsQueue, 1, lists);   // the original: our own queue must not become "the game queue"
        GhDevCheck("the mod's foveated rate-image upload", -1, true);
    }
    GhDescOnce("foveated rate image", img, true);
    g_vrsQueue->Signal(g_vrsFence, ++g_vrsFenceVal);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_vrsFence->SetEventOnCompletion(g_vrsFenceVal, ev);
    WaitForSingleObject(ev, 2000);
    CloseHandle(ev);
    up->Release();
    return img;
}

// Render thread, every Present: support check, back buffers, per-eye frustums, (re)build.
void VrsOnPresent(IDXGISwapChain* sc)
{
    static const char* names[4] = {"off", "quality", "balanced", "performance"};
    ID3D12Device* dev = nullptr;
    if (FAILED(sc->GetDevice(IID_PPV_ARGS(&dev)))) return;
    if (!g_vrsChecked) {
        g_vrsChecked = true;
        D3D12_FEATURE_DATA_D3D12_OPTIONS6 o6{};
        if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &o6, sizeof(o6))) &&
            o6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2 && o6.ShadingRateImageTileSize) {
            g_vrsTile = o6.ShadingRateImageTileSize;
            g_vrs4x4 = o6.AdditionalShadingRatesSupported != 0;
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_vrsQueue))) &&
                SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_vrsAlloc))) &&
                SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_vrsAlloc, nullptr,
                                                 IID_PPV_ARGS(&g_vrsList))) &&
                SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_vrsFence)))) {
                g_vrsList->SetName(L"GrayHorizon VRS");
                g_vrsList->Close();
                g_vrsOk = o_OMSetRT != nullptr;
            }
        }
        Log("foveated rendering: VRS tier %d, tile %u, 4x4 %s -> %s", (int)o6.VariableShadingRateTier, g_vrsTile,
            g_vrs4x4 ? "yes" : "no", g_vrsOk ? "available" : "NOT available");
    }
    if (!g_vrsOk) {
        strcpy_s(g_vrsStatus, "not supported by this GPU");
        dev->Release();
        return;
    }
    DXGI_SWAP_CHAIN_DESC d{};
    sc->GetDesc(&d);
    if (d.BufferDesc.Width != g_rtW || d.BufferDesc.Height != g_rtH) {
        g_rtW = d.BufferDesc.Width;
        g_rtH = d.BufferDesc.Height;
        g_vrsBuiltMode = -1;
    }
    for (UINT i = 0; i < 4; i++) {
        ID3D12Resource* b = nullptr;
        if (i < d.BufferCount && SUCCEEDED(sc->GetBuffer(i, IID_PPV_ARGS(&b)))) b->Release();
        g_backBuf[i] = b;
    }
    // which eye this presented frame was, and whether the rate images used for it matched
    EyeRender e;
    if (XrPeekRenderFrame(&e) && e.eye >= 0) {
        LONG bits = InterlockedExchange(&g_vrsEyeBits, 0);
        if (bits & (1 << (1 - e.eye))) InterlockedIncrement(&g_vrsEyeWrong);
        else if (bits) InterlockedIncrement(&g_vrsEyeOk);
        float t[4] = {e.tanL, e.tanR, e.tanU, e.tanD};
        memcpy(g_eyeTan[e.eye], t, sizeof(t));
        g_eyeTanHave[e.eye] = true;
    }
    int mode = g_foveated;
    if (mode < 0 || mode > 3) mode = 0;
    bool changed = mode != g_vrsBuiltMode;
    for (int i = 0; i < 2 && !changed; i++)
        for (int k = 0; k < 4; k++)
            if (g_eyeTanHave[i] && fabsf(g_eyeTan[i][k] - g_vrsBuiltTan[i][k]) > 0.01f) changed = true;
    ULONGLONG now = GetTickCount64();
    if (changed && (mode != g_vrsBuiltMode || now - g_vrsBuiltMs > 1000) && g_rtW && (g_eyeTanHave[0] || g_eyeTanHave[1] || !mode)) {
        g_vrsBuiltMs = now;
        g_vrsBuiltMode = mode;
        for (int i = 0; i < 2; i++) {
            float t[4];
            if (g_eyeTanHave[i]) memcpy(t, g_eyeTan[i], sizeof(t));
            else if (g_eyeTanHave[1 - i]) {    // not seen yet: the other eye, mirrored
                const float* o = g_eyeTan[1 - i];
                t[0] = o[1]; t[1] = o[0]; t[2] = o[2]; t[3] = o[3];
            } else {
                t[0] = t[1] = t[2] = t[3] = 1.f;
            }
            memcpy(g_vrsBuiltTan[i], t, sizeof(t));
            DxRetire(g_vrsImg[i]);   // released 30 presents later (it leaked on purpose before live render size)
            g_vrsImg[i] = mode ? MakeRateImage(dev, t, mode) : nullptr;
        }
        if (mode)
            Log("foveated rendering: %s, %ux%u rate image per eye (left eye L%.2f R%.2f U%.2f D%.2f)", names[mode],
                (g_rtW + g_vrsTile - 1) / g_vrsTile, (g_rtH + g_vrsTile - 1) / g_vrsTile, g_vrsBuiltTan[0][0],
                g_vrsBuiltTan[0][1], g_vrsBuiltTan[0][2], g_vrsBuiltTan[0][3]);
        else
            Log("foveated rendering: off");
    }
    sprintf_s(g_vrsStatus, "%s%s", names[mode], mode && !g_vrsImg[0] ? " (waiting for VR)" : "");
    dev->Release();
}

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using ResizeFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

PresentFn o_Present;
ResizeFn o_Resize;

constexpr int SLOT_PRESENT = 8, SLOT_RESIZE = 13, SLOT_EXEC = 10;

ID3D12CommandQueue* volatile g_gameQueue;   // last DIRECT queue that executed work
volatile LONG g_presents, g_execs;
volatile ULONGLONG g_lastPresentMs;
volatile LONG64 g_totalPresents;       // never reset (status window)   // for the camera side's "game drawing but camera unhooked" check
bool g_descLogged;

// Present / ExecuteCommandLists calling back into themselves on the same thread: the Steam overlay's Present hook
// (gameoverlayrenderer64.dll, loaded with FH4 from Steam even with the overlay off) calls Present again from inside
// ours. Without this it went round until the stack ran out: GitHub issue #3 and Discord 2026-10-20, a guard-page
// fault in D3D12Core.dll / nvwgf2umx.dll at the first Present, 1 MB of stack full of the same loop (FH5 and FH6 have
// had this since FH5's first-Present crash).
thread_local int t_presentDepth, t_execDepth;
volatile LONG g_reenterPresent, g_reenterExec;

void MeterExecMark(ID3D12CommandList* const* l, UINT n);   // ghexpo_dx.inc: lists sent to the GPU, in order
__declspec(noinline) void STDMETHODCALLTYPE HookBody_Exec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    if (t_execDepth > 0) {
        if (InterlockedIncrement(&g_reenterExec) <= 3) Log("ExecuteCommandLists re-entered - passing through");
        MeterExecMark(lists, n), o_Exec(q, n, lists);
        return;
    }
    struct Depth { Depth() { t_execDepth++; } ~Depth() { t_execDepth--; } } depth;
    InterlockedIncrement(&g_execs);
    // the HUD layer holds this frame's HUD once the list that wiped and redrew it runs
    if (g_uiReady)
        for (UINT i = 0; i < n; i++) {
            UiList* u = UiFind(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
            if (u && u->cleared) InterlockedExchange64(&g_uiExecAt, g_totalPresents);
            if (u && u->wCleared) InterlockedExchange64(&g_wuExecAt, g_totalPresents);
        }
    D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
    const char* gw = d.Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? "the game's command lists (direct queue)"
                     : d.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "the game's command lists (compute queue)"
                     : "the game's command lists (other queue)";   // GitHub #27: GhDevCheck after each batch
    if (d.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        g_gameQueue = q;
        DxDebugAttach(q);   // FH3: d3d_debug=1 only
    }
    if (g_capOn)
        for (UINT i = 0; i < n; i++)
            if (CapEv* e = CapNew(CAP_EXEC, lists[i])) {
                e->a = q;
                e->n = i;
            }
    if ((g_taaJobCount > 0 || g_dlssOn || DepthOnly()) && lists) {
        // Temporal AA runs right before the batch that tone-maps into the back buffer. After
        // ResolveSubresource FH4 still rebuilds the resolved scene twice (a compute pass at
        // the end of that batch, then a full draw into it in the next batch, after bloom);
        // both overwrote earlier attempts. The HUD draws after tone mapping.
        bool bb = false;
        for (UINT i = 0; i < n; i++) bb |= TaaIsBBList(lists[i]);
        TaaJob j{};
        bool tookBB = bb && g_taa.depth && !g_dlssOn && g_taaOn && g_outsideCam != 3 && TaaTakeArmed(&j);   // (forzavista: no TAA)
        if (tookBB) {
            // The frame about to be tone-mapped and presented is the oldest queued one. The
            // resolve-time lookup can be a frame early (the next frame is recorded while the
            // previous one is still being submitted): that is the other eye.
            EyeRender now;
            if (XrPeekRenderFrame(&now) && now.eye >= 0) {
                if (now.frameNo != j.e.frameNo) InterlockedIncrement(&g_taaRelabel);
                j.e = now;
                {
                    ID3D12Resource* ps = g_taaPostScene;
                    if (ps && ps != j.scene && GetTickCount64() - g_taaPostMs < 100) {   // MSAA on or off
                        ps->AddRef();
                        j.scene->Release();
                        j.scene = ps;
                        if (g_taaPostLogged != ps) {
                            g_taaPostLogged = ps;
                            Log("taa: the game draws the final scene into %p, not into the resolved image - temporal AA runs on that", (void*)ps);
                        }
                    }
                }
                if (g_capOn)   // capture marker: "UI projection aspect -1" = our temporal AA ran here (on the scene image in fov)
                    if (CapEv* ce = CapNew(CAP_UI, j.scene)) ce->f[0] = -1.f, ce->f[1] = float(reinterpret_cast<uintptr_t>(j.scene) & 0xFFFFF);
                InterlockedIncrement(&g_taaBBRuns);

                TaaRun(q, j);   // before tone mapping reads the scene
            }
            TaaJobRelease(j);
        }
        // split after the resolve list: snapshot the depth while it is still the scene's;
        // with DLSS also after the tone-mapping list: save the image before the HUD
        UINT start = 0;
        bool preDone = false, postDone = false;
        for (UINT i = 0; i < n; i++) {
            TaaJob jd;
            bool depthHere = TaaFindUnarmed(lists[i], &jd);
            ID3D12Resource* bbRes = (g_dlssOn && !preDone) ? TaaBBRes(lists[i]) : nullptr;
            // FH3: draws the final-scene image - marked at its bind, or the frame's second list that makes the scene
            // depth readable (the first is earlier in the frame; the job sits on either, whichever came first in the
            // frame's numbering)
            bool depthList = !g_dlssOn && TaaIsDepthList(lists[i]);
            if (depthList) g_taaDepthListsThisFrame++;
            bool postHere = !g_dlssOn && !postDone && (TaaIsTmList(lists[i]) || (depthList && g_taaDepthListsThisFrame >= 2));
            if (!depthHere && !bbRes && !postHere) continue;
            MeterExecMark(lists + start, i + 1 - start), o_Exec(q, i + 1 - start, lists + start), GhDevCheck(gw, int(i + 1 - start));
            start = i + 1;
            if (depthHere) {
                if (g_capOn)   // capture marker: "UI projection aspect -2" = our depth snapshot here
                    if (CapEv* ce = CapNew(CAP_UI, lists[i])) ce->f[0] = -2.f;
                TaaDepthCopy(q, jd);
                MeterRun(q, jd);   // the outside meter (ghexpo_dx.inc)
                // With the upscaler nothing takes armed jobs. Jobs now sit on whichever list draws
                // the final scene (a pool), so armed ones filled the four slots for 500 ms each and
                // only about one frame in ten got a fresh depth snapshot (log 2026-10-03: 720
                // upscaled frames, ~70 snapshots per 5 s). Done = dropped, as in the FH5 / FH6 mods.
                if (g_dlssOn || DepthOnly()) TaaCancelList(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
                else TaaArm(lists[i]);
            }
            if (bbRes) {
                DlssPreHud(q, bbRes);
                preDone = true;
            }
            if (postHere) {
                postDone = true;   // the first such list of the batch (the later ones finish the image and tone-map it)
                // FH3: this list drew the final-scene image, which FH3 tone-maps later in this same batch, before
                // any back-buffer list (frame captures 2026-10-28). The job sits on an earlier list (the first that
                // makes the depth readable) and is armed by now.
                if (g_taa.depth && g_taaPostScene) {
                    ID3D12Resource* ps = g_taaPostScene;
                    TaaJob jt{};
                    EyeRender now;
                    bool took = TaaTakeArmed(&jt);
                    if (!took) InterlockedIncrement(&g_taaTmMiss);
                    if (took && XrPeekRenderFrame(&now) && now.eye >= 0) {
                        InterlockedIncrement(&g_taaTmRuns);

                        if (now.frameNo != jt.e.frameNo) InterlockedIncrement(&g_taaRelabel);
                        jt.e = now;
                        if (jt.scene != ps) {
                            ps->AddRef();
                            jt.scene->Release();
                            jt.scene = ps;
                        }
                        jt.sceneState = D3D12_RESOURCE_STATE_RENDER_TARGET;   // still being drawn into
                        static bool said;
                        if (!said) said = true, Log("taa: runs right after the list that draws the final-scene image %p (FH3)", (void*)ps);
                        if (g_capOn)
                            if (CapEv* ce = CapNew(CAP_UI, jt.scene)) ce->f[0] = -1.f, ce->f[1] = float(reinterpret_cast<uintptr_t>(jt.scene) & 0xFFFFF);
                        TaaRun(q, jt);
                    }
                    if (took) TaaJobRelease(jt);
                }
            }
        }
        if (start < n) MeterExecMark(lists + start, n - start), o_Exec(q, n - start, lists + start), GhDevCheck(gw, int(n - start));
        return;
    }
    MeterExecMark(lists, n), o_Exec(q, n, lists), GhDevCheck(gw, int(n));
}

void STDMETHODCALLTYPE Hook_Exec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    static GhStackSlot slot = {"ExecuteCommandLists", kGhStackNeed};
    GhCpuSample(1);   // which core the submit threads run on (ghcpu.inc)
    if (GhStackLow(slot)) return o_Exec(q, n, lists);
    return HookBody_Exec(q, n, lists);
}

__declspec(noinline) HRESULT STDMETHODCALLTYPE HookBody_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    g_taaDepthListsThisFrame = 0;   // FH3 temporal AA (HookBody_Exec)

    if (t_presentDepth > 0) {
        if (InterlockedIncrement(&g_reenterPresent) <= 3) Log("Present re-entered (depth %d) - passing through", t_presentDepth);
        return o_Present(sc, sync, flags);
    }
    struct Depth { Depth() { t_presentDepth++; } ~Depth() { t_presentDepth--; } } depth;
    XrFramePresentEnter();   // frame timing: the game's own part ends here
    InterlockedIncrement(&g_presents);
    g_lastPresentMs = GetTickCount64();
    InterlockedIncrement64(&g_totalPresents);
    DxGraveTick();   // live render size: old game-size textures, released some frames later
    if (!g_descLogged) {
        g_descLogged = true;
        DXGI_SWAP_CHAIN_DESC d{};
        sc->GetDesc(&d);
        Log("game swapchain %p: %ux%u format %d buffers %u windowed %d, direct queue %p",
            sc, d.BufferDesc.Width, d.BufferDesc.Height, (int)d.BufferDesc.Format, d.BufferCount,
            d.Windowed, g_gameQueue);
    }
    CapOnPresent();
    GpuUtilSample(g_gameQueue);
    VrsOnPresent(sc);   // before XrOnPresent, which retires the frame being presented
    XrFrameMark(1);   // FT_PRE: the hook's own work before the XR part
    GhDevCheck("the game's frame, before the mod's headset work at Present", -1, true);
    XrOnPresent(sc, g_gameQueue);
    GhDevCheck("the mod's headset work at Present (eye copy, upscaler, warp, xrEndFrame)", -1, true);
    XrFrameMark(7);   // FT_XR: the rest of the XR part (copies, HUD, warp)
    HRESULT hr = o_Present(sc, sync, flags);
    XrFramePresentReturn();   // FT_PRESENT: the monitor Present
    GhDevCheckPresent();
    if (FAILED(hr)) {
        static volatile LONG said;
        if (InterlockedIncrement(&said) <= 3) Log("device check: the game's Present returned 0x%08lx (frame %lld)", hr, g_totalPresents);
        GhDevCheck("the game's Present", -1, true);
    }
    return hr;
}

}  // namespace (the DRED functions below are called from camhook)

// --- FH3: D3D12's crash breadcrumbs (DRED) ---------------------------------------------------------------------------
// FH3 stops itself (exe+0x1F28DEC, a store to address 0) when a graphics call returns an error - with canted per-eye
// rendering it did so with DXGI_ERROR_INVALID_CALL (2026-10-28), and nothing in the log said which call. DRED, switched
// on before FH3 makes its device (Worker, first thing), records what each command list was doing; when the device is
// removed, DxDredReport puts the lists that hadn't finished, and their last operations, in the log - from Present
// (device removed / reset) and from the crash report. (The probe v10 did the same.) If the device was NOT removed, the
// error was one call's own bad arguments, which only the D3D12 debug layer can name.
bool g_d3dDebug;   // d3d_debug=1 and the debug layer is on
int g_d3dDebugMode;   // gh3vr.ini d3d_debug: 1 debug layer, 2 + full GPU-based validation, 3 + GPU validation of states only

void DxEnableDred()
{
    // gh3vr.ini [debug] dred=1 - off by default, as in FH4 (2026-11-28): it was on for everyone, costs a few percent of
    // GPU time, and is the suspect for FH3's memory growing about 1 GB a minute on a Windows 10 PC (GitHub #27).
    wchar_t dini[MAX_PATH];
    XrSettingsPath(dini);
    if (GetPrivateProfileIntW(L"debug", L"dred", 0, dini)) {
        ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
        HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&s));
        if (SUCCEEDED(hr)) {
            s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
            s->Release();
        }
        Log("DRED (D3D12 breadcrumbs + page faults) for the game's device: 0x%08lx ([debug] dred=1)", hr);
    } else Log("DRED off (D3D12 breadcrumbs: [debug] dred=1 in gh3vr.ini switches them on, for a device-removed crash)");
    // gh3vr.ini d3d_debug=1: the D3D12 debug layer too (slow - for finding a failing call). DRED says THAT the device
    // was removed for an invalid call (canted per-eye, 2026-10-28); the debug layer says WHICH call, and why - its
    // messages go into the log (DxDebugAttach). Needs Windows' optional feature "Graphics Tools" (d3d12SDKLayers.dll).
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    int dbgMode = int(GetPrivateProfileIntW(L"settings", L"d3d_debug", 0, ini));
    g_d3dDebugMode = dbgMode;
    if (dbgMode) {
        ID3D12Debug* dbg = nullptr;
        HRESULT hd = D3D12GetDebugInterface(IID_PPV_ARGS(&dbg));
        if (SUCCEEDED(hd)) {
            dbg->EnableDebugLayer();
            // d3d_debug=2: GPU-based validation too (every resource a shader touches); 3: the same, resource states only.
            // FH3 (2026-11-06): 2 never left the loading screen; 3 made the GPU time out (device hung) during loading.
            if (dbgMode >= 2) {
                ID3D12Debug1* d1 = nullptr;
                if (SUCCEEDED(dbg->QueryInterface(IID_PPV_ARGS(&d1)))) {
                    d1->SetEnableGPUBasedValidation(TRUE);
                    d1->SetEnableSynchronizedCommandQueueValidation(TRUE);
                    d1->Release();
                    Log("d3d_debug=%d: GPU-based validation ON (%s)", dbgMode, dbgMode >= 3 ? "resource states only" : "full - extremely slow");
                }
            }
            dbg->Release();
            g_d3dDebug = true;
        }
        Log("d3d_debug=1: D3D12 debug layer %s (0x%08lx)%s", SUCCEEDED(hd) ? "ON - the game runs much slower" : "NOT available", hd,
            SUCCEEDED(hd) ? "" : " - install Windows' optional feature \"Graphics Tools\" (Settings > System > Optional features)");
    }
}

// the debug layer's errors into the log, from the game's device (once its queue is known)
void CALLBACK DxDebugMessage(D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY sev, D3D12_MESSAGE_ID id, LPCSTR text, void*)
{
    if (sev > D3D12_MESSAGE_SEVERITY_ERROR) return;   // corruption and errors only (warnings: thousands)
    // each kind (message id) at most 3 times: the game's own copy-queue error #1334 (texture streaming, every frame)
    // filled the first 100 lines on its own and hid everything else (2026-11-06)
    static volatile LONG ids[128], counts[128], n;
    int slot = -1;
    for (int i = 0; i < 128 && slot < 0; i++) {
        LONG cur = ids[i];
        if (cur == LONG(id) + 1) slot = i;
        else if (!cur && !InterlockedCompareExchange(&ids[i], LONG(id) + 1, 0)) slot = i;
        else if (ids[i] == LONG(id) + 1) slot = i;
    }
    if (slot >= 0 && InterlockedIncrement(&counts[slot]) > 8) return;
    if (InterlockedIncrement(&n) > 400) return;
    Log("D3D12 %s #%d: %s", sev == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : "ERROR", int(id), text ? text : "");
}

// Windows 10 (GitHub #27): no ID3D12InfoQueue1 (message callback) there - the debug layer's messages stay in its
// queue, and are read back when one of the mod's lists fails to close (GhDebugDump)
ID3D12InfoQueue* g_iq0;

void GhDebugDump(const char* why)
{
    ID3D12InfoQueue* iq = g_iq0;
    if (!iq) return;
    static volatile LONG dumps;
    if (InterlockedIncrement(&dumps) > 6) return;
    UINT64 n = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
    UINT64 from = n > 16 ? n - 16 : 0;
    Log("d3d_debug: the debug layer's last %llu error(s) before %s (of %llu stored):", n - from, why, n);
    for (UINT64 i = from; i < n; i++) {
        SIZE_T len = 0;
        if (FAILED(iq->GetMessage(i, nullptr, &len)) || !len) continue;
        D3D12_MESSAGE* m = (D3D12_MESSAGE*)malloc(len);
        if (!m) break;
        if (SUCCEEDED(iq->GetMessage(i, m, &len)))
            Log("D3D12 %s #%d: %s", m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ? "CORRUPTION" : "ERROR", int(m->ID),
                m->pDescription ? m->pDescription : "");
        free(m);
    }
    iq->ClearStoredMessages();
}

void DxDebugAttach(ID3D12CommandQueue* q)
{
    static volatile LONG done;
    if (!g_d3dDebug || InterlockedExchange(&done, 1)) return;
    ID3D12Device* dev = nullptr;
    ID3D12InfoQueue1* iq = nullptr;
    HRESULT hr = q->GetDevice(IID_PPV_ARGS(&dev));
    if (SUCCEEDED(hr)) hr = dev->QueryInterface(IID_PPV_ARGS(&iq));
    DWORD cookie = 0;
    if (SUCCEEDED(hr)) hr = iq->RegisterMessageCallback(DxDebugMessage, D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
    Log("d3d_debug: the debug layer's errors into this log: 0x%08lx", hr);
    if (FAILED(hr) && dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&g_iq0)))) {   // Windows 10: no callback
        D3D12_MESSAGE_SEVERITY sevs[] = {D3D12_MESSAGE_SEVERITY_CORRUPTION, D3D12_MESSAGE_SEVERITY_ERROR};
        D3D12_MESSAGE_ID deny[] = {D3D12_MESSAGE_ID(1334)};   // the game's own copy-queue error, every frame (see DxDebugMessage)
        D3D12_INFO_QUEUE_FILTER flt{};
        flt.AllowList.NumSeverities = 2, flt.AllowList.pSeverityList = sevs;
        flt.DenyList.NumIDs = 1, flt.DenyList.pIDList = deny;
        HRESULT hf = g_iq0->AddStorageFilterEntries(&flt);
        g_iq0->SetMessageCountLimit(4096);
        Log("d3d_debug: no message callback on this Windows - the debug layer's errors are read back when one of the mod's "
            "lists fails (filter 0x%08lx)", hf);
    }
    if (g_d3dDebugMode >= 3 && dev) {
        ID3D12DebugDevice1* dd = nullptr;
        HRESULT hp = dev->QueryInterface(IID_PPV_ARGS(&dd));
        if (SUCCEEDED(hp)) {
            D3D12_DEBUG_DEVICE_GPU_BASED_VALIDATION_SETTINGS gs{};
            gs.MaxMessagesPerCommandList = 10;
            gs.DefaultShaderPatchMode = D3D12_GPU_BASED_VALIDATION_SHADER_PATCH_MODE_STATE_TRACKING_ONLY;
            hp = dd->SetDebugParameter(D3D12_DEBUG_DEVICE_PARAMETER_GPU_BASED_VALIDATION_SETTINGS, &gs, sizeof(gs));
            dd->Release();
        }
        Log("d3d_debug=3: GPU-based validation set to resource states only: 0x%08lx", hp);
    }
    if (iq) iq->Release();   // (the registration stays with the device)
    if (dev) dev->Release();
}

const char* DredOp(D3D12_AUTO_BREADCRUMB_OP op)
{
    static const char* n[] = {"SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced",
        "ExecuteIndirect", "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles",
        "ResolveSubresource", "ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView",
        "ResourceBarrier", "ExecuteBundle", "Present", "ResolveQueryData", "BeginSubmission", "EndSubmission",
        "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUint", "AtomicCopyBufferUint64", "ResolveSubresourceRegion",
        "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession", "DecodeFrame2", "ProcessFrames1",
        "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
        "CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand",
        "EstimateMotion", "ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand",
        "ExecuteExtensionCommand", "DispatchMesh"};
    return unsigned(op) < sizeof(n) / sizeof(*n) ? n[op] : "?";
}

// what DRED saw: the lists stopped part way (the suspects, in full), then a count of those that never started, then
// the page fault. The names come from SetName: wide, or narrow from SetPrivateData. False = nothing yet; final = say so.
bool DxDredLists(ID3D12Device* dev, ID3D12CommandQueue* q, bool final)
{
    ID3D12DeviceRemovedExtendedData* dred = nullptr;
    HRESULT qi = dev->QueryInterface(IID_PPV_ARGS(&dred));
    if (FAILED(qi)) {
        if (final) Log("  DRED: not on this device (0x%08lx)", qi);
        return false;
    }
    auto nameOf = [](const wchar_t* w, const char* a, wchar_t (&out)[64]) {
        out[0] = 0;
        if (w) wcsncpy_s(out, w, _TRUNCATE);
        else if (a) MultiByteToWideChar(CP_ACP, 0, a, -1, out, 63);
        return out;
    };
    wchar_t ln[64], qn[64];
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT bo{};
    HRESULT hb = dred->GetAutoBreadcrumbsOutput(&bo);
    bool got = SUCCEEDED(hb) && bo.pHeadAutoBreadcrumbNode;
    if (!got && !final) {
        dred->Release();
        return false;
    }
    if (got) {
        int nodes = 0, shown = 0, waiting = 0, waitingOurs = 0;
        for (auto* nd = bo.pHeadAutoBreadcrumbNode; nd && nodes < 2000; nd = nd->pNext, nodes++) {
            UINT32 last = nd->pLastBreadcrumbValue ? *nd->pLastBreadcrumbValue : 0;
            if (last >= nd->BreadcrumbCount) continue;   // finished: not what went wrong
            nameOf(nd->pCommandListDebugNameW, nd->pCommandListDebugNameA, ln);
            nameOf(nd->pCommandQueueDebugNameW, nd->pCommandQueueDebugNameA, qn);
            if (last == 0) {
                waiting++;
                if (!wcsncmp(ln, L"GrayHorizon", 11)) waitingOurs++;
                continue;
            }
            if (++shown > 12) continue;
            Log("  unfinished command list %p \"%ls\" on queue %p%s \"%ls\": %u of %u operations done - %s", nd->pCommandList, ln,
                nd->pCommandQueue, nd->pCommandQueue == q ? " (the game's)" : "", qn, last, nd->BreadcrumbCount,
                !wcsncmp(ln, L"GrayHorizon", 11) ? "THE MOD'S list" : "the game's list");
            for (UINT32 i = last >= 4 ? last - 4 : 0; i < nd->BreadcrumbCount && i < last + 3; i++)
                Log("    %s %u: %s", i == last ? ">>" : "  ", i, DredOp(nd->pCommandHistory[i]));
        }
        Log("  DRED: %d list(s) tracked, %d stopped part way, %d never started (%d of them the mod's)", nodes, shown, waiting, waitingOurs);
    } else {
        if (SUCCEEDED(hb)) Log("  DRED: on, no command list recorded as unfinished (crash_test=4 ends like this: nothing was running on the GPU)");
        else Log("  DRED: off, 0x%08lx ([debug] dred=1 in the ini, it has to be on before the game makes its device)", hb);
    }
    D3D12_DRED_PAGE_FAULT_OUTPUT pf{};
    if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&pf)) && pf.PageFaultVA) {
        Log("  DRED page fault at GPU address 0x%llx", pf.PageFaultVA);
        int n = 0;
        for (auto* a = pf.pHeadExistingAllocationNode; a && n < 8; a = a->pNext, n++)
            Log("    there now: \"%ls\" (type %d)", nameOf(a->ObjectNameW, a->ObjectNameA, ln), int(a->AllocationType));
        n = 0;
        for (auto* a = pf.pHeadRecentFreedAllocationNode; a && n < 8; a = a->pNext, n++)
            Log("    freed there recently: \"%ls\" (type %d)", nameOf(a->ObjectNameW, a->ObjectNameA, ln), int(a->AllocationType));
    }
    dred->Release();
    return got;
}

void DxDredReport(const char* why)
{
    static volatile LONG said;
    ID3D12CommandQueue* q = g_gameQueue;
    ID3D12Device* dev = nullptr;
    if (!q || FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    HRESULT reason = dev->GetDeviceRemovedReason();
    if (reason == S_OK) {
        if (InterlockedIncrement(&said) <= 2)
            Log("DRED (%s): the device was NOT removed - a graphics call failed on its own arguments (the D3D12 debug layer "
                "would name it: Windows' optional feature \"Graphics Tools\", then d3d_debug=1)", why);
        dev->Release();
        return;
    }
    if (InterlockedIncrement(&said) > 1) {
        dev->Release();
        return;
    }
    Log("DRED (%s): DEVICE REMOVED, reason 0x%08lx", why, reason);
    GhDebugDump("the device was removed");
    DxDredLists(dev, q, true);
    dev->Release();
}

// crash_test=4 (ghcrash.inc): the device removed on purpose. Never make this a real GPU fault: a copy from a freed buffer
// (crash_test=5, 2026-10-31) took GrayHorizon's whole PC down with a bugcheck 0x139, kernel side, within seconds.
void DxRemoveDeviceTest()
{
    ID3D12CommandQueue* q = g_gameQueue;
    ID3D12Device5* dev = nullptr;
    if (!q || FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) {
        Log("crash log: crash_test=4 - no game device yet (raise crash_test_delay)");
        return;
    }
    dev->RemoveDevice();
    dev->Release();
}

// ---- GitHub #27 (2026-11-26): which submit removed the device -------------------------------------------------------
// A tester's FH3 (RTX 2080 SUPER, WMR via SteamVR, FSR, foveated) lost the device on the first stereo pair with reason
// DXGI_ERROR_INVALID_CALL and DRED showing nothing on the GPU: D3D12 itself removed it over an invalid call recorded in
// a command list (one closed with errors and executed anyway). These say whose list it was.
namespace {
volatile LONG g_devCheckLeft;              // presents left in the armed window
const char* volatile g_devLastOk;          // the last place the device was checked and fine
LONG g_devLastOkN;
volatile LONG g_devChecks, g_devFound;
LONG g_devChecksAtArm;                     // g_devChecks when the window opened (the "off again" line counts this spell)
ID3D12Device* g_devChk;                    // the game's device (kept)
const char* g_descSeen[24];                // GhDescOnce: names already described
volatile LONG g_descCount;
}

bool GhResetList(ID3D12CommandAllocator* a, ID3D12GraphicsCommandList* l, ID3D12PipelineState* pso, const char* what)
{
    HRESULT ha = a->Reset();
    HRESULT hl = l->Reset(a, pso);
    if (SUCCEEDED(ha) && SUCCEEDED(hl)) return true;
    static volatile LONG said;
    if (InterlockedIncrement(&said) <= 20)
        Log("list check: \"%s\" - Reset failed: allocator 0x%08lx, list 0x%08lx (a list left closed fails every Close after it)",
            what, ha, hl);
    return false;
}

bool GhCloseList(ID3D12GraphicsCommandList* l, const char* what)
{
    HRESULT hr = l->Close();
    if (SUCCEEDED(hr)) {
        if (g_iq0 && g_iq0->GetNumStoredMessagesAllowedByRetrievalFilter() > 2000) g_iq0->ClearStoredMessages();   // keep it recent
        return true;
    }
    static volatile LONG said;
    if (InterlockedIncrement(&said) <= 20) {
        Log("list check: the mod's command list \"%s\" closed with error 0x%08lx - NOT sent to the GPU (sending a list with "
            "errors makes D3D12 remove the device: GitHub #27)", what, hr);
        GhDebugDump("this list check");
    }
    return false;
}

void GhDevCheckArm()
{
    if (InterlockedExchange(&g_devCheckLeft, 600) <= 0) {
        g_devChecksAtArm = g_devChecks;
        Log("device check: on for the next 600 frames (the 3D view started) - the device is checked after each submit");
    }
}

void GhDevCheckPresent()
{
    if (g_devCheckLeft > 0 && InterlockedDecrement(&g_devCheckLeft) == 0)
        Log("device check: off again - %ld checks this time, the device was fine at every one", g_devChecks - g_devChecksAtArm);
}

void GhDevCheck(const char* where, int n, bool always)
{
    if (g_devFound || (!always && g_devCheckLeft <= 0)) return;
    if (!g_devChk) {
        ID3D12CommandQueue* q = g_gameQueue;
        ID3D12Device* d = nullptr;
        if (!q || FAILED(q->GetDevice(IID_PPV_ARGS(&d))) || !d) return;
        if (InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&g_devChk), d, nullptr)) d->Release();
    }
    InterlockedIncrement(&g_devChecks);
    HRESULT r = g_devChk->GetDeviceRemovedReason();
    if (r == S_OK) {
        g_devLastOk = where;
        g_devLastOkN = n;
        return;
    }
    if (InterlockedExchange(&g_devFound, 1)) return;
    const char* ok = g_devLastOk;
    char nb[24] = "", ob[24] = "";
    if (n >= 0) sprintf_s(nb, " (%d)", n);
    if (ok && g_devLastOkN >= 0) sprintf_s(ob, " (%ld)", g_devLastOkN);
    Log("device check: the device is REMOVED (reason 0x%08lx), first seen right after: %s%s, frame %lld; the last check "
        "with the device fine was right after: %s%s (%ld checks so far)", r, where, nb, g_totalPresents, ok ? ok : "(none yet)",
        ob, g_devChecks);
}

void GhDescOnce(const char* what, ID3D12Resource* r, bool always)
{
    if (!r || (!always && g_devCheckLeft <= 0) || g_descCount >= 24) return;
    for (LONG i = 0; i < g_descCount; i++)
        if (g_descSeen[i] == what) return;
    LONG k = InterlockedIncrement(&g_descCount) - 1;
    if (k >= 24) return;
    g_descSeen[k] = what;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    Log("image check: %s %p - %llux%u, format %d, %u mip(s), %u sample(s), array %u, flags 0x%x, dimension %d", what, (void*)r,
        d.Width, d.Height, int(d.Format), d.MipLevels, d.SampleDesc.Count, d.DepthOrArraySize, unsigned(d.Flags), int(d.Dimension));
}

namespace {

HRESULT STDMETHODCALLTYPE Hook_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    static GhStackSlot slot = {"Present", 32 * 1024, 1};
    GhCpuSample(2);   // which core the present thread runs on (ghcpu.inc)
    HRESULT hr = GhStackLow(slot) ? o_Present(sc, sync, flags) : HookBody_Present(sc, sync, flags);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) DxDredReport("Present");
    return hr;
}

// Overriding the size here (tried 5240x3456, 2026-09-23) does NOT change FH4's internal
// render resolution: it keeps rendering at its settings resolution and draws that into the
// smaller buffer -> cropped/mis-scaled eye images (looked like doubled IPD) and garbage in
// the undrawn area. The render resolution has to come from the game's own video settings.
__declspec(noinline) HRESULT STDMETHODCALLTYPE HookBody_Resize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl)
{
    Log("ResizeBuffers(%p, %u, %ux%u, fmt %d)", sc, n, w, h, (int)f);
    g_descLogged = false;
    for (auto& b : g_backBuf) b = nullptr;
    HRESULT hr = o_Resize(sc, n, w, h, f, fl);
    if (SUCCEEDED(hr)) {   // the game's GPU work is drained here: a safe point to rebuild
        DxOutputResized(w, h);
        DxHudLayerGameResized(w, h);
    }
    XrOnResizeTo(w, h);
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_Resize(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl)
{
    static GhStackSlot slot = {"ResizeBuffers", kGhStackNeed};
    if (GhStackLow(slot)) return o_Resize(sc, n, w, h, f, fl);
    return HookBody_Resize(sc, n, w, h, f, fl);
}

// ---- mip_bias: the texture LOD bias for the upscaler (2026-10-23) ----
// The game picks each texture's mip level for the size it renders at. With DLSS or FSR that is smaller than the picture
// the headset gets, so textures were a level blurrier than the upscaled picture could show - the ground and the road
// most, seen at a shallow angle (players' "blurry ground"; GrayHorizon's FH5 ground looked better at an 82-89% render scale; ported from FH5).
// The upscalers' makers recommend log2(render scale) - 1 more bias (-1.58 at 67%, -2 at 50%, -1 at 100% / DLAA).
// Only the game's own anisotropic samplers that wrap and have no bias of their own - its tiling surface textures - get
// it (mip_bias_scope=all: every anisotropic one; that took the tyre and skid marks out of the headset picture in FH5,
// 2026-10-23: they are a texture of their own that clamps at its edges), as they are created: samplers for
// descriptor heaps (CreateSampler) and the static samplers in its root signatures (CreateRootSignature). Post-processing,
// shadow and comparison samplers, the mod's own and the upscalers' are left alone. gh3vr.ini mip_bias: auto (that
// formula, with an upscaler on), off, or a number (that bias, with or without an upscaler). The game makes most samplers
// at load, so a change applies from the next start.
constexpr int SLOT_CREATEROOTSIG = 16, SLOT_CREATESAMPLER = 22;
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateRootSig)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
typedef void(STDMETHODCALLTYPE* PFN_CreateSampler)(ID3D12Device*, const D3D12_SAMPLER_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
PFN_CreateRootSig o_CreateRootSig;
PFN_CreateSampler o_CreateSampler;
int g_mipMode = 1;           // 0 off, 1 auto, 2 the fixed g_mipFixed
bool g_mipAll;               // mip_bias_scope=all: every anisotropic sampler, not only the ones that wrap
// each distinct anisotropic sampler the game makes, for the log (MipBiasReport writes the new ones)
struct MipKind { D3D12_FILTER f; D3D12_TEXTURE_ADDRESS_MODE u, v, w; UINT aniso; float bias, minLod, maxLod; LONG n; bool biased, logged; };
MipKind g_mipKinds[48];
int g_mipKindN;
SRWLOCK g_mipLock = SRWLOCK_INIT;
void MipKindSeen(D3D12_FILTER f, D3D12_TEXTURE_ADDRESS_MODE u, D3D12_TEXTURE_ADDRESS_MODE v, D3D12_TEXTURE_ADDRESS_MODE w, UINT an,
                 float bias, float mn, float mx, bool biased)
{
    AcquireSRWLockExclusive(&g_mipLock);
    int i = 0;
    for (; i < g_mipKindN; i++) {
        const MipKind& k = g_mipKinds[i];
        if (k.f == f && k.u == u && k.v == v && k.w == w && k.aniso == an && k.bias == bias && k.minLod == mn && k.maxLod == mx) break;
    }
    if (i < g_mipKindN) g_mipKinds[i].n++;
    else if (g_mipKindN < 48) g_mipKinds[g_mipKindN++] = {f, u, v, w, an, bias, mn, mx, 1, biased, false};
    ReleaseSRWLockExclusive(&g_mipLock);
}
float g_mipFixed;
uintptr_t g_exeLo, g_exeHi;  // the game's exe: only its own calls are changed
volatile LONG g_smpAll, g_smpAniso, g_smpBiased, g_smpEarly, g_rsAll, g_rsStatic, g_rsBiased, g_rsUnread, g_rsFail;
float g_mipLogged = 99.f;

// the bias to add now (0 = none)
float MipBiasNow()
{
    if (g_mipMode == 2) return g_mipFixed;
    if (g_mipMode == 0 || !g_dlssOn) return 0.f;
    float s = g_dl.scale;
    if (s <= 0.f || s > 1.f) return 0.f;
    return log2f(s) - 1.f;
}
bool FromGame(void* ra) { return uintptr_t(ra) >= g_exeLo && uintptr_t(ra) < g_exeHi; }
// the game's surface textures: anisotropic, the standard reduction (not shadow comparison / min / max), with mips
bool MipAniso(D3D12_FILTER f, float minLod, float maxLod)
{
    return (f & D3D12_ANISOTROPIC_FILTERING_BIT) && ((unsigned(f) >> D3D12_FILTER_REDUCTION_TYPE_SHIFT) & 3) == 0 && maxLod > minLod;
}
bool MipWraps(D3D12_TEXTURE_ADDRESS_MODE a) { return a == D3D12_TEXTURE_ADDRESS_MODE_WRAP || a == D3D12_TEXTURE_ADDRESS_MODE_MIRROR; }
// ...and of those, the tiling ones: they wrap across the surface and the game gave them no bias of its own
bool MipBiasFor(D3D12_FILTER f, D3D12_TEXTURE_ADDRESS_MODE u, D3D12_TEXTURE_ADDRESS_MODE v, float bias, float minLod, float maxLod)
{
    return MipAniso(f, minLod, maxLod) && (g_mipAll || (MipWraps(u) && MipWraps(v) && bias == 0.f));
}
float MipAdd(float b, float add) { return (std::min)((std::max)(b + add, -16.f), 15.99f); }

void STDMETHODCALLTYPE Hook_CreateSampler(ID3D12Device* d, const D3D12_SAMPLER_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    if (!desc || !FromGame(_ReturnAddress())) return o_CreateSampler(d, desc, h);
    InterlockedIncrement(&g_smpAll);
    if (!MipAniso(desc->Filter, desc->MinLOD, desc->MaxLOD)) return o_CreateSampler(d, desc, h);
    InterlockedIncrement(&g_smpAniso);
    bool want = MipBiasFor(desc->Filter, desc->AddressU, desc->AddressV, desc->MipLODBias, desc->MinLOD, desc->MaxLOD);
    float add = want ? MipBiasNow() : 0.f;
    MipKindSeen(desc->Filter, desc->AddressU, desc->AddressV, desc->AddressW, desc->MaxAnisotropy, desc->MipLODBias, desc->MinLOD,
                desc->MaxLOD, add != 0.f);
    if (add == 0.f) {
        if (g_mipMode == 1 && !g_dlssOn) InterlockedIncrement(&g_smpEarly);
        return o_CreateSampler(d, desc, h);
    }
    D3D12_SAMPLER_DESC c = *desc;
    c.MipLODBias = MipAdd(c.MipLODBias, add);
    InterlockedIncrement(&g_smpBiased);
    o_CreateSampler(d, &c, h);
}

// a root signature's static samplers, biased: a new serialized blob in *out (false = the game's own is used)
__declspec(noinline) bool RootSigBiased(const void* blob, SIZE_T size, float add, ID3DBlob** out)
{
    ID3D12VersionedRootSignatureDeserializer* ds = nullptr;
    if (FAILED(D3D12CreateVersionedRootSignatureDeserializer(blob, size, IID_PPV_ARGS(&ds)))) {
        InterlockedIncrement(&g_rsUnread);
        return false;
    }
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC* v = ds->GetUnconvertedRootSignatureDesc();
    bool done = false;
    if (v) {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC c = *v;
        UINT n = 0, hit = 0;
        std::vector<D3D12_STATIC_SAMPLER_DESC> s0;
        std::vector<D3D12_STATIC_SAMPLER_DESC1> s2;
        if (v->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 || v->Version == D3D_ROOT_SIGNATURE_VERSION_1_1) {
            const D3D12_STATIC_SAMPLER_DESC* p = v->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? v->Desc_1_0.pStaticSamplers : v->Desc_1_1.pStaticSamplers;
            n = v->Version == D3D_ROOT_SIGNATURE_VERSION_1_0 ? v->Desc_1_0.NumStaticSamplers : v->Desc_1_1.NumStaticSamplers;
            s0.assign(p, p + n);
            for (auto& x : s0)
                if (MipBiasFor(x.Filter, x.AddressU, x.AddressV, x.MipLODBias, x.MinLOD, x.MaxLOD)) x.MipLODBias = MipAdd(x.MipLODBias, add), hit++;
            if (v->Version == D3D_ROOT_SIGNATURE_VERSION_1_0) c.Desc_1_0.pStaticSamplers = s0.data();
            else c.Desc_1_1.pStaticSamplers = s0.data();
        } else if (v->Version == D3D_ROOT_SIGNATURE_VERSION_1_2) {
            n = v->Desc_1_2.NumStaticSamplers;
            s2.assign(v->Desc_1_2.pStaticSamplers, v->Desc_1_2.pStaticSamplers + n);
            for (auto& x : s2)
                if (MipBiasFor(x.Filter, x.AddressU, x.AddressV, x.MipLODBias, x.MinLOD, x.MaxLOD)) x.MipLODBias = MipAdd(x.MipLODBias, add), hit++;
            c.Desc_1_2.pStaticSamplers = s2.data();
        }
        InterlockedAdd(&g_rsStatic, LONG(n));
        if (hit) {
            ID3DBlob* err = nullptr;
            if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&c, out, &err)) && *out) {
                InterlockedAdd(&g_rsBiased, LONG(hit));
                done = true;
            } else {
                InterlockedIncrement(&g_rsFail);
            }
            if (err) err->Release();
        }
    }
    ds->Release();
    return done;
}

HRESULT STDMETHODCALLTYPE Hook_CreateRootSig(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out)
{
    if (!blob || !FromGame(_ReturnAddress())) return o_CreateRootSig(d, node, blob, size, riid, out);
    InterlockedIncrement(&g_rsAll);
    float add = MipBiasNow();
    static GhStackSlot slot = {"CreateRootSignature", kGhStackNeed};
    if (add == 0.f || GhStackLow(slot)) return o_CreateRootSig(d, node, blob, size, riid, out);
    ID3DBlob* nb = nullptr;
    if (!RootSigBiased(blob, size, add, &nb)) return o_CreateRootSig(d, node, blob, size, riid, out);
    HRESULT hr = o_CreateRootSig(d, node, nb->GetBufferPointer(), nb->GetBufferSize(), riid, out);
    nb->Release();
    if (FAILED(hr)) {   // (never seen: the game's own blob then, as if the mod were not there)
        InterlockedIncrement(&g_rsFail);
        return o_CreateRootSig(d, node, blob, size, riid, out);
    }
    return hr;
}

// every report: what the samplers got (a line only when something changed)
void MipBiasReport()
{
    if (!o_CreateSampler) return;
    {   // the distinct anisotropic samplers not logged yet (address 1 wrap, 2 mirror, 3 clamp, 4 border, 5 mirror once)
        AcquireSRWLockExclusive(&g_mipLock);
        for (int i = 0; i < g_mipKindN; i++) {
            MipKind& k = g_mipKinds[i];
            if (k.logged) continue;
            k.logged = true;
            char lod[40];   // (the game leaves most unlimited: -FLT_MAX to FLT_MAX)
            if (k.minLod <= 0.f && k.maxLod >= 1000.f) strcpy_s(lod, "all mips");
            else snprintf(lod, sizeof lod, "mips %.1f-%.1f", k.minLod, k.maxLod);
            Log("mip bias: sampler kind %d: filter 0x%x, address %d/%d/%d, anisotropy %u, its own bias %.2f, %s, %ld made - %s", i,
                unsigned(k.f), int(k.u), int(k.v), int(k.w), k.aniso, k.bias, lod, k.n, k.biased ? "BIASED" : "left alone");
        }
        ReleaseSRWLockExclusive(&g_mipLock);
    }
    static LONG seen[9];
    LONG now[9] = {g_smpAll, g_smpAniso, g_smpBiased, g_smpEarly, g_rsAll, g_rsStatic, g_rsBiased, g_rsUnread, g_rsFail};
    float b = MipBiasNow();
    if (!memcmp(now, seen, sizeof(now)) && b == g_mipLogged) return;
    memcpy(seen, now, sizeof(now));
    g_mipLogged = b;
    Log("mip bias %+.2f (%s): game samplers %ld, anisotropic %ld, biased %ld%s; root signatures %ld with %ld static samplers, %ld biased"
        "%s%s", b, g_mipMode == 0 ? "mip_bias=off" : g_mipMode == 2 ? "mip_bias fixed" : g_dlssOn ? "auto: log2(render scale) - 1" : "auto: no upscaler",
        now[0], now[1], now[2], now[3] ? " (some made before the upscaler was known)" : "", now[4], now[5], now[6],
        now[7] ? " - some not readable" : "", now[8] ? " - some FAILED to rebuild (the game's own used)" : "");
}

// Swap one shared vtable slot (lives in a system DLL's read-only data).
template <typename T>
bool PatchSlot(void* obj, int slot, void* hook, T* orig)
{
    auto** vt = *reinterpret_cast<void***>(obj);
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = reinterpret_cast<T>(vt[slot]);
    InterlockedExchangePointer(&vt[slot], hook);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

// FH3 (11-13): users report FH4's too-bright cabin. The outside meter always on as in FH4, but at offset 0 and
// FH3's own K (its scene image units differ); no entry hold, no roofed-car boost (both backfired 11-06).
#define GH_EXPO_OFFQ 0
#define GH_EXPO_SMOOTH 1.5f   // (2026-12-13, from FH4's exposure study) the meter's target averaged over ~1.5 s first
#define GH_EXPO_BIAS   // (11-13: the car's AeExposureBias - the R8 -2 stops - taken into account)
#define GH_EXPO_UNPIN   // (11-13: past FH3's limits, both ways by default; hidden ini expo_unpin 0/1/2)
#define GH_EXPO_OFFQ_INI   // (hidden gh3vr.ini expo_offset, quarter stops)
#define GH_EXPO_STRENGTH 0   // (11-13 GrayHorizon: 'perfect' - the game's own exposure, carried past its limits (GH_EXPO_UNPIN) with the car's bias)
#define GH_EXPO_METER_K -6.6f
#define GH_EXPO_METER_KW L"-6.6"
#include "ghdepthclamp.inc"   // depth_clamp: graphics PSOs without depth clip (2026-11-17)
#include "ghexpo_dx.inc"   // outside meter (issue #11)

}   // namespace

// Present / ResizeBuffers / ExecuteCommandLists go in after the Steam overlay's hooks (InstallDxHooksLate). The overlay
// (gameoverlayrenderer64.dll, loaded into FH4 from Steam even with the overlay off) hooks Present twice: dxgi's own
// function when it starts, then whatever the swapchain vtable points to when the game makes its swapchain. With ours
// already in the vtable it patched our Hook_Present too, and both of its entries call one "original": ours. Ours
// called dxgi, dxgi jumped to the overlay, the overlay called ours... until the 1 MB stack was gone (GitHub issue #3,
// Discord 2026-10-20, both crash dumps; FH5 has waited for the overlay since 2026-10-02).
void** g_scVt;      // the shared IDXGISwapChain / ID3D12CommandQueue vtables (from the dummies)
void** g_queueVt;

// ---- live render size (FH3 port of FH4's, 2026-12-04) ------------------------------------------------------------------
// FH3 1.0.125.3 has FH4's CRenderThread (found in a memory image, FH3VR/images): RequestMode at vtable +0x168 (exe+0x1E00B70)
// stores width / height / refresh at +0x320 / +0x324 / +0x328 and sets the pending flag +0x31e (FH4: +0x2c0.. / +0x2be, and a
// fullscreen byte FH3 does not have); the per-frame update (vtable +0x1f8, exe+0x1E0FC70) compares the render device
// ([rt+0x30]) with the size the settings ask for (device +0x2c4 / +0x2c8, used while +0x2c0 is set - FH4 +0x260..) and asks
// for that size itself. The object is found on the heap by its vtable (CRenderThread exe+0x5116BA0 or RenderThread11
// exe+0x5465D90), nothing is hooked; the slot is checked before it is called.
constexpr uintptr_t kRtVt[2] = {0x5116BA0, 0x5465D90};
constexpr uintptr_t kRtRequestRva = 0x1E00B70;
constexpr size_t kRtSlotReq = 0x168, kRtPending = 0x31e, kRtRefresh = 0x328, kDevSizeOn = 0x2c0, kDevSize = 0x2c4;
void* volatile g_rtObj;   // FH3's render thread (found by its vtable)
static uintptr_t RtExe() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }
static bool RtLooksRight(uintptr_t obj)
{
    __try {
        uintptr_t vt = *reinterpret_cast<uintptr_t*>(obj), exe = RtExe();
        if (vt != exe + kRtVt[0] && vt != exe + kRtVt[1]) return false;
        if (reinterpret_cast<uintptr_t*>(vt)[kRtSlotReq / 8] != exe + kRtRequestRva) return false;
        auto* dev = *reinterpret_cast<uint8_t**>(obj + 0x30);
        if (uintptr_t(dev) < 0x10000 || (uintptr_t(dev) & 7)) return false;
        UINT w = *reinterpret_cast<UINT*>(dev + kDevSize), h = *reinterpret_cast<UINT*>(dev + kDevSize + 4);
        return dev[kDevSizeOn] <= 1 && w <= 16384 && h <= 16384;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static void RtScanRegion(uintptr_t* q, size_t n, uintptr_t v0, uintptr_t v1, uintptr_t* hit, int* hits)
{
    __try {
        for (size_t i = 0; i + 0x80 < n; i++) {
            uintptr_t v = q[i];
            if (v != v0 && v != v1) continue;
            if (!RtLooksRight(uintptr_t(q + i))) continue;
            if (!*hit) *hit = uintptr_t(q + i);
            (*hits)++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
static uint8_t* RtObject()
{
    uintptr_t rt = uintptr_t(g_rtObj);
    if (rt && RtLooksRight(rt)) return reinterpret_cast<uint8_t*>(rt);
    static bool told;
    uintptr_t exe = RtExe();
    if (reinterpret_cast<uintptr_t*>(exe + kRtVt[0])[kRtSlotReq / 8] != exe + kRtRequestRva) {
        if (!told) Log("render size: this FH3 exe is not 1.0.125.3 (the render thread's RequestMode is elsewhere) - live render size off");
        told = true;
        return nullptr;
    }
    ULONGLONG t0 = GetTickCount64();
    uintptr_t hit = 0;
    int hits = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        RtScanRegion(static_cast<uintptr_t*>(mbi.BaseAddress), mbi.RegionSize / 8, exe + kRtVt[0], exe + kRtVt[1], &hit, &hits);
    }
    g_rtObj = reinterpret_cast<void*>(hit);
    if (hit) {
        auto* dev = *reinterpret_cast<uint8_t**>(hit + 0x30);
        Log("render size: render thread %p (%d found, %llu ms), device %p (settings size %s %ux%u)", (void*)hit, hits,
            GetTickCount64() - t0, (void*)dev, dev[kDevSizeOn] ? "on" : "off", *reinterpret_cast<UINT*>(dev + kDevSize),
            *reinterpret_cast<UINT*>(dev + kDevSize + 4));
    } else
        Log("render size: render thread object not found (%llu ms)", GetTickCount64() - t0);
    return reinterpret_cast<uint8_t*>(hit);
}
typedef void(__fastcall* PFN_RtRequest)(void* self, UINT w, UINT h, UINT refresh);
bool DxRequestRenderSize(UINT w, UINT h)
{
    uint8_t* rt = RtObject();
    if (!rt) {
        Log("render size: %ux%u asked for, but the game's render thread is not known", w, h);
        return false;
    }
    if (rt[kRtPending]) {
        Log("render size: a mode change is already pending - %ux%u not asked for", w, h);
        return false;
    }
    UINT refresh = *reinterpret_cast<UINT*>(rt + kRtRefresh);
    // the device keeps the size the settings ask for, and the update asks for it again every frame: it gets the new size
    // too (as FH4), as one 8-byte store, never half-written
    auto* dev = *reinterpret_cast<uint8_t**>(rt + 0x30);
    if (dev && dev[kDevSizeOn]) *reinterpret_cast<volatile UINT64*>(dev + kDevSize) = UINT64(w) | (UINT64(h) << 32);
    Log("render size: asking the game for %ux%u (now %ux%u, refresh %u%s)", w, h, g_rtW, g_rtH, refresh,
        dev && dev[kDevSizeOn] ? ", settings size changed too" : "");
    auto* vt = *reinterpret_cast<uintptr_t**>(rt);
    reinterpret_cast<PFN_RtRequest>(vt[kRtSlotReq / 8])(rt, w, h, refresh);
    return true;
}
// This process's video memory in use, MB (render size stress test): the biggest adapter's local segment.
int DxVramMB()
{
    static IDXGIAdapter3* ad;
    if (!ad) {
        IDXGIFactory1* f = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f)))) return -1;
        IDXGIAdapter1* a = nullptr;
        SIZE_T best = 0;
        for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
            DXGI_ADAPTER_DESC1 d{};
            IDXGIAdapter3* a3 = nullptr;
            if (SUCCEEDED(a->GetDesc1(&d)) && d.DedicatedVideoMemory > best && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a3)))) {
                if (ad) ad->Release();
                ad = a3, best = d.DedicatedVideoMemory;
            }
            a->Release();
        }
        f->Release();
        if (!ad) return -1;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO mi{};
    if (FAILED(ad->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &mi))) return -1;
    return int(mi.CurrentUsage >> 20);
}
// The game's current swap chain size (= its render size), as last seen at Present.
bool DxGameSize(unsigned* w, unsigned* h)
{
    *w = g_rtW, *h = g_rtH;
    return g_rtW && g_rtH;
}

bool InstallDxHooksLate()
{
    if (!g_scVt || !g_queueVt) return false;
    auto patch = [](void** vt, int slot, void* hook, auto* orig) {
        DWORD old;
        if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
        *orig = reinterpret_cast<std::remove_pointer_t<decltype(orig)>>(vt[slot]);
        InterlockedExchangePointer(&vt[slot], hook);
        VirtualProtect(&vt[slot], sizeof(void*), old, &old);
        return true;
    };
    bool ok = patch(g_scVt, SLOT_PRESENT, (void*)&Hook_Present, &o_Present) &&
              patch(g_scVt, SLOT_RESIZE, (void*)&Hook_Resize, &o_Resize) &&
              patch(g_queueVt, SLOT_EXEC, (void*)&Hook_Exec, &o_Exec);
    Log("DX hooks %s (Present %p, ResizeBuffers %p, ExecuteCommandLists %p)", ok ? "installed" : "FAILED",
        (void*)o_Present, (void*)o_Resize, (void*)o_Exec);
    return ok;
}

bool InstallDxHooks()
{
    // Refuse to run on top of ReShade's d3d12.dll proxy: both would wrap the same objects.
    wchar_t path[MAX_PATH];
    HMODULE d3d = GetModuleHandleW(L"d3d12.dll");
    if (d3d && GetModuleFileNameW(d3d, path, MAX_PATH) && !wcsstr(_wcslwr(path), L"\\system32\\")) {
        // FH3 + ReShade (ghreshade.inc): the proxy GrayHorizon Settings put there is the way in - our hooks go on its wrappers
        if (d3d == GhReShadeModule()) {
            Log("d3d12.dll is ReShade (%ls) - DX hooks on its wrappers", path);
        } else {
            Log("d3d12.dll loaded from %ls (ReShade?) - DX hooks disabled", path);
            return false;
        }
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"gh3vr_dummy";
    RegisterClassW(&wc);
    HWND hwnd = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr,
                              wc.hInstance, nullptr);

    ID3D12Device* dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* list = nullptr;
    IDXGIFactory2* fac = nullptr;
    IDXGISwapChain1* sc = nullptr;
    bool ok = false;
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = sd.Height = 64;
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        Log("dummy D3D12CreateDevice failed");
    } else if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) {
        Log("dummy CreateCommandQueue failed");
    } else if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fac)))) {
        Log("dummy CreateDXGIFactory2 failed");
    } else if (FAILED(fac->CreateSwapChainForHwnd(queue, hwnd, &sd, nullptr, nullptr, &sc))) {
        Log("dummy CreateSwapChainForHwnd failed");
    } else {
        // Present / ResizeBuffers / ExecuteCommandLists: later (InstallDxHooksLate, called by camhook's worker)
        g_scVt = *reinterpret_cast<void***>(sc);
        g_queueVt = *reinterpret_cast<void***>(queue);
        {
            void* pres = g_scVt[SLOT_PRESENT];
            HMODULE own = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(pres), &own);
            const uint8_t* b = static_cast<const uint8_t*>(pres);
            bool jump = b[0] == 0xE9 || (b[0] == 0xFF && b[1] == 0x25);
            Log("Present at launch: %p (%s), bytes %02x %02x %02x %02x %02x - %s", pres,
                own && own == GetModuleHandleW(L"dxgi.dll") ? "dxgi.dll" : "NOT dxgi.dll", b[0], b[1], b[2], b[3], b[4],
                jump ? "already hooked (the Steam overlay?)" : "untouched");
        }
        ok = true;
        // foveated rendering: render-target binds on command lists, RTV creation / copies on the device
        bool vrs = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
                   SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                    IID_PPV_ARGS(&list))) &&
                   PatchSlot(dev, SLOT_CREATERTV, (void*)&Hook_CreateRTV, &o_CreateRTV) &&
                   PatchSlot(dev, SLOT_COPYDESCSIMPLE, (void*)&Hook_CopyDescSimple, &o_CopyDescSimple) &&
                   PatchSlot(list, SLOT_OMSETRT, (void*)&Hook_OMSetRT, &o_OMSetRT);
        if (!vrs) o_OMSetRT = nullptr;
        Log("VRS hooks %s", vrs ? "installed" : "FAILED");
        if (vrs) Log("RTV map: CopyDescriptors hook %s", PatchSlot(dev, SLOT_COPYDESCM, (void*)&Hook_CopyDescM, &o_CopyDescM) ? "installed" : "FAILED");
        bool cap = vrs && PatchSlot(dev, SLOT_CREATEDSV, (void*)&Hook_CreateDSV, &o_CreateDSV) &&
                   PatchSlot(list, SLOT_CLEARDSV, (void*)&Hook_ClearDSV, &o_ClearDSV) &&
                   PatchSlot(list, SLOT_CLEARRTV, (void*)&Hook_ClearRTV, &o_ClearRTV) &&
                   PatchSlot(list, SLOT_RESOLVE, (void*)&Hook_Resolve, &o_Resolve) &&
                   PatchSlot(list, SLOT_BARRIER, (void*)&Hook_Barrier, &o_Barrier) &&
                   PatchSlot(list, SLOT_LIST_RESET, (void*)&Hook_ListReset, &o_ListReset);
        if (cap && !PatchSlot(list, SLOT_LIST_CLOSE, (void*)&Hook_ListClose, &o_ListClose)) o_ListClose = nullptr;
        if (o_ListClose) {   // the game's open lists are tracked from now on (VR start hold, OpenXR Toolkit)
            HMODULE exe = GetModuleHandleW(nullptr);
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(exe) + reinterpret_cast<IMAGE_DOS_HEADER*>(exe)->e_lfanew);
            g_xrHoldHi = uintptr_t(exe) + nt->OptionalHeader.SizeOfImage;
            g_xrHoldLo = uintptr_t(exe);
            g_xrHoldTrack = true;
        }
        if (!cap) o_ClearDSV = nullptr;   // disables captures
        Log("frame capture hooks %s", cap ? "installed" : "FAILED");
        if (vrs) {   // compute_barrier (FIX 2026-11-13, see Hook_CbDispatch) and dlss_guard
            HMODULE exe = GetModuleHandleW(nullptr);
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(exe) + reinterpret_cast<IMAGE_DOS_HEADER*>(exe)->e_lfanew);
            g_cbExeLo = uintptr_t(exe), g_cbExeHi = g_cbExeLo + nt->OptionalHeader.SizeOfImage;
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            g_computeBarrier = GetPrivateProfileIntW(L"settings", L"compute_barrier", 1, ini) != 0;
            g_dlssGuard = GetPrivateProfileIntW(L"settings", L"dlss_guard", 1, ini) != 0;
            bool cb = PatchSlot(list, SLOT_DISPATCH, (void*)&Hook_CbDispatch, &o_CbDispatch) &&
                      PatchSlot(list, SLOT_EXECINDIRECT, (void*)&Hook_CbExecInd, &o_CbExecInd);
            if (!cb) g_computeBarrier = 0, o_CbDispatch = nullptr;
            Log("config: compute_barrier=%ld (hooks %s; a UAV barrier before each of the game's compute calls - fixes the GPU-maxed lighting flicker in VR), dlss_guard=%ld",
                g_computeBarrier, cb ? "installed" : "FAILED", g_dlssGuard);
        }
        {   // the texture LOD bias (mip_bias): the game's samplers as it creates them
            wchar_t ini[MAX_PATH];
            XrSettingsPath(ini);
            wchar_t mb[16];
            GetPrivateProfileStringW(L"settings", L"mip_bias", L"auto", mb, 16, ini);
            g_mipMode = !_wcsicmp(mb, L"off") ? 0 : !_wcsicmp(mb, L"auto") || !mb[0] ? 1 : 2;
            if (g_mipMode == 2) g_mipFixed = float(_wtof(mb));
            if (g_mipMode == 2 && g_mipFixed == 0.f) g_mipMode = 0;
            wchar_t ms[16];
            GetPrivateProfileStringW(L"settings", L"mip_bias_scope", L"wrap", ms, 16, ini);
            g_mipAll = !_wcsicmp(ms, L"all");
            Log("config: mip_bias=%ls (%s)", mb, g_mipMode == 0 ? "the game's own texture sharpness" : g_mipMode == 1
                ? "with DLSS / FSR: log2(render scale) - 1 on the game's anisotropic samplers" : "that bias on the game's anisotropic samplers");
            if (g_mipMode) Log("config: mip_bias_scope=%ls (%s)", ms, g_mipAll ? "every anisotropic sampler"
                                                                  : "the ones that wrap and have no bias of their own: tiling surface textures");
        }
        if (g_mipMode) {
            HMODULE exe = GetModuleHandleW(nullptr);
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(exe) + reinterpret_cast<IMAGE_DOS_HEADER*>(exe)->e_lfanew);
            g_exeLo = uintptr_t(exe), g_exeHi = g_exeLo + nt->OptionalHeader.SizeOfImage;
            bool mb = PatchSlot(dev, SLOT_CREATESAMPLER, (void*)&Hook_CreateSampler, &o_CreateSampler) &&
                      PatchSlot(dev, SLOT_CREATEROOTSIG, (void*)&Hook_CreateRootSig, &o_CreateRootSig);
            if (!mb) o_CreateSampler = nullptr;
            Log("mip bias hooks %s", mb ? "installed" : "FAILED");
        }
        if (cap) {   // HUD layer with the upscaler: viewport / scissor of the UI list
            bool vs = PatchSlot(list, SLOT_RSVIEWPORTS, (void*)&Hook_RSViewports, &o_RSViewports) &&
                      PatchSlot(list, SLOT_RSSCISSORS, (void*)&Hook_RSScissors, &o_RSScissors);
            Log("viewport / scissor hooks %s", vs ? "installed" : "FAILED");
        }
        if (vrs) ExpoInstall(dev, list);   // outside meter (issue #11)
    }
    if (list) list->Release();
    if (alloc) alloc->Release();
    // The vtables stay patched after the dummies are released: they are shared per class.
    if (sc) sc->Release();
    if (fac) fac->Release();
    if (queue) queue->Release();
    if (dev) dev->Release();
    DestroyWindow(hwnd);
    return ok;
}

ULONGLONG LastPresentMs() { return g_lastPresentMs; }
void DxSkyEarly() { SkyEarlyInstall(); }   // camhook's worker, at once (the compute PSO hook before the game's device)
bool DxDepthClamp() { return g_dcOn; }            // camhook: the near plane can stay the game's own
// load timing (ghexpo_dx.inc LdTimer): at each UI scene change, the PSOs made so far and the time spent making them
// Shader cache check (2026-12-11, a player's FH3: ~7300 shaders at ~17 ms each on every launch = 2 minutes more loading,
// against ~0.15 ms each on a PC whose driver cache keeps them). The NVIDIA driver keeps FH3's compiled shaders in the
// package's AC folder (*.dxcache, beside LocalState): their sizes and dates at the first load line and again at the
// first drive show whether that cache is kept (and grows) or is missing / cleared / switched off.
static void ShaderCacheReport(const char* when, long psos, double inside)
{
    wchar_t dir[MAX_PATH];
    XrDataDir(dir);
    wchar_t* sl = wcsrchr(dir, L'\\');
    if (!sl || _wcsicmp(sl, L"\\LocalState")) {
        Log("shader cache (%s): not in a package folder - not checked", when);
        return;
    }
    // (*.dxcache*: the driver's files are SQLite with -wal / -shm beside them; 2026-12-12 a player: the NVIDIA one, named
    // with _VEN_10DE, was 0.0 MB while the D3D one beside it was 163 MB - the driver's own cache never filled)
    wcscpy_s(sl + 1, MAX_PATH - (sl + 1 - dir), L"AC\\*.dxcache*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(dir, &fd);
    int n = 0;
    ULONGLONG total = 0;
    std::string list;
    bool nvSmall = false, nvSeen = false;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            ULONGLONG sz = (ULONGLONG(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            total += sz, n++;
            size_t ln = wcslen(fd.cFileName);
            if (wcsstr(fd.cFileName, L"_VEN_10DE") && ln > 8 && !_wcsicmp(fd.cFileName + ln - 8, L".dxcache") && sz > 8 * 1048576ull) nvSeen = true;
            else if (wcsstr(fd.cFileName, L"_VEN_10DE") && ln > 8 && !_wcsicmp(fd.cFileName + ln - 8, L".dxcache") && !nvSeen) nvSmall = true;
            FILETIME lt;
            SYSTEMTIME st;
            FileTimeToLocalFileTime(&fd.ftLastWriteTime, &lt);
            FileTimeToSystemTime(&lt, &st);
            char b[160];
            const wchar_t* tail = ln > 4 && fd.cFileName[ln - 4] == L'-' ? fd.cFileName + ln - 4 : L"";
            sprintf_s(b, "%s%.8ls..%ls %.1f MB (%04u-%02u-%02u %02u:%02u)", list.empty() ? "" : ", ", fd.cFileName, tail,
                      double(sz) / 1048576.0, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
            list += b;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    if (!n)
        Log("shader cache (%s): no driver shader cache files for FH3 (AC\\*.dxcache) - every start compiles the game's "
            "shaders anew (NVIDIA Control Panel: Shader Cache Size set to Disabled? a cleaner removing them?)", when);
    else
        Log("shader cache (%s): %d file(s), %.0f MB: %s", when, n, double(total) / 1048576.0, list.c_str());
    if (n && nvSmall && !nvSeen && psos >= 1000 && inside * 1000.0 / double(psos) > 3.0)   // (only after a slow load: a fresh cache starts empty)
        Log("shader cache (%s): the NVIDIA driver's own cache file (_VEN_10DE...dxcache) is nearly empty - its compiled shaders are "
            "not being kept. Close the game and delete the files in the package's AC folder; the driver makes them again", when);
    if (psos >= 1000) {
        double perPso = inside * 1000.0 / double(psos);
        Log("shader cache (%s): %ld PSOs made, %.2f ms each%s", when, psos, perPso,
            perPso > 3.0 ? " - SLOW: most were compiled anew, not taken from the driver's cache (a fast start takes well under 1 ms each)"
                         : " - from the driver's cache (fast)");
    }
}
// cache_test (gh3vr.ini [debug] cache_test=1, for the test script, 2026-12-12): does the NVIDIA driver keep FH3's compiled
// shaders with this session's settings? A player's PC (since 1.6): the driver's cache file never grows. The script deletes the
// cache, sets a combination of switches and starts FH3; this measures the driver's files (*_VEN_10DE*, journal included) while
// the shaders compile, and after 2500 shaders or 150 s writes one
// line to gh3vr_cachetest.txt in the data folder ([debug] cache_test_label names the run). The script then closes FH3.
static ULONGLONG NvCacheBytes(int* files)
{
    wchar_t dir[MAX_PATH];
    XrDataDir(dir);
    wchar_t* sl = wcsrchr(dir, L'\\');
    *files = 0;
    if (!sl) return 0;
    wcscpy_s(sl + 1, MAX_PATH - (sl + 1 - dir), L"AC\\*_VEN_10DE*");
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(dir, &fd);
    ULONGLONG total = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        total += (ULONGLONG(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        (*files)++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return total;
}
LONG CamCoreActive();   // camhook: FH3's window is the active one (1)
static DWORD WINAPI CacheTestThread(void*)
{
    wchar_t ini[MAX_PATH], label[128];
    XrSettingsPath(ini);
    GetPrivateProfileStringW(L"debug", L"cache_test_label", L"(no label)", label, 128, ini);
    int f0 = 0;
    ULONGLONG b0 = NvCacheBytes(&f0), t0 = GetTickCount64();
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    Log("cache test '%ls': started - NVIDIA cache %.2f MB in %d file(s)", label, double(b0) / 1048576.0, f0);
    for (;;) {
        Sleep(500);
        ULONGLONG now = GetTickCount64();
        long psos = g_ldGfx + g_ldCs;
        if (psos < 2500 && now - t0 < 150000) continue;
        Sleep(3000);   // (the driver's last writes)
        int f1 = 0;
        ULONGLONG b1 = NvCacheBytes(&f1);
        double grew = (double(b1) - double(b0)) / 1048576.0, inside = double(g_ldTicks) / double(fq.QuadPart);
        double per = psos ? inside * 1000.0 / double(psos) : 0.0;
        const char* verdict = grew >= 2.0 ? "SAVES shaders" : "does NOT save shaders";
        char line[512];
        sprintf_s(line, "%ls: %s - NVIDIA cache grew %.2f MB (%.2f -> %.2f MB, %d files), %ld shaders at %.2f ms each, %.0f s\r\n",
                  label, verdict, grew, double(b0) / 1048576.0, double(b1) / 1048576.0, f1, psos, per, double(now - t0) / 1000.0);
        Log("cache test %s", line);
        wchar_t out[MAX_PATH];
        XrDataFile(out, L"gh3vr_cachetest.txt");
        HANDLE h = CreateFileW(out, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            DWORD w;
            WriteFile(h, line, DWORD(strlen(line)), &w, nullptr);
            CloseHandle(h);
        }
        return 0;
    }
}
void DxLoadReport(const char* scene)
{
    LARGE_INTEGER fq, now;
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&now);
    double since = -1.0;   // seconds since FH3's process started
    FILETIME cr, ex, ke, us, nowFt;
    if (GetProcessTimes(GetCurrentProcess(), &cr, &ex, &ke, &us)) {
        GetSystemTimeAsFileTime(&nowFt);
        ULONGLONG c = (ULONGLONG(cr.dwHighDateTime) << 32) | cr.dwLowDateTime, n = (ULONGLONG(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
        if (n > c) since = double(n - c) / 1e7;
    }
    double inside = double(g_ldTicks) / double(fq.QuadPart);
    double span = g_ldFirst && g_ldLast > g_ldFirst ? double(g_ldLast - g_ldFirst) / double(fq.QuadPart) : 0.0;
    double lastAgo = g_ldLast ? double(now.QuadPart - g_ldLast) / double(fq.QuadPart) : -1.0;
    Log("load: at '%s' %.1f s since FH3 started; PSOs so far: %ld graphics, %ld compute, %ld from the game's library (%ld refused); "
        "%.2f s inside those calls (summed over threads), first to last %.1f s, last %.1f s ago; depth clamp %s",
        scene, since, g_ldGfx, g_ldCs, g_ldLib, g_dcLibFail, inside, span, lastAgo, g_dcOn ? "ON" : "off");
    PsoCacheReport();
    static bool first = true, drove;
    if (first) first = false, ShaderCacheReport("start", 0, 0.0);
    static bool ct;
    if (!ct) {
        ct = true;
        wchar_t cini[MAX_PATH];
        XrSettingsPath(cini);
        if (GetPrivateProfileIntW(L"debug", L"cache_test", 0, cini)) CloseHandle(CreateThread(nullptr, 0, CacheTestThread, nullptr, 0, nullptr));
    }
    if (!drove && !strcmp(scene, "Hud")) drove = true, ShaderCacheReport("first drive", g_ldGfx + g_ldCs, inside);
}
void DxExpoFrame(bool cut) { if (g_xpOn) ExpoFrame(cut); }   // each 3D frame (xrhook)
long long TotalPresents() { return g_totalPresents; }

void ReportDx()
{
    MipBiasReport();
    ExpoReport();
    {
        // other_cars: re-read here, so it can be changed while the game runs
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        LONG oc = GetPrivateProfileIntW(L"settings", L"other_cars", 1, ini) != 0;
        if (oc != g_ocOn) Log("other cars' motion vectors: %s (other_cars)", oc ? "on" : "off");
        g_ocOn = oc;
        bool hl = GetPrivateProfileIntW(L"settings", L"hud_layer", 1, ini) != 0;   // (live too, 2026-11-06)
        if (hl != g_uiOn) Log("hud layer: %s (hud_layer)", hl ? "on" : "OFF - the HUD stays in the game's picture");
        g_uiOn = hl;
        LONG wu = GetPrivateProfileIntW(L"settings", L"tag_layer", 1, ini) != 0;
        if (wu != g_wuOn) Log("tag layer: %s (tag_layer)", wu ? "on" : "off");
        g_wuOn = wu;
        LONG wr = InterlockedExchange(&g_wuRedirs, 0), wc = InterlockedExchange(&g_wuUsed, 0);
        if (g_wuLayer && (wr || wc)) Log("tag layer (5s): redrawn by %ld UI lists, laid over %ld eye images", wr, wc);
        LONG ocp = InterlockedExchange(&g_ocPasses, 0), ocu = InterlockedExchange(&g_ocUnmatched, 0);
        if (ocp || ocu) Log("other cars: %ld motion vector passes/5s, %ld skipped (new in view / jumped)", ocp, ocu);
        CarSizeReport(ini);
    }
    LONG p = InterlockedExchange(&g_presents, 0);
    LONG e = InterlockedExchange(&g_execs, 0);
    Log("dx: %ld presents/5s (%.1f fps), %ld ExecuteCommandLists/5s, direct queue %p", p, p / 5.0, e,
        (void*)g_gameQueue);
    {
        char a[96], b[96], c[96], h[96];
        g_tmUpscale.Take(a, sizeof a);
        g_tmTaa.Take(b, sizeof b);
        g_tmEval.Take(c, sizeof c);
        g_tmHud.Take(h, sizeof h);
        if (g_dlssOn) Log("perf: upscaler stages: %s evaluate %s | HUD + copy %s",
                          g_dl.mode == 2 ? "FSR" : "DLSS", c, h);
        if (g_gpuUtilN)
            Log("perf: GPU load %.0f%% avg / %u%% max; per eye frame: upscale+HUD %s | TAA %s",
                g_gpuUtilSum / g_gpuUtilN, g_gpuUtilMax, a, b);
        else
            Log("perf: GPU load n/a; per eye frame: upscale+HUD %s | TAA %s", a, b);
        g_gpuUtilSum = 0;
        g_gpuUtilN = 0;
        g_gpuUtilMax = 0;
    }
    if (g_dlssOn)
        Log("%s: %s; %ld upscaled / %ld plain frames per 5s, %ld history resets", g_dl.mode == 2 ? "fsr" : "dlss", g_dl.status,
            InterlockedExchange(&g_dl.evals, 0), InterlockedExchange(&g_dl.fallbacks, 0),
            InterlockedExchange(&g_dl.resets, 0));
    if (g_dlssOn && g_dl.badMap) {
        LONG b0 = InterlockedExchange(&g_guardBad[0], 0), b1 = InterlockedExchange(&g_guardBad[1], 0);
        LONG r0 = InterlockedExchange(&g_guardResets[0], 0), r1 = InterlockedExchange(&g_guardResets[1], 0);
        if (b0 || b1)
            Log("dlss_guard=%ld: broken upscaler pixels (1 in 256 sampled) left eye %ld, right eye %ld; history resets forced: left %ld, right %ld",
                g_dlssGuard, b0, b1, r0, r1);
    }
    if (o_CbDispatch) Log("compute_barrier=%ld: %ld barriers (5s)", g_computeBarrier, InterlockedExchange(&g_cbCount, 0));
    Log("gpu jobs (5s): %ld waits for a free allocator (ring of %u)", InterlockedExchange(&g_taaAllocWaits, 0), kTaaAllocs);
    if (g_taaOn) {
        Log("taa: %ld runs/5s (%ld without a resolve), %ld history resets, %ld skipped, %ld relabelled (resolve-time frame was wrong)",
            InterlockedExchange(&g_taaRuns, 0), InterlockedExchange(&g_taaUavRegs, 0), InterlockedExchange(&g_taaResets, 0),
            InterlockedExchange(&g_taaSkips, 0), InterlockedExchange(&g_taaRelabel, 0));
    }
    if (g_vrsOk) {
        size_t n;
        AcquireSRWLockShared(&g_rtvLock);
        n = g_rtv.size();
        ReleaseSRWLockShared(&g_rtvLock);
        Log("vrs: %s; foveated binds L %ld R %ld (of %ld full-res binds), unknown RTV binds %ld, eye check %ld ok / %ld WRONG, %zu RTVs known",
            g_vrsStatus, InterlockedExchange(&g_vrsBinds[0], 0), InterlockedExchange(&g_vrsBinds[1], 0),
            InterlockedExchange(&g_vrsFull, 0), InterlockedExchange(&g_vrsUnknown, 0),
            InterlockedExchange(&g_vrsEyeOk, 0), InterlockedExchange(&g_vrsEyeWrong, 0), n);
    }
}

const char* VrsStatusText() { return g_vrsStatus; }
bool TaaEnabled() { return g_taaOn && !g_taa.failed; }
void TaaSetSharpness(float v) { g_taaSharp = v < 0.f ? 0.f : (v > 2.f ? 2.f : v); }
void TaaSetNear(float v) { g_taaNear = v < 0.f ? 0.f : (v > 3.f ? 3.f : v); }
void TaaSetNearDist(float m) { g_taaNearDist = m < 0.1f ? 0.1f : (m > 20.f ? 20.f : m); }
float TaaSharpness() { return g_taaSharp; }
void TaaSet(bool on, float feedback)
{
    if (feedback > 0.5f && feedback < 0.99f) g_taaFeedback = feedback;
    g_taaOn = on;
    g_taa.latest[0] = g_taa.latest[1] = -1;   // fresh history
}
const char* TaaStatusText()
{
    if (g_taa.failed) return "FAILED (see gh3vr.log)";
    return g_taaOn ? "ON" : "off";
}
bool VrsSupported() { return g_vrsOk;
}

// camhook's UI projection hook: marks where the HUD starts in a frame capture.
bool DxHudLayerLive() { return g_uiOn && g_uiReady; }
bool DxHudLayerWanted() { return g_uiOn; }
int DxHudLayerAlpha() { return g_uiAlpha; }
void DxSetHudLayer(bool on, int alphaMode)
{
    g_uiOn = on;
    g_uiAlpha = alphaMode < 0 ? 0 : alphaMode > 2 ? 2 : alphaMode;
}
// xrhook, once its session is up: the layer at the eye image size (w x h); the game renders
// lw x lh (smaller with an upscaler, then the HUD's viewport / scissor are scaled)
void DxHudLayerCreate(ID3D12Device* dev, unsigned w, unsigned h, unsigned lw, unsigned lh, int fmt)
{
    if (!g_uiOn || g_uiLayer || !dev || !w || !h || !lw || !lh || !o_OMSetRT || !o_ClearRTV || !o_ListReset) return;
    // FH3 with an upscaler: the layer at the GAME's size, not the headset's - FH3's HUD is drawn with the game's depth
    // buffer bound (fh3Hud below), which a larger target would be clipped to. The HUD is then drawn at the game's
    // resolution as without an upscaler (no viewport scaling: UiScaled() is false), and xrhook's BlendHud scales the
    // layer up over the upscaled eye image.
    bool upscaled = w != lw || h != lh;
    if (upscaled) {
        Log("hud layer: upscaler on - FH3's layer at the game size %ux%u (the headset image is %ux%u; scaled when laid over it)", lw, lh, w, h);
        w = lw, h = lh;
    }
    if ((w != lw || h != lh) && (!o_RSViewports || !o_RSScissors)) {
        Log("hud layer: viewport hooks missing - off with the upscaler");
        return;
    }
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    hd.NumDescriptors = 2;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = w;
    rd.Height = h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    // FH3 (2026-10-28): its flat HUD is drawn into a full-size R10G10B10A2 target (with its D32 depth bound), not the
    // back buffer; a redirected bind must keep the format the HUD's pipeline states were made for. 10-bit colour, but
    // only 2 bits of alpha: hud_layer_alpha=0 (additive) is FH3's default (camhook).
    fmt = DXGI_FORMAT_R10G10B10A2_UNORM;
    rd.Format = DXGI_FORMAT(fmt);
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = rd.Format;
    ID3D12Resource* tex = nullptr;
    if (SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_uiHeap))) &&
        SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                               IID_PPV_ARGS(&tex)))) {
        g_uiRtv = g_uiHeap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(tex, nullptr, g_uiRtv);
        g_uiW = w, g_uiH = h, g_uiLW = lw, g_uiLH = lh;
        g_uiLayer = tex;
        // FH3 (2026-10-28): R10G10B10A2 like the HUD layer (FH3's world UI draws into that format, with the game's
        // depth bound - see the bind hook); the upscaler's pass reads it in its own format
        {
            // the tag layer (world-space UI), at the game size. Also without an upscaler (2026-11-16): the tags are laid
            // back on in DxUpscaleRecord, and the half-rate warp carries them on their own instead of with the scene
            rd.Width = lw;
            rd.Height = lh;
            ID3D12Resource* wt = nullptr;
            if (SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&wt)))) {
                g_wuRtv = g_uiRtv;
                g_wuRtv.ptr += dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                dev->CreateRenderTargetView(wt, nullptr, g_wuRtv);
                g_wuLayer = wt;
                Log("tag layer: %ux%u texture ready (name tags and markers are kept out of the upscaler)", lw, lh);
            }
        }
        g_uiReady = true;
        Log("hud layer: %ux%u texture ready (game size %ux%u, format %d, alpha mode %d)", w, h, lw, lh, fmt, g_uiAlpha);
    } else {
        Log("hud layer: could not create the texture - off");
    }
}
ID3D12Resource* DxHudLayer(unsigned* w, unsigned* h)
{
    // asked from Present (already counted): this frame's HUD list ran since the one before. Until
    // 2026-10-05 a bind recorded in the last 100 ms was enough - an older HUD flashed in (FH5).
    if (!g_uiReady || !g_uiLayer || g_uiExecAt != g_totalPresents - 1) return nullptr;
    *w = g_uiW;
    *h = g_uiH;
    return g_uiLayer;
}
void DxHudLayerErase(ID3D12GraphicsCommandList* l, const struct tagRECT* rects, unsigned n)
{
    if (!g_uiReady || !g_uiLayer || !n) return;
    const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
    l->ClearRenderTargetView(g_uiRtv, zero, n, rects);
}

void DxRequestCapture() { g_capRequest = true; }

// World-anchored UI drawn by a phase of its own. FOV 1+ (radians, despite the name): the VR camera's (name tags). FH3 also
// projects its event markers ("HORIZON HOT WHEELS EPIC STUNT SPRINT" on its flag pole) with the game camera's OWN FOV
// (0.904 - 0.926 depending on the car: 52 deg = 0.908, log 2026-10-30): taken for flat HUD, they went into the HUD layer
// and showed up in whichever HUD element's area they crossed (Hot Wheels expansion, GrayHorizon). The flat HUD's phases are
// fixed values (0.287 0.400 0.471 0.563 0.785), never the camera's, so those are never taken for it.
bool UiWorldPhase(float fov)
{
    if (fov >= 1.f) return true;
    for (float flat : {0.287f, 0.400f, 0.471f, 0.563f, 0.785f})
        if (fabsf(fov - flat) < 0.003f) return false;
    float cam = CamGameFov() / 57.29578f;
    return cam > 0.2f && fabsf(fov - cam) <= 0.02f * cam;
}

void DxMarkUi(float aspect, float fovDeg)
{
    // HUD layer: the phase of the UI list this thread is recording (in-car screens use another aspect)
    {
        UINT w = g_rtW, h = g_rtH;
        float screen = h ? float(w) / float(h) : 0.f;
        // FH3: its UI is always laid out at 16:9, whatever the picture's shape - that is the screen's UI too
        bool screenUi = (screen > 0.f && fabsf(aspect - screen) <= 0.01f * screen) || fabsf(aspect - 16.f / 9.f) <= 0.01f * 16.f / 9.f;
        t_uiFov = screenUi ? fovDeg : 0.f;
        t_uiWorld = screenUi && UiWorldPhase(fovDeg);
        t_uiAny = true;
        {   // FH3: which UI phases the game uses (FH4: fov 2.3 world-space UI, 0.5 the flat HUD) - the first ones seen
            static float seenA[16], seenF[16];
            static volatile LONG nSeen;
            bool known = false;
            for (LONG i = 0; i < nSeen && i < 16; i++) known |= fabsf(seenA[i] - aspect) < 0.001f && fabsf(seenF[i] - fovDeg) < 0.001f;
            LONG k = known ? 16 : InterlockedIncrement(&nSeen) - 1;
            if (k < 16) {
                seenA[k] = aspect, seenF[k] = fovDeg;
                Log("hud layer: UI projection aspect %.3f, fov %.3f (picture %ux%u = %.3f) - %s", aspect, fovDeg, w, h, screen,
                    !screenUi ? "another surface (in-car display?)" : UiWorldPhase(fovDeg) ? "screen UI, world phase" : fovDeg > 0.f ? "screen UI, FLAT HUD phase" : "screen UI, fov 0");
            }
        }
        static ULONGLONG lastLog;
        ULONGLONG now = GetTickCount64();
        if (g_uiReady && now - lastLog >= 5000) {
            lastLog = now;
            Log("hud layer (5s): flat-HUD lists redirected %ld (no slot %ld), world-UI binds left in the frame %ld",
                InterlockedExchange(&g_uiRedirs, 0), InterlockedExchange(&g_uiNoSlot, 0), InterlockedExchange(&g_uiWorldBinds, 0));
        }
    }
    if (!g_capOn) return;
    if (CapEv* e = CapNew(CAP_UI, nullptr)) {
        e->f[0] = aspect;
        e->f[1] = fovDeg;
    }
}

void DxSetUpscale(int mode, unsigned outW, unsigned outH, float scale)
{
    g_dl.mode = mode;
    g_dl.ow = outW;
    g_dl.oh = outH;
    g_dl.scale = scale;
    g_dlssOn = mode == 1 || mode == 2;   // either temporal upscaler (same inputs)
    if (g_dlssOn) sprintf_s(g_dl.status, "%s %.0f%% -> %ux%u (starting)", UpName(), scale * 100.f, outW, outH);
}

// Live render scale (2026-12-04): the scale the game now renders at, for the status line and learning mode's records.
void DxSetUpscaleScale(float scale)
{
    if (!g_dl.mode) return;
    g_dl.scale = scale;
    sprintf_s(g_dl.status, "%s %.0f%% -> %ux%u", UpName(), scale * 100.f, g_dl.ow, g_dl.oh);
}

bool DxUpscaleOutput(unsigned* w, unsigned* h)
{
    if (!g_dl.mode) return false;
    *w = g_dl.ow;
    *h = g_dl.oh;
    return true;
}
// The game changed its render size while running (live render size, 2026-12-03). With an upscaler the HUD layer is the
// headset image's size and stays; only the tag layer (game size) and the game size the HUD hooks scale from follow.
// The old tag texture is released some frames later (an eye frame in flight may still read it).
// Retired resources (game-size textures replaced after a resize): released 30 presents later, checked every present.
// Full (never seen): the oldest goes first - it is the furthest from any frame still in flight. Nothing is leaked.
// (Until 12-03 TAA's depth copy had 4 slots of its own, released only at the next size change and leaked when full:
// 40 resizes a second apart left +1.5 GB of VRAM.)
static ID3D12Resource* g_grave[16];
static LONG64 g_graveAt[16];
static SRWLOCK g_graveLock = SRWLOCK_INIT;
void DxRetire(ID3D12Resource* r)
{
    if (!r) return;
    AcquireSRWLockExclusive(&g_graveLock);
    int slot = -1, oldest = 0;
    for (int i = 0; i < 16; i++) {
        if (!g_grave[i]) { slot = i; break; }
        if (g_graveAt[i] < g_graveAt[oldest]) oldest = i;
    }
    if (slot < 0) g_grave[oldest]->Release(), slot = oldest;
    g_grave[slot] = r, g_graveAt[slot] = g_totalPresents;
    ReleaseSRWLockExclusive(&g_graveLock);
}
void DxGraveTick()
{
    AcquireSRWLockExclusive(&g_graveLock);
    for (int i = 0; i < 16; i++)
        if (g_grave[i] && g_totalPresents - g_graveAt[i] > 30) {
            g_grave[i]->Release();
            g_grave[i] = nullptr;
        }
    ReleaseSRWLockExclusive(&g_graveLock);
}
// Live headset image size (2026-12-04). With DLSS / FSR the headset images change size only when asked (camhook:
// DxSetHeadsetSize before the render size request); without an upscaler they are the game's size and follow every
// resize. Applied in the ResizeBuffers hook (the game's GPU work drained): the upscaler's output buffers and features
// are made again at their next use, the HUD layer (headset image size) now; xrhook remakes the eye images at the next
// present (XrGameResized).
static volatile LONG g_pendOw, g_pendOh;
void DxSetHeadsetSize(unsigned ow, unsigned oh)
{
    InterlockedExchange(&g_pendOh, LONG(oh));
    InterlockedExchange(&g_pendOw, LONG(ow));
}
void DxOutputResized(unsigned w, unsigned h)
{
    Dlss& d = g_dl;
    unsigned ow, oh;
    if (d.mode) {
        LONG pw = InterlockedExchange(&g_pendOw, 0), ph = InterlockedExchange(&g_pendOh, 0);
        if (pw <= 0 || ph <= 0 || (UINT(pw) == d.ow && UINT(ph) == d.oh)) return;
        ow = UINT(pw), oh = UINT(ph);
        Log("headset size: upscaler output %ux%u -> %ux%u", d.ow, d.oh, ow, oh);
        d.ow = ow, d.oh = oh;
    } else {
        ow = w, oh = h;
        if (d.ow) d.ow = d.oh = 0;   // (no upscaler: taken from the eye picture at its next frame)
    }
    d.lw = d.lh = 0;              // DlssResources makes its buffers again
    d.featW = d.featH = 0;        // DLSS features / FSR contexts again, for the new output
    if (d.mode) sprintf_s(d.status, "%s %.0f%% -> %ux%u", UpName(), d.scale * 100.f, d.ow, d.oh);
    // FH3: the HUD layer is the GAME's size (DxHudLayerCreate - its HUD is drawn with the game's depth bound), so it follows
    // the game in DxHudLayerGameResized, not the headset images. (2026-12-05: made at the headset's size here, as in FH4, the
    // HUD's binds no longer matched once the game rendered smaller - UiScaled - and were left in the game's frame: no HUD
    // layer, no panels, after a live resize to a render scale below 1.)
    return;
    if (!g_uiReady || !g_uiLayer || (g_uiW == ow && g_uiH == oh)) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(g_uiLayer->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    D3D12_RESOURCE_DESC rd = g_uiLayer->GetDesc();
    rd.Width = ow, rd.Height = oh;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_CLEAR_VALUE cv{};
    cv.Format = rd.Format;
    ID3D12Resource* nt = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&nt)))) {
        Log("hud layer: could not make it at %ux%u - kept at %ux%u (the HUD is left out of the headset until the sizes match)", ow, oh,
            g_uiW, g_uiH);
        dev->Release();
        return;
    }
    dev->CreateRenderTargetView(nt, nullptr, g_uiRtv);
    ID3D12Resource* old = g_uiLayer;
    g_uiLayer = nt;
    DxRetire(old);
    Log("hud layer: %ux%u -> %ux%u (headset image size)", g_uiW, g_uiH, ow, oh);
    g_uiW = ow, g_uiH = oh;
    dev->Release();
}
void DxHudLayerGameResized(unsigned lw, unsigned lh)
{
    if (!g_uiReady || !g_uiLayer || !g_uiLW || (lw == g_uiLW && lh == g_uiLH)) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(g_uiLayer->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    D3D12_RESOURCE_DESC rd = g_uiLayer->GetDesc();
    rd.Width = lw;
    rd.Height = lh;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_CLEAR_VALUE cv{};
    cv.Format = rd.Format;
    ID3D12Resource* wt = nullptr;
    if (g_wuLayer) {
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&wt)))) {
            Log("hud layer: could not make the %ux%u tag layer - tags off", lw, lh);
            wt = nullptr;
        } else {
            dev->CreateRenderTargetView(wt, nullptr, g_wuRtv);
        }
        ID3D12Resource* old = g_wuLayer;
        g_wuLayer = wt;
        DxRetire(old);
    }
    // the HUD layer too: FH3's is the game's size (see DxOutputResized)
    ID3D12Resource* nt = nullptr;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&nt)))) {
        Log("hud layer: could not make it at %ux%u - kept at %ux%u (the HUD stays in the game's frame until the sizes match)", lw, lh,
            g_uiW, g_uiH);
    } else {
        dev->CreateRenderTargetView(nt, nullptr, g_uiRtv);
        ID3D12Resource* old = g_uiLayer;
        g_uiLayer = nt;
        DxRetire(old);
        g_uiW = lw, g_uiH = lh;
    }
    Log("hud layer: game size %ux%u -> %ux%u (HUD layer %ux%u%s)", g_uiLW, g_uiLH, lw, lh, g_uiW, g_uiH, wt ? ", tag layer rebuilt" : "");
    g_uiLW = lw, g_uiLH = lh;
    dev->Release();
}

int DxGpuNow() { return int(g_gpuNow); }
bool DlssActive() { return g_dlssOn && !g_dl.failed; }
// gh3vr.ini upscale_sharpness: sharpening of the upscaled image, 0..2. Below 0 = auto: none with
// DLSS (it is sharp as it comes), FSR's usual amount with FSR.
volatile float g_upSharp = -1.f;
void UpSetSharpness(float v) { g_upSharp = v < 0.f ? -1.f : (v > 2.f ? 2.f : v); }
float UpSharpness()
{
    float v = g_upSharp;
    return v >= 0.f ? v : (g_dl.mode == 2 ? 1.f : 0.f);
}
const char* DlssStatusText() { return g_dl.status; }
void DlssSetSigns(float jit, float mv) { g_dl.jitSign = jit; g_dl.mvSign = mv; }
void DlssSetPreset(int preset, bool bench) { g_dl.preset = preset; g_dl.bench = bench; }
// ---- live upscaler / DLSS preset (the in-headset menu, 2026-12-04) ----
// DLSS and FSR take the same inputs and write the same output, so either can take over while VR runs: the old one's
// features / contexts go, the new one is made at its next frame (a short hitch). Asked from the menu, applied by xrhook at
// the start of a present once every list it sent has finished (they are recorded into its lists only). A preset this
// nvngx_dlss.dll refuses falls back to auto instead of turning DLSS off.
// Off and back on live too (2026-12-04): off keeps the headset images as they are and scales the game's picture to them
// plainly (as without an upscaler at a smaller size) until Apply makes the game render their size; on from off starts at
// the game's size now (the headset image size: DLAA / FSR native) until Apply brings the render scale.
static volatile LONG g_upPend;                 // 1 = something asked for
static int g_upPendMode = -1, g_upPendPreset = -100;
static float g_upPendJit = 1.f, g_upPendMv = 1.f;
static bool g_upPresetTry;                     // the preset was set live: a refused one falls back to auto
void DxRequestUpscaler(int mode, int preset, float jitSign, float mvSign)
{
    g_upPendMode = mode, g_upPendPreset = preset, g_upPendJit = jitSign, g_upPendMv = mvSign;
    InterlockedExchange(&g_upPend, 1);
}
bool DxUpscalerPending() { return g_upPend != 0; }
int DxUpscaleMode() { return g_dl.mode; }
int DxDlssPreset() { return g_dl.preset; }
void DxApplyUpscaler(unsigned eyeW, unsigned eyeH)   // (xrhook: its lists have all finished)
{
    if (!InterlockedExchange(&g_upPend, 0)) return;
    Dlss& d = g_dl;
    int mode = g_upPendMode, preset = g_upPendPreset;
    if (!d.mode && mode != 1 && mode != 2) return;
    for (auto*& f : d.feat)
        if (f) NVSDK_NGX_D3D12_ReleaseFeature(f), f = nullptr;
    for (auto& c : d.fctx)
        if (c && d.ffxDestroy) d.ffxDestroy(&c, nullptr), c = nullptr;
    d.featW = d.featH = 0;
    d.havePrev[0] = d.havePrev[1] = false;
    XrPerfRestart("upscaler changed");
    if (mode == 0 && d.mode) {   // off: the headset images stay; the game's picture is scaled to them plainly
        Log("upscaler: %s -> off (live) - headset images %ux%u kept, plain scaling until the render size matches", UpName(), d.ow, d.oh);
        d.mode = 0;
        g_dlssOn = false;
        d.status[0] = 0;
        return;
    }
    if ((mode == 1 || mode == 2) && !d.mode) {   // on from off: output = the headset images, render scale = as it is now
        unsigned gw = 0, gh = 0;
        if (!eyeW || !eyeH || !DxGameSize(&gw, &gh)) {
            Log("upscaler: could not turn on live (no headset images yet)");
            return;
        }
        d.ow = eyeW, d.oh = eyeH;
        d.scale = float(gw) / float(eyeW);
        d.lw = d.lh = 0;
        d.failed = false;
        g_dlssOn = true;
        Log("upscaler: off -> %s (live), %ux%u -> %ux%u", mode == 2 ? "FSR" : "DLSS", gw, gh, d.ow, d.oh);
    }
    if (mode == 1 || mode == 2) {
        if (mode != d.mode && d.mode) Log("upscaler: %s -> %s (live)", UpName(), mode == 2 ? "FSR" : "DLSS");
        d.mode = mode;
        d.jitSign = g_upPendJit, d.mvSign = g_upPendMv;
        if (mode == 1 && !d.ngxOk) d.tried = false;   // (DLSS not set up yet this session: at its next frame)
    }
    if (preset != -100) {
        d.preset = preset, d.bench = false;
        g_upPresetTry = true;
        Log("dlss: preset %s (live)", preset < 0 ? "auto" : preset == 0 ? "NVIDIA's default" : "set");
    }
    sprintf_s(d.status, "%s %.0f%% -> %ux%u (starting)", UpName(), d.scale * 100.f, d.ow, d.oh);
}

// xrhook, per eye frame, on its own command list: bb COPY_SOURCE (game size), img COPY_DEST.
// afr_warp (xrhook): the scene depth the last eye frame was upscaled with (null when it was not)
ID3D12Resource* g_dlWarpDepth;
ID3D12Resource* DxWarpDepth(int* state)
{
    *state = int(g_taa.depthState);
    return g_dlWarpDepth;
}
// afr_warp without an upscaler: xrhook, per eye frame not upscaled - the snapshot of this frame's scene depth (TAA or
// depth only), or none when no new snapshot came since the last eye frame (a stale one is the other eye's)
void DxWarpDepthNoUpscale()
{
    static LONG used = -1;
    LONG seq = g_depthSeq;
    g_dlWarpDepth = seq != used && g_taa.depth ? g_taa.depth : nullptr;
    used = seq;
}
void DxSetWarpDepth(bool on) { g_warpDepth = on; }
// afr_warp's other-car passes: the car's measured box into its matrices (2026-11-23)
void DxOcBox(unsigned long long id, float B[3][4], float E[3][4]) { OcBoxApply(id, B, E); }
void DxOwnBox(float B[3][4], float E[3][4]) { OwnBoxApply(B, E); }
// camhook, every camera update: in the chase view or not; newCar: a new player vehicle (its measured box is dropped)
volatile bool g_chaseApron = true;   // camhook (chase_shadow_apron): the warp moves the road round the car with it
// afr_warp, chase view: the road just round the player's vehicle moves with it (its shadow lies there) - only once the
// road plane is known, so the band under the box floor really is the road (2026-11-24)
volatile float g_chaseApronScale = 2.f;   // camhook (chase_apron_scale): the apron's size
void DxSetChaseApronScale(float s) { g_chaseApronScale = s; }
bool DxChaseApron();
// the warp's apron: its size on the road; size + 10 while airborne (or just landed): its band reaches the ground below
float DxChaseApronScale()
{
    if (!g_chaseOwn || !g_chaseApron) return 0.f;
    AcquireSRWLockShared(&g_ocBoxLock);
    ULONGLONG now = GetTickCount64();
    GroundE g = g_ground;
    ReleaseSRWLockShared(&g_ocBoxLock);
    bool road = g.restHave && now - g.seen < 600 && g.nearNow && now - g.nearSince >= kRoadBackMs;
    return road ? g_chaseApronScale : g.restHave ? g_chaseApronScale + 10.f : 0.f;
}
bool DxChaseApron()
{
    if (!g_chaseOwn || !g_chaseApron) return false;
    AcquireSRWLockShared(&g_ocBoxLock);
    ULONGLONG now = GetTickCount64();
    bool ok = g_ground.restHave && now - g_ground.seen < 600 && g_ground.nearNow && now - g_ground.nearSince >= kRoadBackMs;
    ReleaseSRWLockShared(&g_ocBoxLock);
    return ok;
}
void DxSetOutsideCam(int kind) { g_outsideCam = kind; }
int DxOutsideCam() { return g_outsideCam; }
void DxSetChase(bool on, bool newCar, float margin, bool apron)
{
    if (newCar || (g_chaseOwn && !on)) {
        AcquireSRWLockExclusive(&g_ocBoxLock);
        g_ocBox.erase(kOwnBoxId);
        g_ground = GroundE{};
        ReleaseSRWLockExclusive(&g_ocBoxLock);
    }
    g_chaseMargin = margin;
    g_chaseApron = apron;
    g_chaseOwn = on;
}
void DxOwnCarIntoA(const float (*ownB)[4], float A[3][4]) { OwnCarIntoA(ownB, A); }
// afr_warp at half rate (2026-11-16): the upscaled eye picture BEFORE the name tags and the HUD go over it, kept for the
// warp - the world is moved by its depth, the tags with their own move, and the HUD is not moved at all.
volatile bool g_wlWant;
ID3D12Resource* g_wlWorld;     // headset size, COPY_SOURCE between uses
UINT g_wlW, g_wlH;
bool g_wlValid, g_wlHud;
volatile bool g_dxCineFull;   // camhook (xrshared.h)       // the last DxUpscaleRecord: world-only picture made / the flat HUD layer goes over the eye picture
void DxSetWarpLayers(bool on) { g_wlWant = on; }
// the tag layer if this frame's UI list redrew it (state RENDER_TARGET; the eye just rendered), else null
ID3D12Resource* DxTagLayerNow()
{
    return g_wuLayer && g_wuOn && g_wuExecAt == g_totalPresents - 1 ? g_wuLayer : nullptr;
}
ID3D12Resource* DxWarpWorld(ID3D12Resource** tag, bool* hud)
{
    if (!g_wlValid || !g_wlWorld || !g_wuLayer) return nullptr;
    *tag = g_wuLayer;          // state RENDER_TARGET
    *hud = g_wlHud;
    return g_wlWorld;
}
void DxSetToolkit(bool on) { g_rtvResync = on; }
LONG DxViewCount() { return g_viewCount; }
void DxHoldLists(bool on)
{
    static ULONGLONG t0;
    if (on) {
        if (!g_rtvResync || !g_xrHoldTrack) return;
        g_xrHoldOwner = GetCurrentThreadId();
        g_xrHoldWaits = 0;
        InterlockedExchange(&g_xrHoldOn, 1);
        t0 = GetTickCount64();
        // wait 500 ms, then until the game's threads stop recording (no Reset or Close for 30 ms), 1 s at most. The
        // 500 ms matter: a game thread can still be working in an open list with no Reset/Close to show (2026-11-15:
        // a 32 ms quiet wait crashed, 6 starts with the 500 ms wait did not).
        LONG first = g_listActs, last = first;
        ULONGLONG quiet = t0;
        while (GetTickCount64() - t0 < 1000) {
            Sleep(1);
            LONG now = g_listActs;
            if (now != last) { last = now; quiet = GetTickCount64(); }
            else if (GetTickCount64() - t0 >= 500 && GetTickCount64() - quiet >= 30) break;
        }
        Log("toolkit: VR start hold - game lists quiet after %llu ms (%ld list calls meanwhile, %ld lists open)",
            GetTickCount64() - t0, last - first, (LONG)g_openCount);
    } else if (g_xrHoldOn) {
        InterlockedExchange(&g_xrHoldOn, 0);
        Log("toolkit: VR start hold released after %llu ms (%ld Reset call(s) waited)", GetTickCount64() - t0, g_xrHoldWaits);
    }
}

void DxUpscaleRecord(ID3D12GraphicsCommandList* l, ID3D12Resource* bb, ID3D12Resource* img, const EyeRender& e)
{
    Dlss& d = g_dl;
    g_dlWarpDepth = nullptr;
    ID3D12Device* dev = nullptr;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    DXGI_FORMAT fmt = bd.Format;
    UINT lw = UINT(bd.Width), lh = bd.Height;
    g_wlValid = false;
    if (d.mode == 0 && !d.ow) {
        // no upscaler (2026-11-16): xrhook sends a frame here only for its name tags (in the tag layer, kept out of the
        // game's frame) - the output is the eye picture's size
        D3D12_RESOURCE_DESC id = img->GetDesc();
        d.ow = UINT(id.Width), d.oh = id.Height;
        Log("tag layer: no upscaler - the tags are laid over the %ux%u eye pictures here", d.ow, d.oh);
    }
    if (!g_taa.rs) TaaInit(dev, lw, lh, DXGI_FORMAT_R11G11B10_FLOAT);   // pipeline + heap (no MSAA: no depth job)
    if (!g_taa.rs || !DlssResources(dev, lw, lh, fmt)) {
        dev->Release();
        return;                       // img keeps its old content this frame
    }
    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES kUav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    int tmSlot = g_tmUpscale.Begin(l, g_gameQueue);
    // the final (HUD) image at game size
    TaaBarrier(l, d.finalLow, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(d.finalLow, bb);
    TaaBarrier(l, d.finalLow, D3D12_RESOURCE_STATE_COPY_DEST, kSrv);

    int eye = e.eye & 1;
    LONG seq = d.preHudSeq;
    bool havePre = seq != d.usedSeq && d.preHudState == kSrv;
    d.usedSeq = seq;
    // This frame's name tags are in the tag layer (and its flat HUD in the HUD layer): the finished frame holds no
    // UI at all and is the upscaler's input; the snapshot before the HUD is not needed.
    bool wuFresh = g_wuLayer && g_wuOn && g_wuExecAt == g_totalPresents - 1;
    // The cinematic camera (cinematic_view=3d, 2026-12-09): the snapshot before the HUD holds the game's letterbox - FH3's
    // capture (GrayHorizon's beauty spot, 12-08 21:56): rows 851..2556 of 3408 lit in the eye picture, black above and below,
    // while the finished frame fills the whole picture (its rain drops too). In 3D the HUD is in its own layer, so the
    // finished frame has no UI in it: that is the upscaler's input meanwhile. (FH4: the same, its bars thin.)
    bool cineFull = g_dxCineFull;
    {
        static bool said;
        if (cineFull && !said) said = true, Log("dlss: cinematic camera - the finished frame as the input (the snapshot before the HUD is letterboxed)");
    }
    // ... and the letterbox is not in the snapshot alone: FH3 draws its bars like the name tags (world UI), into the tag
    // layer that goes over the eye picture (the finished frame has none: they were kept out of it). No tags in a fly-by:
    // the tag layer is wiped before the upscaler lays it on (GrayHorizon 2026-12-09: the bars were still there).
    if (cineFull && wuFresh) {
        const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
        o_ClearRTV(l, g_wuRtv, zero, 0, nullptr);
    }
    ID3D12Resource* colIn = (wuFresh || cineFull) ? d.finalLow : d.preHud;
    if (wuFresh || cineFull) havePre = true;
    bool useDlss = d.mode != 0 && havePre && g_taa.depth && (e.camValid & 3) == 3 &&   // (3D menus too, 2026-12-20: TAA ran there, the upscaler did not)
                   (d.mode == 2 ? FsrInit() : DlssInitNgx(dev));   // "DLSS" below = either upscaler
    if (g_outsideCam == 3 && d.mode != 0) {   // 3D menus: say whether the upscaler runs there, and what keeps it from it
        static int last = -1, n;
        int why = useDlss ? 0 : !havePre ? 1 : !g_taa.depth ? 2 : (e.camValid & 3) != 3 ? 3 : 4;
        if (why != last && n < 40) {
            n++;
            static const char* const kWhy[5] = {"runs", "plain - no picture without the HUD", "plain - no depth", "plain - camera not known",
                                                "plain - the upscaler did not start"};
            Log("%s: in a 3D menu: %s", d.mode == 2 ? "fsr" : "dlss", kWhy[why]);
        }
        last = why;
    }
    // The game's picture bigger than the headset image (the game kept its own size, GitHub issue #25): neither upscaler
    // can scale down (FSR gave a black world) - plain scaling, said once.
    if (useDlss && (lw > d.ow || lh > d.oh)) {
        static bool said;
        if (!said) {
            said = true;
            Log("%s: the game renders %ux%u, more than the headset image %ux%u - plain scaling (restart the game)",
                d.mode == 2 ? "fsr" : "dlss", lw, lh, d.ow, d.oh);
            DlssSetStatus("game bigger than the headset image - plain scaling");
        }
        useDlss = false;
    }
    ID3D12DescriptorHeap* heaps[] = {g_taa.heap};
    struct { float A[3][4]; float T[4]; float tc[4]; float tp[4]; float sz[4]; float misc[4]; float B[3][4]; float E[3][4]; } k{};
    if (useDlss && d.mode == 2) {
        // one FSR context per eye, like DLSS
        if (d.featW != lw || d.featH != lh) {
            for (auto& c : d.fctx)
                if (c) d.ffxDestroy(&c, nullptr), c = nullptr;
            d.featW = lw, d.featH = lh;
        }
        if (!d.fctx[eye]) {
            if (FsrCreate(dev, eye, lw, lh)) d.havePrev[eye] = false;
            else useDlss = false;
        }
    }
    if (useDlss && d.mode == 1 && d.bench) {
        ULONGLONG now = GetTickCount64();
        if (!d.benchT) d.benchT = now;
        if (now - d.benchT > 20000) {
            // next preset: new instances (the old ones are left alone - the GPU may still use them)
            d.benchT = now;
            d.benchIdx = (d.benchIdx + 1) % 3;
            d.feat[0] = d.feat[1] = nullptr;
        }
        d.preset = kBenchPresets[d.benchIdx];
    }
    if (useDlss && d.mode == 1) {
        // one DLSS instance per eye: each eye's frames are its own sequence (AFR)
        if (d.featW != lw || d.featH != lh) {
            for (auto*& f : d.feat)
                if (f) NVSDK_NGX_D3D12_ReleaseFeature(f), f = nullptr;
            d.featW = lw, d.featH = lh;
        }
        if (!d.feat[eye]) {
            if (d.preset < 0) d.preset = AutoPreset(dev);
            NVSDK_NGX_DLSS_Create_Params cp{};
            cp.Feature.InWidth = lw;
            cp.Feature.InHeight = lh;
            cp.Feature.InTargetWidth = d.ow;
            cp.Feature.InTargetHeight = d.oh;
            cp.Feature.InPerfQualityValue = DlssQuality(d.scale);
            cp.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_DepthInverted;
            unsigned pr = unsigned(d.preset > 0 ? d.preset : 0);
            for (const char* key : {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
                                    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality})
                NVSDK_NGX_Parameter_SetUI(d.params, key, pr);
            NVSDK_NGX_Result r = NGX_D3D12_CREATE_DLSS_EXT(l, 1, 1, &d.feat[eye], d.params, &cp);
            // (1.5.0, 2026-11-22) older nvngx_dlss.dll (FH5 Game Pass ships 3.1.11) refuse the DLAA quality value with
            // 0xbad00010 (unsupported parameter) but take the same full-size input as Max Quality - DLAA as it was done
            // before NVIDIA added the value (checked with both DLLs in a test program)
            if (r == NVSDK_NGX_Result_FAIL_UnsupportedParameter && cp.Feature.InPerfQualityValue == NVSDK_NGX_PerfQuality_Value_DLAA) {
                cp.Feature.InPerfQualityValue = NVSDK_NGX_PerfQuality_Value_MaxQuality;
                d.feat[eye] = nullptr;
                r = NGX_D3D12_CREATE_DLSS_EXT(l, 1, 1, &d.feat[eye], d.params, &cp);
                Log("dlss: this nvngx_dlss.dll has no DLAA mode - eye %d created as Max Quality at full size instead: 0x%08x", eye, (unsigned)r);
            }
            if (NVSDK_NGX_FAILED(r) && g_upPresetTry && d.preset > 0) {   // a preset set live that this DLL refuses
                Log("dlss: preset %c refused by this nvngx_dlss.dll (0x%08x) - back to auto", PresetLetter(d.preset), (unsigned)r);
                d.feat[eye] = nullptr;
                d.preset = -1;
                g_upPresetTry = false;
                useDlss = false;   // (this frame plain; auto at the next)
            } else if (NVSDK_NGX_FAILED(r)) {
                Log("dlss: create feature (eye %d, %ux%u -> %ux%u) failed 0x%08x - plain scaling", eye, lw, lh, d.ow,
                    d.oh, (unsigned)r);
                d.feat[eye] = nullptr;
                d.ngxOk = false;
                DlssSetStatus("create failed - plain scaling");
                useDlss = false;
            } else {
                Log("dlss: eye %d ready (%ux%u -> %ux%u), preset %c", eye, lw, lh, d.ow, d.oh, PresetLetter(d.preset));
                sprintf_s(d.status, "DLSS %.0f%%%s%c: %ux%u -> %ux%u", d.scale * 100.f,
                          d.preset > 0 ? " preset " : "", d.preset > 0 ? PresetLetter(d.preset) : ' ', lw, lh, d.ow, d.oh);
                d.havePrev[eye] = false;
            }
        }
    }
    if (useDlss) {
        // motion vectors (render size)
        const EyeRender& pv = d.prev[eye];
        bool valid = d.havePrev[eye] && (pv.camValid & 3) == 3 && e.frameNo - pv.frameNo <= 2;
        if (valid) {
            double dx = e.camPos[0] - pv.camPos[0], dy = e.camPos[1] - pv.camPos[1], dz = e.camPos[2] - pv.camPos[2];
            float fw = e.camRot[2] * pv.camRot[2] + e.camRot[5] * pv.camRot[5] + e.camRot[8] * pv.camRot[8];
            // 5 m between an eye's two frames is ~470 km/h at 50 fps: the history was thrown away again and again near top
            // speed (FH6 Jesko / F80, pulsing bright pixels, 2026-12-11). With the car known: the camera's move OFF the car's
            // own (5 m), and 60 m in all (a teleport).
            double histLim = 25.0;
            if ((e.camValid & 4) && (pv.camValid & 4)) {
                double ox = dx - (e.carPos[0] - pv.carPos[0]), oy = dy - (e.carPos[1] - pv.carPos[1]), oz = dz - (e.carPos[2] - pv.carPos[2]);
                if (ox * ox + oy * oy + oz * oz <= 25.0) histLim = 3600.0;
            }
            if (dx * dx + dy * dy + dz * dz > histLim || fw < 0.85f) valid = false;
        }
        if (valid && DlssGuardCheck(eye)) valid = false;   // dlss_guard: this eye's history was found broken
        if (valid && ViewMapChanged(e, pv)) valid = false, ViewMapReset(eye, d.mode == 2 ? "fsr" : "dlss");
        if (!valid) InterlockedIncrement(&d.resets);
        if (valid) MotionDiag(e, pv, d.mode == 2 ? "fsr" : "dlss");
        if (valid) TaaMotion(e, pv, k.A, k.T);
        k.T[3] = e.camNear;
        k.tc[0] = e.tanL, k.tc[1] = e.tanR, k.tc[2] = e.tanU, k.tc[3] = e.tanD;
        const EyeRender& pp = valid ? pv : e;
        k.tp[0] = pp.tanL, k.tp[1] = pp.tanR, k.tp[2] = pp.tanU, k.tp[3] = pp.tanD;
        if (!valid) k.A[0][0] = k.A[1][1] = k.A[2][2] = 1.f;   // identity: zero motion
        k.sz[0] = float(lw), k.sz[1] = float(lh), k.sz[2] = 1.f / float(lw), k.sz[3] = 1.f / float(lh);
        k.misc[0] = e.jitNdc[0], k.misc[1] = e.jitNdc[1], k.misc[2] = d.mvSign;
        // hood / bumper (FH4 2026-12-09, white spots on the road and plants): the bumper has no car in view - no car box
        // there; the hood: the box with the road test (the road just ahead out of it)
        if (valid && g_outsideCam < 2 && CarMotion(e, pv, k.B, k.E))   // (2 bumper, 3 forzavista: no car box)
            k.misc[3] = (ChaseRoadTest() || g_outsideCam == 1) ? 1.25f : 1.f;   // 1.25: + the road test
        l->SetDescriptorHeaps(1, heaps);
        l->SetComputeRootSignature(g_taa.rs);
        l->SetPipelineState(d.psoMV);
        l->SetComputeRoot32BitConstants(0, 56, &k, 0);
        l->SetComputeRootDescriptorTable(
            1, DlssTable(dev, nullptr, DXGI_FORMAT_UNKNOWN, g_taa.depth, DXGI_FORMAT_R32_FLOAT, nullptr,
                         DXGI_FORMAT_UNKNOWN, d.mv, DXGI_FORMAT_R16G16_FLOAT));
        l->Dispatch((lw + 7) / 8, (lh + 7) / 8, 1);
        if (valid && g_ocOn) {
            // other cars: their pixels get their own movement (one small pass each)
            float ownB[3][4];
            bool own = k.misc[3] > 0.5f;
            if (own) memcpy(ownB, k.B, sizeof(ownB));
            float keepA[3][4];
            memcpy(keepA, k.A, sizeof(keepA));
            OwnCarIntoA(own ? ownB : nullptr, k.A);
            for (int i = 0; i < e.nCars && i < kOtherCars; i++) {
                if (!OtherCarMotion(e, i, pv, k.B, k.E)) {
                    InterlockedIncrement(&g_ocUnmatched);
                    continue;
                }
                OcBoxApply(e.ocId[i], k.B, k.E);
                D3D12_RESOURCE_BARRIER ub{};
                ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                ub.UAV.pResource = d.mv;
                l->ResourceBarrier(1, &ub);
                k.misc[3] = 2.f;
                l->SetComputeRoot32BitConstants(0, 56, &k, 0);
                l->Dispatch((lw + 7) / 8, (lh + 7) / 8, 1);
                InterlockedIncrement(&g_ocPasses);
            }
            memcpy(k.A, keepA, sizeof(keepA));
        }
        TaaBarrier(l, d.mv, kUav, kSrv);

        if (d.mode == 2) {
            ULONGLONG now = GetTickCount64();
            float dt = d.lastMs[eye] ? float(now - d.lastMs[eye]) : 14.f;
            d.lastMs[eye] = now;
            ffxDispatchDescUpscale fp{};
            fp.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
            fp.commandList = l;
            fp.color = ffxApiGetResourceDX12(colIn, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            fp.depth = ffxApiGetResourceDX12(g_taa.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            fp.motionVectors = ffxApiGetResourceDX12(d.mv, FFX_API_RESOURCE_STATE_COMPUTE_READ);
            fp.output = ffxApiGetResourceDX12(d.outDlss, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
            // FSR's sample: projection offset ndc = (2 jx / w, -2 jy / h) for a jitter of (jx, jy) px
            fp.jitterOffset = {e.jitNdc[0] * 0.5f * float(lw) * d.jitSign, -e.jitNdc[1] * 0.5f * float(lh) * d.jitSign};
            fp.motionVectorScale = {1.f, 1.f};
            fp.renderSize = {lw, lh};
            fp.upscaleSize = {d.ow, d.oh};
            float sh = UpSharpness();   // FSR's own sharpening (RCAS)
            fp.enableSharpening = sh > 0.001f;
            fp.sharpness = (sh > 1.f ? 1.f : sh) * 0.5f;
            fp.frameTimeDelta = dt > 0.f && dt < 100.f ? dt : 14.f;
            fp.preExposure = 1.f;
            fp.reset = !valid;
            fp.cameraNear = e.camNear > 0.f ? e.camNear : 0.1f;
            fp.cameraFar = 3.0e38f;
            fp.cameraFovAngleVertical = atanf(fabsf(e.tanU)) + atanf(fabsf(e.tanD));
            fp.viewSpaceToMetersFactor = 1.f;
            fp.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;
            int tmE = g_tmEval.Begin(l, g_gameQueue);
            ffxReturnCode_t fr = d.ffxDispatch(&d.fctx[eye], &fp.header);
            g_tmEval.End(l, tmE);
            TaaBarrier(l, d.mv, kSrv, kUav);
            if (fr != FFX_API_RETURN_OK) {
                Log("fsr: dispatch failed %u", fr);
                useDlss = false;
            } else {
                InterlockedIncrement(&d.evals);
            }
            d.prev[eye] = e;
            d.havePrev[eye] = true;
        } else {
        NVSDK_NGX_D3D12_DLSS_Eval_Params ep{};
        ep.Feature.pInColor = colIn;
        ep.Feature.pInOutput = d.outDlss;
        ep.pInDepth = g_taa.depth;
        ep.pInMotionVectors = d.mv;
        // our projection moves the image by jitNdc; DLSS wants that offset in pixels, same
        // convention as FSR: (ndc x * w / 2, -ndc y * h / 2). The opposite sign (used until
        // 2026-09-28) was hidden by MSAA and showed as pixelated crawl with MSAA off.
        ep.InJitterOffsetX = e.jitNdc[0] * 0.5f * float(lw) * d.jitSign;
        ep.InJitterOffsetY = -e.jitNdc[1] * 0.5f * float(lh) * d.jitSign;
        ep.InRenderSubrectDimensions = {lw, lh};
        ep.InReset = valid ? 0 : 1;
        ep.InMVScaleX = ep.InMVScaleY = 1.f;
        int tmE = g_tmEval.Begin(l, g_gameQueue);
        NVSDK_NGX_Result r = NGX_D3D12_EVALUATE_DLSS_EXT(l, d.feat[eye], d.params, &ep);
        g_tmEval.End(l, tmE);
        TaaBarrier(l, d.mv, kSrv, kUav);
        if (NVSDK_NGX_FAILED(r)) {
            Log("dlss: evaluate failed 0x%08x", (unsigned)r);
            useDlss = false;
        } else {
            InterlockedIncrement(&d.evals);
        }
        d.prev[eye] = e;
        d.havePrev[eye] = true;
        }
    }
    if (!useDlss && d.mode != 0) InterlockedIncrement(&d.fallbacks);

    // headset image: DLSS output + HUD (or the game image scaled)
    int tmH = g_tmHud.Begin(l, g_gameQueue);
    if (useDlss) TaaBarrier(l, d.outDlss, kUav, kSrv);
    k = {};
    k.sz[0] = float(d.ow), k.sz[1] = float(d.oh), k.sz[2] = 1.f / float(d.ow), k.sz[3] = 1.f / float(d.oh);
    k.misc[0] = useDlss ? 0.f : 1.f;
    k.misc[1] = useDlss && d.mode == 1 ? UpSharpness() : 0.f;   // FSR sharpens by itself
    k.misc[3] = float(eye) + (g_dlssGuard ? 0.f : 2.f);   // dlss_guard: counter slot, 2+ = count only
    // the warp's layers (half rate): this pass makes the world alone, which is kept; the tags go over it in a pass of their own
    bool layered = wuFresh && g_wlWant;
    if (layered && !g_wlWorld) {
        D3D12_RESOURCE_DESC wd = d.outFinal->GetDesc();
        wd.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES whp{D3D12_HEAP_TYPE_DEFAULT};
        if (SUCCEEDED(dev->CreateCommittedResource(&whp, D3D12_HEAP_FLAG_NONE, &wd, D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr,
                                                   IID_PPV_ARGS(&g_wlWorld)))) {
            g_wlW = d.ow, g_wlH = d.oh;
            Log("warp layers: %ux%u world-only picture ready (name tags and HUD are kept out of the warp)", d.ow, d.oh);
        } else {
            g_wlWorld = nullptr;
        }
    }
    if (layered && (!g_wlWorld || g_wlW != d.ow || g_wlH != d.oh)) layered = false;
    if (wuFresh) {
        TaaBarrier(l, g_wuLayer, D3D12_RESOURCE_STATE_RENDER_TARGET, kSrv);
        k.misc[2] = layered ? 2.f : 1.f;   // the tag layer is laid over the picture (2: not yet - the world alone)
        InterlockedIncrement(&g_wuUsed);
    }
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_taa.rs);
    l->SetPipelineState(d.psoHUD);
    l->SetComputeRoot32BitConstants(0, 32, &k, 0);
    l->SetComputeRootDescriptorTable(
        1, DlssTable(dev, wuFresh ? g_wuLayer : useDlss ? d.preHud : nullptr, wuFresh ? g_wuLayer->GetDesc().Format : fmt,
                     useDlss ? d.outDlss : nullptr, fmt, d.finalLow, fmt,
                     d.outFinal, fmt, d.badMap ? d.bad : nullptr));
    l->Dispatch((d.ow + 7) / 8, (d.oh + 7) / 8, 1);
    if (layered) {
        // keep the world alone for the warp, then the tags over it
        TaaBarrier(l, d.outFinal, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        TaaBarrier(l, g_wlWorld, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyResource(g_wlWorld, d.outFinal);
        TaaBarrier(l, g_wlWorld, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (useDlss) {
            // upscaled: the sharpened, guarded world is the base (outDlss carries it), not sharpened again
            TaaBarrier(l, d.outDlss, kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(d.outDlss, d.outFinal);
            TaaBarrier(l, d.outDlss, D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
            k.misc[1] = 0.f;
        }
        TaaBarrier(l, d.outFinal, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
        k.misc[2] = 1.f;   // plain: the same pass again, with the tags
        l->SetComputeRoot32BitConstants(0, 32, &k, 0);
        l->Dispatch((d.ow + 7) / 8, (d.oh + 7) / 8, 1);
        g_wlValid = true;
        // FH3 lays the flat HUD layer over the eye picture after this (xrhook BlendHud), at any size (game size with an
        // upscaler: scaled there, and in the warp)
        unsigned hlw2 = 0, hlh2 = 0;
        g_wlHud = DxHudLayer(&hlw2, &hlh2) != nullptr && !XrHudQuadOn();   // (3D menu: own screen)
    }
    if (d.badMap) {   // dlss_guard: the cumulative counts into the readback ring (read a few frames later)
        TaaBarrier(l, d.bad, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{d.badRb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint.Offset = UINT64(d.badSlot & 7) * 512;   // 256 was refused on odd slots by Windows 10 (GitHub #27)
        dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R32_UINT, 2, 1, 1, 256};
        D3D12_TEXTURE_COPY_LOCATION src{d.bad, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        src.SubresourceIndex = 0;
        l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        TaaBarrier(l, d.bad, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
        d.badSlot++;
    }
    if (wuFresh) TaaBarrier(l, g_wuLayer, kSrv, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (useDlss) TaaBarrier(l, d.outDlss, kSrv, kUav);
    TaaBarrier(l, d.outFinal, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyResource(img, d.outFinal);
    TaaBarrier(l, d.outFinal, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
    TaaBarrier(l, d.finalLow, kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    g_tmHud.End(l, tmH);
    g_tmUpscale.End(l, tmSlot);
    // pre-HUD stays readable until the next copy moves it to COPY_DEST (DlssPreHud)
    if (useDlss) g_dlWarpDepth = g_taa.depth;
    dev->Release();
}

// the performance summary's own running figures (xrhook takes them every report)
// the upscale stage's GPU time per eye picture (DLSS or FSR, the HUD and the copies), on average since the last call;
// xrhook keeps it with each performance window (Automatic weighs it against the game's own part)
bool DxPerfUpscaleTake(float* ms)
{
    LONG n = g_tmUpscale.perfN;
    bool have = n > 0;
    if (have) *ms = float(g_tmUpscale.perfSum / n);
    g_tmUpscale.perfSum = 0;
    g_tmUpscale.perfN = 0;
    return have;
}

bool DxPerfGpuTake(float* avg, unsigned* mx)
{
    LONG n = g_perfGpuN;
    bool have = n > 0;
    if (have) *avg = float(g_perfGpuSum / n), *mx = g_perfGpuMax;
    g_perfGpuSum = 0;
    g_perfGpuN = 0;
    g_perfGpuMax = 0;
    return have;
}

bool DxPerfTempTake(float* avg, float* mx)
{
    LONG n = g_gtN;
    bool have = n > 0;
    if (have) *avg = float(g_gtSum / n), *mx = g_gtMax;
    g_gtSum = 0;
    g_gtN = 0;
    g_gtMax = 0;
    return have;
}
