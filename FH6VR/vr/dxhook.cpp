// D3D12/DXGI hooks: IDXGISwapChain::Present / ResizeBuffers and
// ID3D12CommandQueue::ExecuteCommandLists.
//
// We build a throwaway device + queue + swapchain to learn the vtable addresses inside
// the system DXGI / D3D12 runtime DLLs, then redirect those shared vtable slots. Every
// object of those classes (including the game's) goes through us; FH4's own code and
// data are never touched. Requires ReShade's d3d12.dll proxy to be disabled.
#include <unordered_set>
#include <map>
#include <windows.h>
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
void GhCpuSample(int what);         // camhook.cpp (ghcpu.inc): 1 = submit thread, 2 = present thread
#define Log FxLog
void XrOnPresent(IDXGISwapChain* sc, ID3D12CommandQueue* gameQueue);   // xrhook.cpp
void XrFramePresentEnter();          // xrhook.cpp: frame timing for the 5 s report
void XrFrameMark(int bucket);
void XrFramePresentReturn();
void XrOnResize();
void DxGraveTick();   // below
void DxRetire(struct ID3D12Resource* r);   // below
void DxHudLayerGameResized(unsigned lw, unsigned lh);   // below (live render size)
void DxOutputResized(unsigned w, unsigned h);           // below (live headset image size)

volatile int g_foveated;   // 0 off, 1 quality, 2 balanced, 3 performance (gh6vr.ini foveated, Alt+F17)

namespace {

void TaaHold(ID3D12Resource* volatile* slot, ID3D12Resource* r);   // below (TaaJobRelease): held caches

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
volatile ULONGLONG g_menuBlurMs;   // last frame the menu background blur was drawn (heavy: 6+ binds of the 1/32 target)
volatile LONG g_blur8Binds;        // binds of the 1/32-size blur target in the frame being recorded
volatile LONG g_blurLast, g_blurMax;   // last frame's count / the most seen since the last report (log)
volatile ULONGLONG g_hudSquareMs;  // last frame a HUD dial/minimap target was drawn
SRWLOCK g_rtvLock = SRWLOCK_INIT;
std::unordered_map<SIZE_T, RtvInfo> g_rtv;      // RTV descriptor -> what it points at
std::unordered_map<SIZE_T, RtvInfo> g_dsv;      // DSV descriptor -> what it points at (frame capture)
UINT g_rtvInc, g_dsvInc;

volatile UINT g_rtW, g_rtH;                     // game swapchain = full render resolution
volatile DXGI_FORMAT g_scFmt;                   // game swapchain's format (DlssResources: the game's buffer is its kind)
// formats one CopyResource can go between (the same typeless group)
DXGI_FORMAT FmtKind(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
        return DXGI_FORMAT_R8G8B8A8_TYPELESS;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
        return DXGI_FORMAT_R10G10B10A2_TYPELESS;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT: case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
        return DXGI_FORMAT_R16G16B16A16_TYPELESS;
    default: return f;
    }
}
// DLSS bring-up counters (FH6, 2026-10-03), reported with the dlss status line
volatile LONG g_dcBind, g_dcNoSlot, g_dcSplit, g_dcDepth, g_dcPreCall, g_dcPreNoList, g_dcNoPre, g_dcNoDepth, g_dcNoCam, g_dcNoNgx;
ID3D12Resource* volatile g_backBuf[8];          // compared only, never used (FH6's swapchain has 6 buffers)
// FH6 runs through NVIDIA Streamline: the game draws into the interposer's proxy back buffers,
// which are NOT the swapchain buffers our Present hook sees (capture 2026-10-03: final targets
// ..C19FBA40 / ..C19F83E0, real buffers ..BDD9B040 ...). They are learnt from their barriers:
// the only full-size textures in the swapchain format that enter / leave the COMMON (presentable)
// layout (BbOnBarrier7).
ID3D12Resource* volatile g_gameBB[8];
volatile LONG g_gameBBNext;
bool IsBackBuf(ID3D12Resource* r)
{
    if (!r) return false;
    for (auto* b : g_backBuf)
        if (b == r) return true;
    for (auto* b : g_gameBB)
        if (b == r) return true;
    return false;
}

// --- HUD layer (hud_layer=1, with the upscaler) -------------------------------------------------
// FH6 draws its whole UI in one command list of its own, after the tone-map list (capture
// 2026-10-03). In 3D frames that list's back-buffer binds are redirected to a transparent
// texture of ours at the HEADSET size, with viewport and scissor scaled to match: the HUD is
// rasterized at full resolution with its own alpha instead of being rebuilt from
// final - pre-HUD at the render size. The tone-map list (the one that takes the back buffer
// out of the COMMON layout) is left alone. Menus / flat frames keep the HUD in the back buffer.
// Tag layer: the world-space UI (name tags, markers) at the game size - see tools/patch_tag_layer_fh6.py
ID3D12Resource* volatile g_wuLayer;
D3D12_CPU_DESCRIPTOR_HANDLE g_wuRtv;
volatile LONG g_wuOn = 1;          // gh6vr.ini tag_layer (re-read every 5 s)
volatile LONG g_wuRedirs, g_wuUsed;
volatile LONG64 g_wuExecAt = -1;   // g_totalPresents when a list that redrew the tag layer was last executed
struct UiList {
    ID3D12GraphicsCommandList* volatile list;
    bool redirected, cleared;
    bool wRedirected, wCleared;  // the same for the tag layer
    UINT nvp, nsc;
    D3D12_VIEWPORT vp[16];
    D3D12_RECT sc[16];
};
UiList g_uiLists[16];
// FH6 sets one full-screen viewport at the start of its UI list (on another thread than the one
// that later binds the back buffer) and never again - everything is placed by matrices, also
// when it draws its dials into small off-screen textures in the same list (log 2026-10-03).
// So the last viewport / scissor is remembered per list (hashed), whatever thread set it.
struct UiLastView { ID3D12GraphicsCommandList* list; UINT nvp, nsc; D3D12_VIEWPORT vp[16]; D3D12_RECT sc[16]; };
UiLastView g_uiLastView[256];
inline UiLastView& UiLastSlot(ID3D12GraphicsCommandList* cl)
{
    return g_uiLastView[(reinterpret_cast<uintptr_t>(cl) >> 4) & 255];
}
// FH6's UI renderer sets its projection twice while a UI list is recorded: fov 2.3 for the
// world-space UI (name tags, checkpoint markers - tested against the scene depth by pixel
// position, so they must stay on the game's pixel grid), then fov 0.5 for the flat HUD
// (frame captures 2026-10-03). Only the flat phase goes into the layer.
thread_local float t_uiFov;
volatile LONG g_uiWorldBinds;
thread_local ID3D12GraphicsCommandList* t_tonemapList;   // the list this thread saw taking the back buffer from COMMON
ID3D12Resource* volatile g_uiLayer;
ID3D12DescriptorHeap* g_uiHeap;
D3D12_CPU_DESCRIPTOR_HANDLE g_uiRtv;
volatile bool g_uiReady;
bool g_uiOn = true;            // gh6vr.ini hud_layer
int g_uiAlpha = 1;             // gh6vr.ini hud_layer_alpha: 0 additive, 1 the layer's alpha, 2 its square root
UINT g_uiW, g_uiH, g_uiLW, g_uiLH;
void UiLayerCreate(ID3D12Device* dev, UINT w, UINT h, UINT lw, UINT lh, DXGI_FORMAT fmt);   // below
volatile ULONGLONG g_uiRedirMs;
extern volatile LONG64 g_totalPresents;
volatile LONG64 g_uiExecAt = -1;   // g_totalPresents when a list that redrew the HUD layer was last executed
volatile LONG g_uiRedirs, g_uiNoSlot, g_uiComposites, g_uiTmClears;
volatile ULONGLONG g_uiTmClearMs;   // last wipe of the layer by the tone-map list
volatile LONG g_uiLogLeft = 120;   // bring-up: UI list events logged (the capture hotkey re-arms it)
#define UILOG(...) do { if (g_uiLogLeft > 0 && InterlockedDecrement(&g_uiLogLeft) >= 0) Log(__VA_ARGS__); } while (0)
using RSViewFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*);
using RSScisFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*);
RSViewFn o_RSViewports;
RSScisFn o_RSScissors;
constexpr int SLOT_RSVIEWPORTS = 21, SLOT_RSSCISSORS = 22;
void STDMETHODCALLTYPE Hook_RSViewports(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_VIEWPORT* v);
void STDMETHODCALLTYPE Hook_RSScissors(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RECT* r);
// Every D3D12 command list carries its OWN vtable (inside the object), and the runtime fills the
// hot slots - draws, viewports, scissors, pipeline state - with the GPU driver's entry points
// (read live from FH6, 2026-10-03: slots 21 / 22 -> nvwgf2umx.dll). The hooks in the shared
// vtable are copied into it for the slower calls (binds, clears, barriers, Reset) but never for
// these two, so the game's viewport calls went unseen and its game-size viewport put the HUD in
// the top-left 2/3 of the layer. The UI lists' own vtables are patched instead, when a list is
// first claimed and again after each Reset; the driver's functions are kept per list.
struct UiVt { ID3D12GraphicsCommandList* volatile list; RSViewFn vp; RSScisFn sc; ULONGLONG stamp; };   // stamp: last patched
volatile LONG g_uiVtTakeovers;   // lists that found the table full around their place and took over an old entry
constexpr unsigned kUiVt = 4096;   // FH6 rotates through a large pool of lists (64 filled within a second)
UiVt g_uiVt[kUiVt];
inline unsigned UiVtHash(ID3D12GraphicsCommandList* cl)
{
    uintptr_t x = reinterpret_cast<uintptr_t>(cl) >> 4;
    return unsigned((x ^ (x >> 12) ^ (x >> 24)) & (kUiVt - 1));
}
volatile LONG g_uiVtPatched, g_uiVpCalls;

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
    if (InterlockedIncrement(&g_uiVtPatched) <= 12)
        Log("hud layer: list %p has its own vtable, viewport / scissor slots patched (driver %p / %p)", (void*)cl, (void*)e->vp, (void*)e->sc);
}

// Without the upscaler (hud_layer at the game's own size) the game's buffers are kept apart
// from g_gameBB, so nothing the temporal AA does with back buffers changes.
ID3D12Resource* volatile g_uiBB[8];
volatile LONG g_uiBBNext;
bool IsGameBB(ID3D12Resource* r)
{
    if (!r) return false;
    for (auto* b : g_gameBB)
        if (b == r) return true;
    for (auto* b : g_uiBB)
        if (b == r) return true;
    return false;
}

bool AnyUiBB()   // a game back buffer was learnt without the upscaler (the frame is not drawn straight into the swapchain)
{
    for (auto* b : g_uiBB)
        if (b) return true;
    return false;
}

// A game back buffer that never went through COMMON while BbOnBarrier7 knew the size (a player's FH6, log 10 of
// 2026-10-27: two buffers, one per eye, only one learnt -> the HUD reached the headset for one eye and the flat
// picture for the other). It is taken in at its UI bind when it looks exactly like one already known.
extern volatile bool g_dlssOn;
volatile LONG g_scBinds;   // back-buffer binds that were a swapchain buffer (5 s)
bool IsOrLikeGameBB(ID3D12Resource* r)
{
    if (!r) return false;
    if (IsGameBB(r)) return true;
    // the swapchain's own buffers count too: a player's FH6 (2 swapchain buffers, 1 game back buffer learnt) drew every
    // other frame straight into one, HUD included -> the HUD twice in one eye and on the monitor (log 12, 2026-10-28)
    for (auto* b : g_backBuf)
        if (b == r) {
            InterlockedIncrement(&g_scBinds);
            return true;
        }
    ID3D12Resource* known = nullptr;
    for (auto* b : g_gameBB)
        if (b) { known = b; break; }
    if (!known)
        for (auto* b : g_uiBB)
            if (b) { known = b; break; }
    if (!known) return false;
    static volatile LONG nTaken;
    if (nTaken >= 4) return false;
    D3D12_RESOURCE_DESC k = known->GetDesc(), d = r->GetDesc();
    if (d.Dimension != k.Dimension || d.Width != k.Width || d.Height != k.Height || d.Format != k.Format ||
        d.Flags != k.Flags || d.SampleDesc.Count != k.SampleDesc.Count || d.MipLevels != k.MipLevels)
        return false;
    if (InterlockedIncrement(&nTaken) > 4) return false;
    if (g_dlssOn) {
        LONG slot = (InterlockedIncrement(&g_gameBBNext) - 1) & 7;
        g_gameBB[slot] = r;
    } else {
        LONG slot = (InterlockedIncrement(&g_uiBBNext) - 1) & 7;
        g_uiBB[slot] = r;
    }
    Log("dlss: game back buffer %p (%llux%u format %u) taken at its UI bind - like %p", (void*)r, d.Width, d.Height,
        UINT(d.Format), (void*)known);
    return true;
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
            UiLastView& lv = UiLastSlot(cl);
            if (lv.list == cl) {   // the viewport / scissor this list already has
                u.nvp = lv.nvp;
                u.nsc = lv.nsc;
                memcpy(u.vp, lv.vp, sizeof(u.vp));
                memcpy(u.sc, lv.sc, sizeof(u.sc));
            }
            UiPatchList(cl, true);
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

// history_census=1 (gh6vr.ini, read at start): every texture the game makes a render-target or unordered-access view of,
// once each, with size / format / mips / flags - SSR's "last frame" images never pass through barriers (2026-11-07), so
// find them by what they are. Up to 400 lines.
bool g_census;
void DescOnUAV(ID3D12Resource* r, D3D12_CPU_DESCRIPTOR_HANDLE h);   // below (history_diag=3)
void DescOnCopySimple(UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type);
volatile LONG g_censusLines;
SRWLOCK g_censusLock = SRWLOCK_INIT;
std::unordered_map<ID3D12Resource*, int> g_censusSeen;
void CensusNote(ID3D12Resource* res, const char* kind, UINT mip)
{
    if (!g_census || !res || g_censusLines >= 400) return;
    D3D12_RESOURCE_DESC d = res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width < 512) return;
    AcquireSRWLockExclusive(&g_censusLock);
    int& seen = g_censusSeen[res];
    int bit = kind[0] == 'U' ? 1 : 2;
    bool fresh = !(seen & bit);
    seen |= bit;
    ReleaseSRWLockExclusive(&g_censusLock);
    if (!fresh) return;
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    bool committed = SUCCEEDED(res->GetHeapProperties(&hp, &hf));
    InterlockedIncrement(&g_censusLines);
    Log("census %s %p %llux%u fmt %d mips %u arr %u flags 0x%x mip %u %s", kind, (void*)res, d.Width, d.Height, int(d.Format), d.MipLevels,
        d.DepthOrArraySize, unsigned(d.Flags), mip, committed ? "committed" : "placed (heap)");
}
using CreateUAVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*,
                                             D3D12_CPU_DESCRIPTOR_HANDLE);
CreateUAVFn o_CreateUAV;
constexpr int SLOT_CREATEUAV = 19;
void STDMETHODCALLTYPE Hook_CreateUAV(ID3D12Device* d, ID3D12Resource* res, ID3D12Resource* counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc,
                                      D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateUAV(d, res, counter, desc, h);
    static GhStackSlot slot = {"CreateUnorderedAccessView", kGhStackNeedSmall};
    if (!GhStackLow(slot) && g_census)
        CensusNote(res, "UAV", desc && desc->ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D ? desc->Texture2D.MipSlice : 0);
    DescOnUAV(res, h);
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
    if (g_census && !GhStackLow(slot))
        CensusNote(res, "RTV", desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D ? desc->Texture2D.MipSlice : 0);
    if (!GhStackLow(slot)) HookPost_CreateRTV(d, res, desc, h);
}

__declspec(noinline) void STDMETHODCALLTYPE HookPost_CopyDescSimple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                           D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    DescOnCopySimple(n, dst, src, type);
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

// car exposure (ghcarexpo.inc, below): descriptors of the exposure pass's texture followed through copies; its barriers
extern volatile LONG g_ceDescN;
void CeNoteCopy(UINT n, SIZE_T dst, SIZE_T src);
void CeBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);
void CeBarrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g);

void STDMETHODCALLTYPE Hook_CopyDescSimple(ID3D12Device* d, UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst,
                                           D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (g_rtvResync && type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV) {   // OpenXR Toolkit (see RtvResyncPre)
        static GhStackSlot rslot = {"CopyDescriptorsSimple (OpenXR Toolkit)", kGhStackNeedSmall};
        if (!GhStackLow(rslot)) RtvResyncPre(d, n, dst, src);
    }
    o_CopyDescSimple(d, n, dst, src, type);   // the driver with only this small frame under it
    static GhStackSlot slot = {"CopyDescriptorsSimple", kGhStackNeedSmall};
    if (!GhStackLow(slot)) {
        HookPost_CopyDescSimple(d, n, dst, src, type);
        if (type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && g_ceDescN) CeNoteCopy(n, dst.ptr, src.ptr);   // (car exposure)
    }
}


// --- frame capture (temporal AA groundwork, logging only) ---------------------------------
// A few times per session, two consecutive stereo frames (one per eye) are recorded: every
// render-target bind (targets, sizes, formats, MSAA, depth buffer), depth / colour clears
// (the depth clear value tells reversed-Z), MSAA resolves, the UI renderer's projection
// calls (where the HUD starts) and the order command lists were executed. Written to
// gh6vr_frames.log. Nothing is changed.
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

void TaaOnResolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src);   // below
ID3D12Resource* volatile g_fh6MainScene;   // FH6: G-buffer render target 0 (the scene TAA works on)
ID3D12Resource* volatile g_fh6MainDepth;   // and its depth (Hook_OMSetRT)
extern volatile bool g_taaWantDepth;          // below (FH6 depth from barriers)
extern ID3D12Resource* volatile g_taaBarrierDepth;
bool IsMsaaSceneDepth(ID3D12Resource* r);
void TaaOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);        // below

enum CapType : uint8_t { CAP_BIND, CAP_CLEAR_DSV, CAP_CLEAR_RTV, CAP_RESOLVE, CAP_EXEC, CAP_UI, CAP_PRESENT, CAP_BARRIER,
                         CAP_EBARRIER };
struct CapEv {
    CapType type;
    DWORD tid;
    void* list;
    void* a;                 // bind: RT0 resource; clears: resource; resolve: src; exec: queue
    void* b;                 // bind: depth resource; resolve: dst
    UINT w, h, fmt, samples, n;
    UINT dw, dh, dfmt, dsamples;
    float f[4];
    void* more[7];           // bind: render targets 1..7
    UINT moreFmt[7];
};
constexpr LONG kCapMax = 32768;
CapEv* g_cap;                          // allocated at the first capture
volatile LONG g_capN;
volatile bool g_capOn;
int g_capFramesLeft, g_capDone;
LONG64 g_stereoPresents;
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
             const D3D12_CPU_DESCRIPTOR_HANDLE* dsv, BOOL single = FALSE)
{
    CapEv* e = CapNew(CAP_BIND, cl);
    if (!e) return;
    e->n = n;
    RtvInfo ri{};
    if (n && rts && LookupView(g_rtv, rts[0].ptr, &ri)) {
        e->a = ri.res;
        e->w = ri.w, e->h = ri.h, e->fmt = ri.fmt, e->samples = ri.samples;
    }
    for (UINT i = 1; i < n && i < 8 && rts; i++) {
        SIZE_T h = single ? rts[0].ptr + SIZE_T(i) * g_rtvInc : rts[i].ptr;
        RtvInfo r2{};
        e->more[i - 1] = nullptr, e->moreFmt[i - 1] = 0;
        if (LookupView(g_rtv, h, &r2)) e->more[i - 1] = r2.res, e->moreFmt[i - 1] = r2.fmt;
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
void SeqLegacy(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b);       // below

__declspec(noinline) void STDMETHODCALLTYPE HookPost_Barrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    CeBarrier(cl, n, b);   // (car exposure: the exposure pass's texture moved on)
    TaaOnBarrier(cl, n, b);
    SeqLegacy(cl, n, b);
    if (g_taaWantDepth && b) {
        for (UINT i = 0; i < n; i++) {
            ID3D12Resource* r = b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b[i].Transition.pResource : nullptr;
            if (r && IsMsaaSceneDepth(r)) {
                TaaHold(&g_taaBarrierDepth, r);
                g_taaWantDepth = false;
                Log("taa: MSAA scene depth %p (from a barrier)", (void*)r);
                break;
            }
        }
    }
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

void STDMETHODCALLTYPE Hook_Barrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    o_Barrier(cl, n, b);   // the driver with only this small frame under it
    static GhStackSlot slot = {"ResourceBarrier", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_Barrier(cl, n, b);
}

// FH6 uses Enhanced Barriers (ID3D12GraphicsCommandList7::Barrier, vtable slot 80): its frame had
// only 12 legacy ResourceBarrier calls, none on a full-resolution image (capture 2026-10-03).
// Logged for now (layouts / access / sync of full-resolution textures); TAA detection follows.
using Barrier7Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList7*, UINT32, const D3D12_BARRIER_GROUP*);
Barrier7Fn o_Barrier7;
constexpr int SLOT_BARRIER7 = 80;
void TaaOnBarrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g);   // below
void BbOnBarrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g);    // below

// One Enhanced Barrier on a whole texture (all mips / planes), straight to the runtime.
void EBarrier(ID3D12GraphicsCommandList7* l, ID3D12Resource* r, D3D12_BARRIER_LAYOUT lb, D3D12_BARRIER_LAYOUT la,
              D3D12_BARRIER_SYNC sb, D3D12_BARRIER_SYNC sa, D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_ACCESS aa)
{
    D3D12_TEXTURE_BARRIER t{};
    t.SyncBefore = sb;
    t.SyncAfter = sa;
    t.AccessBefore = ab;
    t.AccessAfter = aa;
    t.LayoutBefore = lb;
    t.LayoutAfter = la;
    t.pResource = r;
    t.Subresources.IndexOrFirstMipLevel = 0xffffffffu;   // all subresources
    D3D12_BARRIER_GROUP grp{};
    grp.Type = D3D12_BARRIER_TYPE_TEXTURE;
    grp.NumBarriers = 1;
    grp.pTextureBarriers = &t;
    o_Barrier7(l, 1, &grp);
}

// history_diag=1 (gh6vr.ini, live via camhook): which textures does the game READ in a frame before writing them - its
// "last frame" images (TAA, SSR history, previous scene colour ...)? In VR those hold the other eye's frame. Per texture:
// frames seen, frames whose first Enhanced Barrier leads to a read with defined contents. Top ones every 5 s, 3 reports.
volatile bool g_histDiag;
volatile int g_histMode;   // 2 = the sequence log below
struct HistInfo { UINT64 w; UINT h; UINT16 mips, depth; DXGI_FORMAT fmt; D3D12_RESOURCE_FLAGS flags; LONG64 lastFrame; LONG frames, firstRead; int lb, la; };
std::unordered_map<ID3D12Resource*, HistInfo> g_hist;
SRWLOCK g_histLock = SRWLOCK_INIT;
// history_diag=2: every barrier on RGBA16F UAV textures (the SSR formats) and every ExecuteCommandLists, in order, for two
// render frames (after a short wait): which buffer is written, which is read, in which list.
LONG64 g_seqStart = -1;
volatile LONG g_seqLines;
bool SeqOn(LONG64* frameOut)
{
    if (g_histMode != 2 || g_seqLines > 3000) return false;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return false;
    LONG64 f = LONG64(e.frameNo);
    if (g_seqStart < 0) g_seqStart = f + 30;
    *frameOut = f;
    return f >= g_seqStart && f <= g_seqStart + 1;
}
bool SeqTex(ID3D12Resource* r, D3D12_RESOURCE_DESC* d)
{
    if (!r) return false;
    *d = r->GetDesc();
    // round 2 (census 2026-11-07): the textures with mip chains - a quarter-size R11G11B10 colour pyramid (SSR's previous
    // frame colour?) and a half-size R32F depth pyramid - plus R11G11B10 / RGBA16F at render size and half size
    return d->Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d->Width >= 640 &&
           ((d->MipLevels > 1 && d->Width <= 3000) ||
            (d->Format == DXGI_FORMAT_R11G11B10_FLOAT && (d->Width == g_rtW || d->Width == g_rtW / 2)));
}
void Seq7(ID3D12GraphicsCommandList* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    LONG64 f;
    if (!g || !SeqOn(&f)) return;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            D3D12_RESOURCE_DESC d;
            if (!SeqTex(t.pResource, &d)) continue;
            InterlockedIncrement(&g_seqLines);
            Log("seq F%lld list %p thr %lu: %p %llux%u fmt %d mips %u layout %d -> %d access 0x%x -> 0x%x sync 0x%x -> 0x%x sub 0x%x flags %d", f, (void*)cl,
                GetCurrentThreadId(), (void*)t.pResource, d.Width, d.Height, int(d.Format), d.MipLevels, int(t.LayoutBefore), int(t.LayoutAfter), unsigned(t.AccessBefore),
                unsigned(t.AccessAfter), unsigned(t.SyncBefore), unsigned(t.SyncAfter), t.Subresources.IndexOrFirstMipLevel, int(t.Flags));
        }
    }
}
void SeqLegacy(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    LONG64 f;
    if (!b || !SeqOn(&f)) return;
    for (UINT i = 0; i < n; i++) {
        ID3D12Resource* r = b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION ? b[i].Transition.pResource
                            : b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV  ? b[i].UAV.pResource : nullptr;
        D3D12_RESOURCE_DESC d;
        if (!SeqTex(r, &d)) continue;
        InterlockedIncrement(&g_seqLines);
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_UAV)
            Log("seq F%lld list %p thr %lu: %p %llux%u LEGACY UAV barrier", f, (void*)cl, GetCurrentThreadId(), (void*)r, d.Width, d.Height);
        else
            Log("seq F%lld list %p thr %lu: %p %llux%u LEGACY state 0x%x -> 0x%x", f, (void*)cl, GetCurrentThreadId(), (void*)r, d.Width, d.Height,
                unsigned(b[i].Transition.StateBefore), unsigned(b[i].Transition.StateAfter));
    }
}
void SeqExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    LONG64 f;
    if (!SeqOn(&f) || !lists) return;
    char s[600];
    int len = 0;
    for (UINT i = 0; i < n && len < 560; i++) len += sprintf_s(s + len, sizeof(s) - len, " %p", (void*)lists[i]);
    InterlockedIncrement(&g_seqLines);
    Log("seq F%lld EXEC queue %p:%s", f, (void*)q, s);
}

// hist_swap=1/2/3 (gh6vr.ini, live): per-eye copies of one of FH6's "last frame" images (2026-11-07 barrier log). Frames
// alternate eyes, so the image a frame leaves behind is read by the OTHER eye's next frame. At the image's last change back
// to shader-resource in a frame (the count learned from the frame before), in the game's own command list: save it for this
// eye, and put back the other eye's copy from the frame before - so the next frame (the other eye) reads its own last image.
//   1 = the full-size R11G11B10 image the scene is COPIED into each frame (previous scene colour?)
//   2 = the quarter-size R11G11B10 colour pyramid (10 mips)
//   3 = the full-size R32F depth pyramid pair (8 mips, alternating)
volatile int g_histSwap;
struct SwapGroup {
    ID3D12Resource* stash[2];
    LONG64 stashFrame[2];
    LONG64 curFrame;
    int countNow, countLast;
    ID3D12Resource* copyTarget;   // group 1: learned from its COPY_DEST barrier
};
SwapGroup g_swap[4];
SRWLOCK g_swapLock = SRWLOCK_INIT;
volatile LONG g_swapDone[4], g_swapSaved[4], g_swapSkip[4];
int SwapGroupOf(ID3D12Resource* r, const D3D12_RESOURCE_DESC& d, const D3D12_TEXTURE_BARRIER& t)
{
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || !g_rtW) return 0;
    if (d.Format == DXGI_FORMAT_R11G11B10_FLOAT && d.Width == g_rtW && d.MipLevels == 1) {
        if (t.LayoutAfter == D3D12_BARRIER_LAYOUT_COPY_DEST && t.LayoutBefore == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE) g_swap[1].copyTarget = r;
        return r == g_swap[1].copyTarget ? 1 : 0;
    }
    if (d.Format == DXGI_FORMAT_R11G11B10_FLOAT && d.Width == g_rtW / 4 && d.MipLevels >= 8) return 2;
    if (d.Format == DXGI_FORMAT_R32_FLOAT && d.Width == g_rtW && d.MipLevels >= 6) return 3;
    return 0;
}
// hist_swap=4: hist_swap=1 fixed the water but reversed the eyes (2026-11-07): the scene copy is read twice - later in
// its own frame (on the way to the picture) and by SSR in the next frame. So swap at the START of the next frame instead:
// at the frame's first discard of a half-size R11G11B10 scratch image (the SSR section begins), the copy holds the frame
// before's final image (the other eye): save it for that eye, put back this eye's own from two frames ago.
// hist_extra (gh6vr.ini, live, with hist_swap=4): bit 1 = also the quarter-size colour pyramid, bit 2 = also the
// depth pyramid pair's member written in the frame before. hist_swap=4 + the camera half gave split-second moments of
// a correct reflection (2026-11-07): SSR probably smooths over time in one more buffer that still holds the other eye.
volatile int g_histExtra;
struct XTarget { ID3D12Resource* stash[2]; LONG64 stashFrame[2]; };
XTarget g_xt[3];
ID3D12Resource* volatile g_pyr;
ID3D12Resource* g_hizRes[2];
LONG64 g_hizFrame[2] = {-10, -10};
volatile LONG g_xtSwaps[3];

void XTrack(const D3D12_TEXTURE_BARRIER& t, const D3D12_RESOURCE_DESC& d)
{
    if (!g_rtW || d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) return;
    if (d.Format == DXGI_FORMAT_R11G11B10_FLOAT && d.Width == g_rtW / 4 && d.MipLevels >= 8) g_pyr = t.pResource;
    if (d.Format == DXGI_FORMAT_R32_FLOAT && d.Width == g_rtW && d.MipLevels >= 6 && t.LayoutAfter == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS) {
        EyeRender e;
        if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
        LONG64 f = LONG64(e.frameNo);
        int slot = g_hizRes[0] == t.pResource ? 0 : g_hizRes[1] == t.pResource ? 1 : (g_hizFrame[0] <= g_hizFrame[1] ? 0 : 1);
        g_hizRes[slot] = t.pResource;
        g_hizFrame[slot] = f;
    }
}

// at frame F (eye) the image holds frame F-1's (the other eye's): keep it for that eye, put back this eye's from F-2
void SwapOne(ID3D12GraphicsCommandList7* cl, ID3D12Resource* r, XTarget& x, LONG64 frame, int eye)
{
    D3D12_RESOURCE_DESC rd = r->GetDesc();
    for (int q = 0; q < 2; q++) {
        if (x.stash[q]) {
            D3D12_RESOURCE_DESC a = x.stash[q]->GetDesc();
            if (a.Width != rd.Width || a.Height != rd.Height || a.Format != rd.Format || a.MipLevels != rd.MipLevels) x.stash[q] = nullptr;
        }
        if (!x.stash[q]) {
            ID3D12Device* dev = nullptr;
            if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev)))) return;
            D3D12_RESOURCE_DESC sd = rd;
            sd.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&x.stash[q]))))
                x.stash[q] = nullptr;
            dev->Release();
            x.stashFrame[q] = -10;
            Log("hist swap: extra stash %d %s (%llux%u fmt %d mips %u)", q, x.stash[q] ? "ready" : "FAILED", rd.Width, rd.Height, int(rd.Format),
                rd.MipLevels);
            if (!x.stash[q]) return;
        }
    }
    ID3D12Resource* prevEye = x.stash[eye ^ 1];
    ID3D12Resource* mine = x.stash[eye];
    bool restore = x.stashFrame[eye] == frame - 2;
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
    cl->CopyResource(prevEye, r);
    EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
             D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
    x.stashFrame[eye ^ 1] = frame - 1;
    if (restore) {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
        EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
        cl->CopyResource(r, mine);
        EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
    } else {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
    }
}

void XSwapExtras(ID3D12GraphicsCommandList7* cl, LONG64 frame, int eye)   // called at the hist_swap=4 anchor, lock held
{
    int ex = g_histExtra;
    if ((ex & 1) && g_pyr) {
        SwapOne(cl, g_pyr, g_xt[1], frame, eye);
        InterlockedIncrement(&g_xtSwaps[1]);
    }
    if (ex & 2) {
        // the member the frame before wrote (this frame reads it as the previous depth); if this frame already wrote one, the other
        ID3D12Resource* m = g_hizFrame[0] == frame - 1 ? g_hizRes[0] : g_hizFrame[1] == frame - 1 ? g_hizRes[1] : nullptr;
        if (m) {
            SwapOne(cl, m, g_xt[2], frame, eye);
            InterlockedIncrement(&g_xtSwaps[2]);
        }
    }
}

LONG64 g_anchorFrame = -1;
void HistSwapAnchor(ID3D12GraphicsCommandList7* cl, const D3D12_TEXTURE_BARRIER& t, const D3D12_RESOURCE_DESC& d)
{
    SwapGroupOf(t.pResource, d, t);   // learns the scene copy (its COPY_DEST barrier)
    if (d.Format != DXGI_FORMAT_R11G11B10_FLOAT || d.Width != g_rtW / 2 || t.LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED) return;
    ID3D12Resource* r = g_swap[1].copyTarget;
    if (!r) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    LONG64 frame = LONG64(e.frameNo);
    int eye = e.eye & 1;
    AcquireSRWLockExclusive(&g_swapLock);
    if (frame == g_anchorFrame) {
        ReleaseSRWLockExclusive(&g_swapLock);
        return;
    }
    g_anchorFrame = frame;
    SwapGroup& s = g_swap[1];
    D3D12_RESOURCE_DESC rd = r->GetDesc();
    for (int q = 0; q < 2; q++) {
        if (s.stash[q]) {
            D3D12_RESOURCE_DESC a = s.stash[q]->GetDesc();
            if (a.Width != rd.Width || a.Height != rd.Height || a.Format != rd.Format) s.stash[q] = nullptr, s.stashFrame[q] = -10;
        }
        if (!s.stash[q]) {
            ID3D12Device* dev = nullptr;
            if (SUCCEEDED(cl->GetDevice(IID_PPV_ARGS(&dev)))) {
                D3D12_RESOURCE_DESC sd = rd;
                sd.Flags = D3D12_RESOURCE_FLAG_NONE;
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s.stash[q]))))
                    s.stash[q] = nullptr;
                dev->Release();
                s.stashFrame[q] = -10;
                Log("hist swap: scene copy stash %d %s (%llux%u)", q, s.stash[q] ? "ready" : "FAILED", rd.Width, rd.Height);
            }
        }
    }
    ID3D12Resource* prevEye = s.stash[eye ^ 1];   // the frame before was the other eye
    ID3D12Resource* mine = s.stash[eye];
    if (!prevEye || !mine) {
        ReleaseSRWLockExclusive(&g_swapLock);
        return;
    }
    bool restore = s.stashFrame[eye] == frame - 2;
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
    cl->CopyResource(prevEye, r);
    EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
             D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
    s.stashFrame[eye ^ 1] = frame - 1;
    InterlockedIncrement(&g_swapSaved[1]);
    if (restore) {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
        EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
        cl->CopyResource(r, mine);
        EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        InterlockedIncrement(&g_swapDone[1]);
    } else {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        InterlockedIncrement(&g_swapSkip[1]);
    }
    XSwapExtras(cl, frame, eye);
    ReleaseSRWLockExclusive(&g_swapLock);
}

// hist_swap=5: hist_swap=4 swapped every frame but after SSR had read the copy (water still doubled, 2026-11-07), so SSR
// reads it at the very start of the frame. Swap at the frame boundary instead: our own small command list, submitted
// right before the first ExecuteCommandLists of each new render frame on the queue that runs the scene copy's lists.
ID3D12GraphicsCommandList* volatile g_swapCopyList;   // a game list that touched the scene copy (finds the queue)
ID3D12CommandQueue* volatile g_swapQueue;
struct SwapSubmit {
    ID3D12CommandAllocator* alloc[4];
    UINT64 allocFence[4];
    ID3D12GraphicsCommandList7* list;
    ID3D12Fence* fence;
    UINT64 fenceVal;
    HANDLE ev;
    UINT idx;
    bool failed;
    LONG64 lastFrame = -1;
} g_ss;
volatile LONG g_ssRuns, g_ssNoQueue;

void HistSwapAtExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    ID3D12Resource* r = g_swap[1].copyTarget;
    if (g_histSwap != 5 || !r || !lists || g_ss.failed) return;
    if (!g_swapQueue) {
        for (UINT i = 0; i < n; i++)
            if (lists[i] == g_swapCopyList) {
                g_swapQueue = q;
                Log("hist swap: the scene copy's queue is %p", (void*)q);
            }
        return;
    }
    if (q != g_swapQueue) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    LONG64 frame = LONG64(e.frameNo);
    if (frame == g_ss.lastFrame) return;
    g_ss.lastFrame = frame;
    int eye = e.eye & 1;
    ID3D12Device* dev = nullptr;
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&dev)))) return;
    if (!g_ss.list) {
        bool ok = true;
        for (int i = 0; i < 4 && ok; i++)
            ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_ss.alloc[i])));
        ID3D12GraphicsCommandList* l = nullptr;
        ok = ok && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_ss.alloc[0], nullptr, IID_PPV_ARGS(&l))) &&
             SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&g_ss.list))) && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ss.fence)));
        if (l) l->Release();
        if (ok) {
            g_ss.list->Close();
            g_ss.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        Log("hist swap: frame-start command list %s", ok ? "ready" : "FAILED");
        if (!ok) {
            g_ss.failed = true;
            dev->Release();
            return;
        }
    }
    // the stashes (as hist_swap=4)
    SwapGroup& s = g_swap[1];
    D3D12_RESOURCE_DESC rd = r->GetDesc();
    for (int q2 = 0; q2 < 2; q2++) {
        if (s.stash[q2]) {
            D3D12_RESOURCE_DESC a = s.stash[q2]->GetDesc();
            if (a.Width != rd.Width || a.Height != rd.Height || a.Format != rd.Format) s.stash[q2] = nullptr, s.stashFrame[q2] = -10;
        }
        if (!s.stash[q2]) {
            D3D12_RESOURCE_DESC sd = rd;
            sd.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&s.stash[q2]))))
                s.stash[q2] = nullptr;
            s.stashFrame[q2] = -10;
            Log("hist swap: scene copy stash %d %s (%llux%u)", q2, s.stash[q2] ? "ready" : "FAILED", rd.Width, rd.Height);
        }
    }
    dev->Release();
    ID3D12Resource* prevEye = s.stash[eye ^ 1];
    ID3D12Resource* mine = s.stash[eye];
    if (!prevEye || !mine) return;
    UINT ai = g_ss.idx++ % 4;
    if (g_ss.fence->GetCompletedValue() < g_ss.allocFence[ai]) {
        g_ss.fence->SetEventOnCompletion(g_ss.allocFence[ai], g_ss.ev);
        WaitForSingleObject(g_ss.ev, 100);
    }
    g_ss.alloc[ai]->Reset();
    ID3D12GraphicsCommandList7* cl = g_ss.list;
    cl->Reset(g_ss.alloc[ai], nullptr);
    bool restore = s.stashFrame[eye] == frame - 2;
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
    cl->CopyResource(prevEye, r);
    EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
             D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
    s.stashFrame[eye ^ 1] = frame - 1;
    InterlockedIncrement(&g_swapSaved[1]);
    if (restore) {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
        EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
        cl->CopyResource(r, mine);
        EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        InterlockedIncrement(&g_swapDone[1]);
    } else {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        InterlockedIncrement(&g_swapSkip[1]);
    }
    if (GhCloseList(cl, "the mod's list from HistSwapAtExec")) {   // GitHub #27
        ID3D12CommandList* one[] = {cl};
        o_Exec(q, 1, one);
        GhDevCheck("the mod's list from HistSwapAtExec");
    }
    q->Signal(g_ss.fence, ++g_ss.fenceVal);
    g_ss.allocFence[ai] = g_ss.fenceVal;
}

// hist_swap=13 (2026-11-11, from the shot with the real GPU order): a frame is ONE big submission (33-35 lists: shadows,
// SSGI, F++ composite, the scene copy) followed by small ones (bloom + colour pyramid, final combine). So right before
// the big submission everything of the frame before has run and nothing of this frame has: our own list, submitted
// there, saves the scene copy (the other eye's) and puts back this eye's from two submissions ago - the image itself,
// so every way a shader reaches it (tables or heap indices) sees it. No frame numbers from the frame queue: the eye is
// the parity of our own count of big submissions (the queue's frame runs ahead / behind at both ends of a frame, which is
// what broke hist_swap=4 / 5 and the first hist_swap=9). hist_extra bit 1: the colour pyramid too.
struct S13State { ID3D12Resource* scene; ID3D12Resource* pyr; LONG64 count; };
S13State g_s13;
XTarget g_x13[2];
volatile LONG g_s13Runs;
void S13AtExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    // hist_swap=15 (2026-11-11): the black probe on the colour pyramid (hist_swap=14, class 9) removed the second
    // reflection - GrayHorizon: "9 did it". This is the same thing done to the image itself, with nothing of the pass tracing:
    // at the frame start the pyramid the frame before built (the other eye's) is overwritten with a black one, so whatever
    // reads it this frame, by whatever route, adds nothing. Works with history_diag=0.
    int mode = g_histSwap;
    ID3D12Resource* r = mode == 15 ? g_s13.pyr : g_s13.scene;
    if ((mode != 13 && mode != 15) || n < 16 || !r || !lists || g_ss.failed) return;
    ID3D12Device* dev = nullptr;
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&dev)))) return;
    static ID3D12Resource* blank15;
    if (mode == 15) {
        D3D12_RESOURCE_DESC rd = r->GetDesc();
        if (blank15) {
            D3D12_RESOURCE_DESC bd = blank15->GetDesc();
            if (bd.Width != rd.Width || bd.Height != rd.Height || bd.MipLevels != rd.MipLevels) blank15 = nullptr;   // (leaked: a test switch)
        }
        if (!blank15) {
            rd.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&blank15)))) blank15 = nullptr;
            Log("hist15: black pyramid %s (%llux%u, %u mips) for %p", blank15 ? "ready" : "FAILED", rd.Width, rd.Height, rd.MipLevels, (void*)r);
        }
        if (!blank15) {
            dev->Release();
            return;
        }
    }
    if (!g_ss.list) {
        bool ok = true;
        for (int i = 0; i < 4 && ok; i++)
            ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_ss.alloc[i])));
        ID3D12GraphicsCommandList* l = nullptr;
        ok = ok && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_ss.alloc[0], nullptr, IID_PPV_ARGS(&l))) &&
             SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&g_ss.list))) && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ss.fence)));
        if (l) l->Release();
        if (ok) {
            g_ss.list->Close();
            g_ss.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        Log("hist13: frame-start command list %s (queue %p, %u lists in the big submission)", ok ? "ready" : "FAILED", (void*)q, n);
        if (!ok) g_ss.failed = true;
    }
    dev->Release();
    if (g_ss.failed) return;
    LONG64 count = ++g_s13.count;
    int eye = int(count & 1);
    UINT ai = g_ss.idx++ % 4;
    if (g_ss.fence->GetCompletedValue() < g_ss.allocFence[ai]) {
        g_ss.fence->SetEventOnCompletion(g_ss.allocFence[ai], g_ss.ev);
        WaitForSingleObject(g_ss.ev, 100);
    }
    g_ss.alloc[ai]->Reset();
    ID3D12GraphicsCommandList7* cl = g_ss.list;
    cl->Reset(g_ss.alloc[ai], nullptr);
    ID3D12Resource* py = g_s13.pyr;
    if (mode == 15) {
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
        EBarrier(cl, blank15, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
        cl->CopyResource(r, blank15);
        EBarrier(cl, blank15, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
        EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
    } else {
        SwapOne(cl, r, g_x13[0], count, eye);
        if ((g_histExtra & 1) && py) SwapOne(cl, py, g_x13[1], count, eye);
    }
    if (GhCloseList(cl, "the mod's list from S13AtExec")) {   // GitHub #27
        ID3D12CommandList* one[] = {cl};
        o_Exec(q, 1, one);
        GhDevCheck("the mod's list from S13AtExec");
    }
    q->Signal(g_ss.fence, ++g_ss.fenceVal);
    g_ss.allocFence[ai] = g_ss.fenceVal;
    if (InterlockedIncrement(&g_s13Runs) % 450 == 0)
        Log("hist%d: 450 frame-start %s (%p%s, %u lists)", mode, mode == 15 ? "blackouts of the colour pyramid" : "swaps of the scene copy", (void*)r,
            mode == 13 && (g_histExtra & 1) && py ? " + colour pyramid" : "", n);
}

// reflection_fix (gh6vr.ini, default 1; found 2026-11-11 after a week of tracing): FH6's screen-space reflections add a
// second reflection from a quarter-size colour pyramid (R11G11B10, the scene blurred down through all its mips) that the
// frame BEFORE built at its end. In alternate-eye stereo that is the other eye's picture, looked up where the other eye
// saw it: water and wet roads showed every reflection twice, ~20 degrees apart (the eyes' cant). Giving the readers the
// same eye's pyramid did not help (hist_swap=9 / 13); taking the pyramid away did (hist_swap=14 class 9, then 15).
// So: once the frame's last readers of the pyramid have run and before the next frame's first, the pyramid is
// overwritten with black - our own command list, submitted right before the next frame's big submission. The bloom of
// the pyramid's own frame still gets the real one.
//   order on the queue, per frame: [big submission, ~33 lists: shadows, SSGI, composite] [small ones: bloom + the
//   pyramid's build, final combine]. The submission holding the list that finished the pyramid arms us; the next
//   submission of 8+ lists on that queue is the next frame's start.
struct ReflFixState {
    SRWLOCK lock = SRWLOCK_INIT;
    ID3D12Resource* pyr = nullptr;              // a reference is held
    ID3D12CommandList* pendingList = nullptr;   // the game list that recorded the pyramid's last mip
    int done = 0;
    bool armed = false;
    ID3D12CommandQueue* armQueue = nullptr;
    ID3D12Resource* blank = nullptr;
    ID3D12Resource* zeros = nullptr;
    bool blankZeroed = false;
    ID3D12CommandAllocator* alloc[4] = {};
    UINT64 allocFence[4] = {};
    ID3D12GraphicsCommandList7* list = nullptr;
    ID3D12Fence* fence = nullptr;
    UINT64 fenceVal = 0;
    HANDLE ev = nullptr;
    UINT idx = 0;
    bool failed = false;
    bool said = false;
} g_rf;
volatile bool g_reflFix = true;
volatile LONG g_rfRuns, g_rfArms, g_rfLost, g_rfFlat, g_rfBuilds;   // (5 s report: DxReport)

bool ReflFixOn() { return g_reflFix && g_histSwap == 0; }

// Barrier hook: t is a texture barrier on the pyramid (the caller checked its shape)
void ReflFixOnBarrier(ID3D12GraphicsCommandList7* cl, const D3D12_TEXTURE_BARRIER& t, const D3D12_RESOURCE_DESC& rd)
{
    AcquireSRWLockExclusive(&g_rf.lock);
    if (t.LayoutAfter == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS) {
        g_rf.done = 0;   // the frame's pyramid begins (mip 0 from the scene)
    } else if (t.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET && t.LayoutAfter == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE &&
               ++g_rf.done == int(rd.MipLevels)) {
        // the last mip is done: every level is a shader resource from here to the next frame's build
        if (g_rf.pyr != t.pResource) {
            if (g_rf.pyr) g_rf.pyr->Release();
            t.pResource->AddRef();
            g_rf.pyr = t.pResource;
        }
        g_rf.pendingList = cl;
        InterlockedIncrement(&g_rfBuilds);
    }
    ReleaseSRWLockExclusive(&g_rf.lock);
}

void ReflFixAtExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    if (!ReflFixOn() || !lists || g_rf.failed) return;
    ID3D12Resource* r = nullptr;
    AcquireSRWLockExclusive(&g_rf.lock);
    bool armedNow = false;
    if (g_rf.pendingList) {
        for (UINT i = 0; i < n; i++)
            if (lists[i] == g_rf.pendingList) {
                g_rf.pendingList = nullptr;
                if (g_rf.armed) InterlockedIncrement(&g_rfLost);   // (the last arming never met a frame start)
                InterlockedIncrement(&g_rfArms);
                g_rf.armed = armedNow = true;
                g_rf.armQueue = q;
                break;
            }
    }
    if (!armedNow && g_rf.armed && q == g_rf.armQueue && n >= 8 && g_rf.pyr) {
        g_rf.armed = false;
        r = g_rf.pyr;
        r->AddRef();
    }
    ReleaseSRWLockExclusive(&g_rf.lock);
    if (!r) return;
    struct Rel { ID3D12Resource* p; ~Rel() { p->Release(); } } rel{r};
    if (!XrStereoReady()) {   // flat play: the pyramid is the same camera's, leave it
        InterlockedIncrement(&g_rfFlat);
        return;
    }
    ID3D12Device* dev = nullptr;
    if (FAILED(r->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC rd = r->GetDesc();
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (g_rf.blank) {
        D3D12_RESOURCE_DESC bd = g_rf.blank->GetDesc();
        if (bd.Width != rd.Width || bd.Height != rd.Height || bd.MipLevels != rd.MipLevels || bd.Format != rd.Format) {
            g_rf.blank = nullptr;   // another picture size: the old pair is left to the process's end (the GPU may still read it)
            g_rf.zeros = nullptr;
        }
    }
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp[16] = {};
    UINT64 total = 0;
    UINT mips = rd.MipLevels > 16 ? 16 : rd.MipLevels;
    if (!g_rf.blank) {
        dev->GetCopyableFootprints(&rd, 0, mips, 0, fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT}, up{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        bool ok = total && SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_rf.blank))) &&
                  SUCCEEDED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&g_rf.zeros)));
        void* m = nullptr;
        ok = ok && SUCCEEDED(g_rf.zeros->Map(0, nullptr, &m)) && m;
        if (ok) {
            memset(m, 0, size_t(total));
            g_rf.zeros->Unmap(0, nullptr);
        }
        g_rf.blankZeroed = false;
        if (!ok) {
            Log("reflection fix: FAILED to make the black pyramid (%llux%u, %u mips) - off", rd.Width, rd.Height, rd.MipLevels);
            g_rf.failed = true;
        }
    }
    if (!g_rf.failed && !g_rf.list) {
        bool ok = true;
        for (int i = 0; i < 4 && ok; i++) ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_rf.alloc[i])));
        ID3D12GraphicsCommandList* l = nullptr;
        ok = ok && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_rf.alloc[0], nullptr, IID_PPV_ARGS(&l))) &&
             SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&g_rf.list))) && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_rf.fence)));
        if (l) l->Release();
        if (ok) {
            g_rf.list->Close();
            g_rf.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        } else {
            Log("reflection fix: FAILED to make its command list - off");
            g_rf.failed = true;
        }
    }
    dev->Release();
    if (g_rf.failed) return;
    UINT ai = g_rf.idx++ % 4;
    if (g_rf.fence->GetCompletedValue() < g_rf.allocFence[ai]) {
        g_rf.fence->SetEventOnCompletion(g_rf.allocFence[ai], g_rf.ev);
        WaitForSingleObject(g_rf.ev, 100);
    }
    g_rf.alloc[ai]->Reset();
    ID3D12GraphicsCommandList7* cl = g_rf.list;
    cl->Reset(g_rf.alloc[ai], nullptr);
    ID3D12Resource* blank = g_rf.blank;
    if (!g_rf.blankZeroed) {
        // a new texture's contents are not promised: write zeros (black in R11G11B10) into every mip, once
        EBarrier(cl, blank, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
        for (UINT i = 0; i < mips; i++) {
            D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
            dst.pResource = blank;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.SubresourceIndex = i;
            src.pResource = g_rf.zeros;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint = fp[i];
            cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        EBarrier(cl, blank, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
        g_rf.blankZeroed = true;
    }
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
    EBarrier(cl, blank, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    cl->CopyResource(r, blank);
    EBarrier(cl, blank, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
             D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
             D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
    if (GhCloseList(cl, "the mod's list from ReflFixAtExec")) {   // GitHub #27
        ID3D12CommandList* one[] = {cl};
        o_Exec(q, 1, one);
        GhDevCheck("the mod's list from ReflFixAtExec");
    }
    q->Signal(g_rf.fence, ++g_rf.fenceVal);
    g_rf.allocFence[ai] = g_rf.fenceVal;
    if (!g_rf.said) {
        g_rf.said = true;
        Log("reflection fix: on - the colour pyramid (%llux%u, %u mips) is cleared at each frame start (%u lists in the frame's submission); "
            "reflection_fix=0 in the ini turns it off", rd.Width, rd.Height, rd.MipLevels, n);
    }
    InterlockedIncrement(&g_rfRuns);
}

// hist_swap=6 (2026-11-11, from the pass trace): the half-size R11G11B10 image the F++ composite writes and the
// reflection / SSGI section reads is ONE texture kept across frames, so each eye reads the other eye's. None of the
// 11-07 swap tests touched it. Every half-size 1-mip R11G11B10 texture seen at a barrier is a target (the bloom scratch
// ones too: harmless, they are rewritten before they are read); at the frame boundary, in our own list: save what the
// frame before left for that eye, put back this eye's own from two frames ago.
struct HalfT { ID3D12Resource* r; ID3D12Resource* stash[2]; LONG64 stashFrame[2]; ULONGLONG seen; D3D12_BARRIER_LAYOUT layout; LONG64 noteFrame; D3D12_BARRIER_LAYOUT last, prevLast; char seq[120], seqDone[120]; };
HalfT g_half[8];
volatile LONG g_halfSwaps, g_halfSaves, g_halfSkips;
// the layout an image has at the frame boundary = the layout BEFORE its first barrier of a frame (UNDEFINED there: its
// content is thrown away each frame, a scratch image, never swapped)
void HalfNote(ID3D12Resource* r, D3D12_BARRIER_LAYOUT before, D3D12_BARRIER_LAYOUT after)
{
    EyeRender er;
    if (!XrPeekRenderFrame(&er) || er.eye < 0) return;
    LONG64 frame = LONG64(er.frameNo);
    ULONGLONG now = GetTickCount64();
    AcquireSRWLockExclusive(&g_swapLock);
    HalfT* e = nullptr;
    for (HalfT& h : g_half)
        if (h.r == r) e = &h;
    if (!e) {
        for (HalfT& h : g_half)
            if (!e || h.seen < e->seen) e = &h;   // a free one (seen 0) or the one unseen longest
        if (e->r && now - e->seen < 2000) e = nullptr;   // all eight in use
        else if (e) e->r = r, e->stashFrame[0] = e->stashFrame[1] = -10, e->noteFrame = -1;
    }
    if (e) {
        e->seen = now;
        if (e->noteFrame != frame) {
            // a new frame for this image: what it was left in, and (unless thrown away) what the game says it is in now
            e->noteFrame = frame;
            e->prevLast = e->last;
            e->layout = before == D3D12_BARRIER_LAYOUT_UNDEFINED ? e->prevLast : before;
            strcpy_s(e->seqDone, e->seq);
            e->seq[0] = 0;
        }
        e->last = after;
        size_t sl = strlen(e->seq);
        if (sl < sizeof(e->seq) - 12) sprintf_s(e->seq + sl, sizeof(e->seq) - sl, " %d>%d", int(before), int(after));
    }
    ReleaseSRWLockExclusive(&g_swapLock);
}
bool HalfAccess(D3D12_BARRIER_LAYOUT l, D3D12_BARRIER_ACCESS* a)
{
    switch (l) {
    case D3D12_BARRIER_LAYOUT_SHADER_RESOURCE:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE:
    case D3D12_BARRIER_LAYOUT_GENERIC_READ:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ: *a = D3D12_BARRIER_ACCESS_SHADER_RESOURCE; return true;
    case D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS:
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_UNORDERED_ACCESS: *a = D3D12_BARRIER_ACCESS_UNORDERED_ACCESS; return true;
    case D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_COMMON: *a = D3D12_BARRIER_ACCESS_COMMON; return true;
    case D3D12_BARRIER_LAYOUT_RENDER_TARGET: *a = D3D12_BARRIER_ACCESS_RENDER_TARGET; return true;
    case D3D12_BARRIER_LAYOUT_COMMON: *a = D3D12_BARRIER_ACCESS_COMMON; return true;
    default: return false;
    }
}
void HistSwapHalfAtExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    if (g_histSwap != 6 || !lists || g_ss.failed) return;
    if (!g_swapQueue) {
        for (UINT i = 0; i < n; i++)
            if (lists[i] == g_swapCopyList) {
                g_swapQueue = q;
                Log("hist swap: the half-size images' queue is %p", (void*)q);
            }
        return;
    }
    if (q != g_swapQueue) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    LONG64 frame = LONG64(e.frameNo);
    if (frame == g_ss.lastFrame) return;
    g_ss.lastFrame = frame;
    int eye = e.eye & 1;
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    if (!g_ss.list) {
        bool ok = true;
        for (int i = 0; i < 4 && ok; i++) ok = SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_ss.alloc[i])));
        ID3D12GraphicsCommandList* l = nullptr;
        ok = ok && SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_ss.alloc[0], nullptr, IID_PPV_ARGS(&l))) &&
             SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&g_ss.list))) && SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_ss.fence)));
        if (l) l->Release();
        if (ok) {
            g_ss.list->Close();
            g_ss.ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        }
        Log("hist swap: frame-start command list %s", ok ? "ready" : "FAILED");
        if (!ok) {
            g_ss.failed = true;
            dev->Release();
            return;
        }
    }
    UINT ai = g_ss.idx++ % 4;
    if (g_ss.fence->GetCompletedValue() < g_ss.allocFence[ai]) {
        g_ss.fence->SetEventOnCompletion(g_ss.allocFence[ai], g_ss.ev);
        WaitForSingleObject(g_ss.ev, 100);
    }
    g_ss.alloc[ai]->Reset();
    ID3D12GraphicsCommandList7* cl = g_ss.list;
    cl->Reset(g_ss.alloc[ai], nullptr);
    ULONGLONG now = GetTickCount64();
    int targets = 0;
    AcquireSRWLockExclusive(&g_swapLock);
    for (HalfT& h : g_half) {
        D3D12_BARRIER_ACCESS acc;
        if (!h.r || now - h.seen > 1000) continue;
        if (!HalfAccess(h.layout, &acc)) {
            InterlockedIncrement(&g_halfSkips);
            continue;
        }
        D3D12_RESOURCE_DESC rd = h.r->GetDesc();
        bool have = true;
        for (int k = 0; k < 2; k++) {
            if (h.stash[k]) {
                D3D12_RESOURCE_DESC a = h.stash[k]->GetDesc();
                if (a.Width != rd.Width || a.Height != rd.Height || a.Format != rd.Format) {
                    h.stash[k]->Release();
                    h.stash[k] = nullptr;
                }
            }
            if (!h.stash[k]) {
                D3D12_RESOURCE_DESC sd = rd;
                sd.Flags = D3D12_RESOURCE_FLAG_NONE;
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&h.stash[k]))))
                    h.stash[k] = nullptr;
                h.stashFrame[k] = -10;
                Log("hist swap: half-size image %p stash %d %s (%llux%u)", (void*)h.r, k, h.stash[k] ? "ready" : "FAILED", rd.Width, rd.Height);
            }
            have = have && h.stash[k];
        }
        if (!have) continue;
        targets++;
        ID3D12Resource* prevEye = h.stash[eye ^ 1];
        ID3D12Resource* mine = h.stash[eye];
        bool restore = h.stashFrame[eye] == frame - 2;
        D3D12_BARRIER_SYNC syn = D3D12_BARRIER_SYNC_ALL;
        EBarrier(cl, h.r, h.layout, D3D12_BARRIER_LAYOUT_COPY_SOURCE, syn, D3D12_BARRIER_SYNC_COPY, acc, D3D12_BARRIER_ACCESS_COPY_SOURCE);
        EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                 D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
        cl->CopyResource(prevEye, h.r);
        EBarrier(cl, prevEye, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                 D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
        h.stashFrame[eye ^ 1] = frame - 1;
        InterlockedIncrement(&g_halfSaves);
        if (restore) {
            EBarrier(cl, h.r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY,
                     D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
            EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                     D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
            cl->CopyResource(h.r, mine);
            EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                     D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
            EBarrier(cl, h.r, D3D12_BARRIER_LAYOUT_COPY_DEST, h.layout, D3D12_BARRIER_SYNC_COPY, syn, D3D12_BARRIER_ACCESS_COPY_DEST, acc);
            InterlockedIncrement(&g_halfSwaps);
        } else {
            EBarrier(cl, h.r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, h.layout, D3D12_BARRIER_SYNC_COPY, syn, D3D12_BARRIER_ACCESS_COPY_SOURCE, acc);
        }
    }
    ReleaseSRWLockExclusive(&g_swapLock);
    dev->Release();
    if (GhCloseList(cl, "the mod's list from HistSwapHalfAtExec")) {   // GitHub #27
        ID3D12CommandList* one[] = {cl};
        o_Exec(q, 1, one);
        GhDevCheck("the mod's list from HistSwapHalfAtExec");
    }
    q->Signal(g_ss.fence, ++g_ss.fenceVal);
    g_ss.allocFence[ai] = g_ss.fenceVal;
    static ULONGLONG lastLog;
    if (now - lastLog >= 5000) {
        lastLog = now;
        Log("hist swap 6: %d half-size images this frame; per 5s - saved %ld, put back %ld, skipped for their layout %ld", targets,
            InterlockedExchange(&g_halfSaves, 0), InterlockedExchange(&g_halfSwaps, 0), InterlockedExchange(&g_halfSkips, 0));
        for (HalfT& h : g_half)
            if (h.r && now - h.seen < 1000) Log("hist swap 6:   image %p boundary layout %d, a frame's barriers (before>after):%s", (void*)h.r, int(h.layout), h.seqDone);
    }
}

void HistSwap7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    int want = g_histSwap;
    if (want < 1 || want > 6 || !g || !cl) return;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
            if (want == 4) {
                XTrack(t, d);
                HistSwapAnchor(cl, t, d);
                continue;
            }
            if (want == 6) {
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Format == DXGI_FORMAT_R11G11B10_FLOAT && g_rtW && d.Width == g_rtW / 2 &&
                    d.MipLevels == 1) {
                    HalfNote(t.pResource, t.LayoutBefore, t.LayoutAfter);
                    g_swapCopyList = cl;
                }
                continue;
            }
            if (want == 5) {
                SwapGroupOf(t.pResource, d, t);
                if (t.pResource == g_swap[1].copyTarget) g_swapCopyList = cl;
                continue;
            }
            int gi = SwapGroupOf(t.pResource, d, t);
            if (gi != want || t.LayoutAfter != D3D12_BARRIER_LAYOUT_SHADER_RESOURCE) continue;
            EyeRender e;
            if (!XrPeekRenderFrame(&e) || e.eye < 0) continue;
            LONG64 frame = LONG64(e.frameNo);
            int eye = e.eye & 1;
            AcquireSRWLockExclusive(&g_swapLock);
            SwapGroup& s = g_swap[gi];
            if (frame != s.curFrame) {
                if (s.countNow > 0) s.countLast = s.countNow;
                s.countNow = 0;
                s.curFrame = frame;
            }
            s.countNow++;
            bool last = s.countLast > 0 && s.countNow == s.countLast;
            if (!last) {
                ReleaseSRWLockExclusive(&g_swapLock);
                continue;
            }
            for (int q = 0; q < 2; q++) {   // stashes: same size as the image, made once (left alive on a resize)
                if (s.stash[q]) {
                    D3D12_RESOURCE_DESC a = s.stash[q]->GetDesc();
                    if (a.Width != d.Width || a.Height != d.Height || a.MipLevels != d.MipLevels || a.Format != d.Format)
                        s.stash[q] = nullptr, s.stashFrame[q] = -10;
                }
                if (!s.stash[q]) {
                    ID3D12Device* dev = nullptr;
                    if (SUCCEEDED(cl->GetDevice(IID_PPV_ARGS(&dev)))) {
                        D3D12_RESOURCE_DESC sd = d;
                        sd.Flags = D3D12_RESOURCE_FLAG_NONE;
                        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                               IID_PPV_ARGS(&s.stash[q]))))
                            s.stash[q] = nullptr;
                        dev->Release();
                        s.stashFrame[q] = -10;
                        Log("hist swap: group %d stash %d %s (%llux%u fmt %d mips %u)", gi, q, s.stash[q] ? "ready" : "FAILED", d.Width, d.Height,
                            int(d.Format), d.MipLevels);
                    }
                }
            }
            ID3D12Resource* mine = s.stash[eye];
            ID3D12Resource* other = s.stash[eye ^ 1];
            if (!mine || !other) {
                ReleaseSRWLockExclusive(&g_swapLock);
                continue;
            }
            bool restore = s.stashFrame[eye ^ 1] == frame - 1;   // the other eye's image from the frame before
            ID3D12Resource* r = t.pResource;
            // the image: shader resource -> copy source; save it for this eye
            EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                     D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
            EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                     D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
            cl->CopyResource(mine, r);
            EBarrier(cl, mine, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                     D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
            s.stashFrame[eye] = frame;
            InterlockedIncrement(&g_swapSaved[gi]);
            if (restore) {   // the other eye's own last image goes back in for its next frame
                EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_COPY,
                         D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_DEST);
                EBarrier(cl, other, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                         D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
                cl->CopyResource(r, other);
                EBarrier(cl, other, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                         D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
                EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                         D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
                InterlockedIncrement(&g_swapDone[gi]);
            } else {
                EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                         D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
                InterlockedIncrement(&g_swapSkip[gi]);
            }
            ReleaseSRWLockExclusive(&g_swapLock);
        }
    }
}
void HistSwapReport()
{
    int w = g_histSwap >= 4 ? 1 : g_histSwap;
    if (w < 1 || w > 3) return;
    if (g_histExtra) Log("hist swap: extras (hist_extra=%d) - colour pyramid %ld, depth pyramid %ld swaps (5s)", g_histExtra,
                         InterlockedExchange(&g_xtSwaps[1], 0), InterlockedExchange(&g_xtSwaps[2], 0));
    Log("hist swap: group %d - %ld saved, %ld swapped in (other eye's own), %ld not (no copy from the frame before); %d changes to "
        "shader-resource per frame (5s)", w, InterlockedExchange(&g_swapSaved[w], 0), InterlockedExchange(&g_swapDone[w], 0),
        InterlockedExchange(&g_swapSkip[w], 0), g_swap[w].countLast);
}

// history_diag=3 (gh6vr.ini, hooks installed at start when set): descriptor tracking. Which textures does each compute
// pass actually use? Views (SRV / UAV) are mapped to their resources as the game creates and copies them; compute tables
// are remembered per command list; at each Dispatch in a two-frame window the textures behind the bound tables (first 24
// descriptors of each) are logged. SSR = the passes writing the half-size R11G11B10 image; its other persistent inputs
// are the history we have not found (2026-11-07).
// rd: taken when the view is made - the resource may be released while its descriptor is still in the map (a stale one
// crashed a shot in GetDesc, 2026-11-11), so res is only ever printed, never called
struct DescInfo { ID3D12Resource* res; bool uav; D3D12_RESOURCE_DESC rd; };
struct DescHeapInfo { SIZE_T cpu; UINT64 gpu; UINT n; };
std::vector<DescHeapInfo> g_dHeaps;
std::unordered_map<SIZE_T, DescInfo> g_dMap;
SRWLOCK g_dLock = SRWLOCK_INIT;
UINT g_dInc;
bool g_descOn;   // hooks installed
struct ListTables { UINT64 t[16]; };
std::unordered_map<ID3D12GraphicsCommandList*, ListTables> g_dTables;
volatile LONG g_dLines;
volatile bool g_dArmed;   // desc_shot in the ini changed: log two frames
LONG64 g_dStart = -1;
volatile LONG g_cDispatch, g_cTable;
struct ListConsts { UINT v[8][16]; UINT n[8]; char ev[64]; char stack[8][48]; int depth; };
std::unordered_map<ID3D12GraphicsCommandList*, ListConsts> g_dConsts;
int DescFromConsts(ID3D12GraphicsCommandList* cl, char* s, int len, int cap);

using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using CreateSRVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                            const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using SetCTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
CreateHeapFn o_CreateHeap;
CreateSRVFn o_CreateSRV;
CopyDescFn o_CopyDesc;
SetCTableFn o_SetCTable;
DispatchFn o_Dispatch;
constexpr int SLOT_CREATEHEAP = 14, SLOT_CREATESRV = 18, SLOT_COPYDESC = 23, SLOT_SETCTABLE = 31, SLOT_DISPATCH = 14;

struct DescCbv { UINT64 va; UINT size; };
std::unordered_map<SIZE_T, DescCbv> g_dCbvDesc;   // descriptor -> the constant buffer it views
void DescSet(SIZE_T cpu, ID3D12Resource* r, bool uav)
{
    D3D12_RESOURCE_DESC rd0 = {};
    if (r) rd0 = r->GetDesc();
    AcquireSRWLockExclusive(&g_dLock);
    g_dCbvDesc.erase(cpu);
    if (r) g_dMap[cpu] = {r, uav, rd0};
    else g_dMap.erase(cpu);
    ReleaseSRWLockExclusive(&g_dLock);
}
bool DescTex(ID3D12Resource* r)
{
    if (!r) return false;
    D3D12_RESOURCE_DESC d = r->GetDesc();
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width >= 256;
}

HRESULT STDMETHODCALLTYPE Hook_CreateHeap(ID3D12Device* dev, const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID iid, void** out)
{
    HRESULT hr = o_CreateHeap(dev, d, iid, out);
    if (SUCCEEDED(hr) && d && out && *out && d->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
        (d->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        auto* h = static_cast<ID3D12DescriptorHeap*>(*out);
        if (!g_dInc) g_dInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        DescHeapInfo hi{h->GetCPUDescriptorHandleForHeapStart().ptr, h->GetGPUDescriptorHandleForHeapStart().ptr, d->NumDescriptors};
        AcquireSRWLockExclusive(&g_dLock);
        g_dHeaps.push_back(hi);
        ReleaseSRWLockExclusive(&g_dLock);
        Log("desc: shader-visible heap %u descriptors (cpu %llx gpu %llx)", d->NumDescriptors, (unsigned long long)hi.cpu,
            (unsigned long long)hi.gpu);
    }
    return hr;
}
void STDMETHODCALLTYPE Hook_CreateSRV(ID3D12Device* dev, ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateSRV(dev, r, d, h);
    DescSet(h.ptr, DescTex(r) ? r : nullptr, false);
}
using CreateCBVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
CreateCBVFn o_CreateCBV;
constexpr int SLOT_CREATECBV = 17;
volatile LONG g_cCreateCbv;
void STDMETHODCALLTYPE Hook_CreateCBV(ID3D12Device* dev, const D3D12_CONSTANT_BUFFER_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CreateCBV(dev, d, h);
    InterlockedIncrement(&g_cCreateCbv);
    AcquireSRWLockExclusive(&g_dLock);
    g_dMap.erase(h.ptr);
    if (d && d->BufferLocation) g_dCbvDesc[h.ptr] = {d->BufferLocation, d->SizeInBytes};
    else g_dCbvDesc.erase(h.ptr);
    ReleaseSRWLockExclusive(&g_dLock);
}
void DescOnUAV(ID3D12Resource* r, D3D12_CPU_DESCRIPTOR_HANDLE h)   // from Hook_CreateUAV
{
    if (g_descOn) DescSet(h.ptr, DescTex(r) ? r : nullptr, true);
}
void DescCopyRange(SIZE_T dst, SIZE_T src, UINT n)
{
    if (!g_dInc) return;
    AcquireSRWLockExclusive(&g_dLock);
    for (UINT i = 0; i < n; i++) {
        auto it = g_dMap.find(src + SIZE_T(i) * g_dInc);
        if (it != g_dMap.end()) g_dMap[dst + SIZE_T(i) * g_dInc] = it->second;
        else g_dMap.erase(dst + SIZE_T(i) * g_dInc);
        auto ic = g_dCbvDesc.find(src + SIZE_T(i) * g_dInc);
        if (ic != g_dCbvDesc.end()) g_dCbvDesc[dst + SIZE_T(i) * g_dInc] = ic->second;
        else g_dCbvDesc.erase(dst + SIZE_T(i) * g_dInc);
    }
    ReleaseSRWLockExclusive(&g_dLock);
}
void DescOnCopySimple(UINT n, D3D12_CPU_DESCRIPTOR_HANDLE dst, D3D12_CPU_DESCRIPTOR_HANDLE src, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    if (g_descOn && type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) DescCopyRange(dst.ptr, src.ptr, n);
}
void STDMETHODCALLTYPE Hook_CopyDesc(ID3D12Device* dev, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dsz, UINT ns,
                                     const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* ssz, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CopyDesc(dev, nd, ds, dsz, ns, ss, ssz, type);
    if (type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV && ds && ss) {   // RTV map (and OpenXR Toolkit, see g_rtvResync)
        if (!g_rtvInc) g_rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        UINT di = 0, si = 0, doff = 0, soff = 0;
        while (di < nd && si < ns) {
            UINT dn = dsz ? dsz[di] : 1, sn = ssz ? ssz[si] : 1;
            UINT take = (dn - doff) < (sn - soff) ? (dn - doff) : (sn - soff);
            HookPost_CopyDescSimple(dev, take, D3D12_CPU_DESCRIPTOR_HANDLE{ds[di].ptr + SIZE_T(doff) * g_rtvInc},
                                    D3D12_CPU_DESCRIPTOR_HANDLE{ss[si].ptr + SIZE_T(soff) * g_rtvInc}, type);
            doff += take, soff += take;
            if (doff >= dn) di++, doff = 0;
            if (soff >= sn) si++, soff = 0;
        }
        return;
    }
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !g_dInc || !ds || !ss) return;
    UINT di = 0, si = 0, doff = 0, soff = 0;
    while (di < nd && si < ns) {
        UINT dn = dsz ? dsz[di] : 1, sn = ssz ? ssz[si] : 1;
        UINT take = (dn - doff) < (sn - soff) ? (dn - doff) : (sn - soff);
        DescCopyRange(ds[di].ptr + SIZE_T(doff) * g_dInc, ss[si].ptr + SIZE_T(soff) * g_dInc, take);
        doff += take, soff += take;
        if (doff >= dn) di++, doff = 0;
        if (soff >= sn) si++, soff = 0;
    }
}
void STDMETHODCALLTYPE Hook_SetCTable(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    o_SetCTable(cl, idx, h);
    InterlockedIncrement(&g_cTable);
    if (g_histMode != 3 || idx >= 16) return;
    AcquireSRWLockExclusive(&g_dLock);
    g_dTables[cl].t[idx] = h.ptr;
    ReleaseSRWLockExclusive(&g_dLock);
}
void STDMETHODCALLTYPE Hook_Dispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z)
{
    o_Dispatch(cl, x, y, z);
    InterlockedIncrement(&g_cDispatch);
    if (g_histMode != 3 || !g_dArmed || g_dLines > 6000) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    LONG64 f = LONG64(e.frameNo);
    if (g_dStart < 0) g_dStart = f + 30;
    if (f < g_dStart || f > g_dStart + 1) return;
    char s[1800];
    int len = 0;
    AcquireSRWLockShared(&g_dLock);
    auto it = g_dTables.find(cl);
    if (it != g_dTables.end()) {
        for (int ti = 0; ti < 16 && len < 1650; ti++) {
            UINT64 gpu = it->second.t[ti];
            if (!gpu) continue;
            SIZE_T cpu = 0;
            for (auto& hp : g_dHeaps)
                if (gpu >= hp.gpu && gpu < hp.gpu + UINT64(hp.n) * g_dInc) cpu = hp.cpu + SIZE_T(gpu - hp.gpu);
            if (!cpu) continue;
            for (int k = 0; k < 24 && len < 1650; k++) {
                auto d = g_dMap.find(cpu + SIZE_T(k) * g_dInc);
                if (d == g_dMap.end()) continue;
                const D3D12_RESOURCE_DESC& rd = d->second.rd;
                len += sprintf_s(s + len, sizeof(s) - len, " t%d.%d:%c%p:%llux%u:f%d:m%u", ti, k, d->second.uav ? 'U' : 'S', (void*)d->second.res,
                                 rd.Width, rd.Height, int(rd.Format), rd.MipLevels);
            }
        }
    }
    len = DescFromConsts(cl, s, len, 1650);
    char evc[64] = "";
    {
        auto ic = g_dConsts.find(cl);
        if (ic != g_dConsts.end()) strcpy_s(evc, ic->second.ev);
    }
    ReleaseSRWLockShared(&g_dLock);
    InterlockedIncrement(&g_dLines);
    Log("disp F%lld list %p [%s] (%u,%u,%u):%s", f, (void*)cl, evc, x, y, z, len ? s : " (no tracked textures)");
}

// heaps made before our hooks: learn them where they are bound
using SetHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
SetHeapsFn o_SetHeaps;
constexpr int SLOT_SETHEAPS = 28;
void STDMETHODCALLTYPE Hook_SetHeaps(ID3D12GraphicsCommandList* cl, UINT n, ID3D12DescriptorHeap* const* hs)
{
    o_SetHeaps(cl, n, hs);
    if (!hs) return;
    for (UINT i = 0; i < n; i++) {
        if (!hs[i]) continue;
        D3D12_DESCRIPTOR_HEAP_DESC d = hs[i]->GetDesc();
        if (d.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) continue;
        UINT64 gpu = hs[i]->GetGPUDescriptorHandleForHeapStart().ptr;
        AcquireSRWLockExclusive(&g_dLock);
        bool known = false;
        for (auto& h : g_dHeaps) known |= h.gpu == gpu;
        if (!known) {
            g_dHeaps.push_back({hs[i]->GetCPUDescriptorHandleForHeapStart().ptr, gpu, d.NumDescriptors});
            Log("desc: heap learned at bind time, %u descriptors", d.NumDescriptors);
        }
        ReleaseSRWLockExclusive(&g_dLock);
    }
}

// round 2 (2026-11-07): FH6 is bindless (one 967,232-descriptor heap) and no Dispatch reached the hook in the window.
// Count how work is launched, keep each list's compute root constants (bindless shaders get their texture indices
// there), decode them as heap indices at Dispatch / ExecuteIndirect, and log the PIX event names in the lists.
using SetC32Fn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
using SetC32sFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, const void*, UINT);
using ExecIndFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12CommandSignature*, UINT, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64);
using BeginEvFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, const void*, UINT);
SetC32Fn o_SetC32;
SetC32sFn o_SetC32s, o_SetG32s;
ExecIndFn o_ExecInd;
BeginEvFn o_BeginEv, o_SetMarker;
constexpr int SLOT_SETC32 = 33, SLOT_SETC32S = 35, SLOT_SETG32S = 36, SLOT_EXECIND = 59, SLOT_BEGINEV = 57, SLOT_SETMARKER = 56;
volatile LONG g_cExecInd, g_cConst, g_cEvents;

bool DescWindow2(LONG64* fo)
{
    if (g_histMode != 3 || !g_dArmed || g_dLines > 6000) return false;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return false;
    LONG64 f = LONG64(e.frameNo);
    if (g_dStart < 0) g_dStart = f + 30;
    *fo = f;
    if (f > g_dStart + 1) g_dArmed = false;
    return f >= g_dStart && f <= g_dStart + 1;
}
// in a shot: every layout change of a screen-size texture, and the order the lists are handed to the GPU (the log's order
// is the recording order across threads; with these two the real order of writers and readers can be rebuilt)
void DescLogBarriers(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    LONG64 f;
    if (!g || !DescWindow2(&f)) return;
    char s[900];
    int len = 0;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers && len < 820; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
            if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width < 300) continue;
            len += sprintf_s(s + len, sizeof(s) - len, " %p:%llu:f%d:%d>%d%s", (void*)t.pResource, d.Width, int(d.Format), int(t.LayoutBefore), int(t.LayoutAfter),
                             (t.Flags & D3D12_TEXTURE_BARRIER_FLAG_DISCARD) ? "D" : "");
        }
    }
    if (len) Log("bar F%lld list %p:%s", f, (void*)cl, s);
}
void DescLogExec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    LONG64 f;
    if (!lists || !DescWindow2(&f)) return;
    char s[900];
    int len = 0;
    for (UINT i = 0; i < n && len < 860; i++) len += sprintf_s(s + len, sizeof(s) - len, " %p", (void*)lists[i]);
    Log("exec F%lld queue %p:%s", f, (void*)q, s);
}
void STDMETHODCALLTYPE Hook_SetC32(ID3D12GraphicsCommandList* cl, UINT idx, UINT v, UINT off)
{
    o_SetC32(cl, idx, v, off);
    InterlockedIncrement(&g_cConst);
    if (g_histMode != 3 || idx >= 8 || off >= 16) return;
    AcquireSRWLockExclusive(&g_dLock);
    ListConsts& c = g_dConsts[cl];
    c.v[idx][off] = v;
    if (c.n[idx] < off + 1) c.n[idx] = off + 1;
    ReleaseSRWLockExclusive(&g_dLock);
}
void STDMETHODCALLTYPE Hook_SetC32s(ID3D12GraphicsCommandList* cl, UINT idx, UINT n, const void* p, UINT off)
{
    o_SetC32s(cl, idx, n, p, off);
    InterlockedIncrement(&g_cConst);
    if (g_histMode != 3 || idx >= 8 || !p) return;
    AcquireSRWLockExclusive(&g_dLock);
    ListConsts& c = g_dConsts[cl];
    for (UINT i = 0; i < n && off + i < 16; i++) c.v[idx][off + i] = static_cast<const UINT*>(p)[i];
    if (c.n[idx] < off + n) c.n[idx] = off + n > 16 ? 16 : off + n;
    ReleaseSRWLockExclusive(&g_dLock);
}
void STDMETHODCALLTYPE Hook_SetG32s(ID3D12GraphicsCommandList* cl, UINT idx, UINT n, const void* p, UINT off)
{
    o_SetG32s(cl, idx, n, p, off);
    InterlockedIncrement(&g_cConst);
}
// the event name as text: PIX's encoded events (metadata 2) are not decoded, plain ANSI / UTF-16 strings are
void EvName(UINT meta, const void* data, UINT size, char* out, size_t cap)
{
    // PIX encoded (metadata 2): 8-byte blocks - header, colour, a string-format block, then the characters packed into
    // the following blocks (8 ANSI or 4 UTF-16 per block). Printable bytes from block 3 on, zeros skipped. Plain strings too.
    out[0] = 0;
    if (!data || !size) return;
    const auto* b = static_cast<const unsigned char*>(data);
    size_t o = 0;
    UINT start = meta == 2 && size > 24 ? 24 : 0;
    for (UINT i = start; i < size && o + 1 < cap; i++)
        if (b[i] >= 32 && b[i] < 127) out[o++] = char(b[i]);
    out[o] = 0;
}
void STDMETHODCALLTYPE Hook_BeginEv(ID3D12GraphicsCommandList* cl, UINT meta, const void* data, UINT size)
{
    o_BeginEv(cl, meta, data, size);
    InterlockedIncrement(&g_cEvents);
    if (g_histMode != 3) return;
    char nm[64];
    EvName(meta, data, size, nm, sizeof(nm));
    AcquireSRWLockExclusive(&g_dLock);
    ListConsts& c = g_dConsts[cl];
    strcpy_s(c.ev, nm);
    if (c.depth < 8) strncpy_s(c.stack[c.depth], nm, _TRUNCATE);
    if (c.depth < 64) c.depth++;
    ReleaseSRWLockExclusive(&g_dLock);
}
using EndEvFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
EndEvFn o_EndEv;
constexpr int SLOT_ENDEV = 58;
void STDMETHODCALLTYPE Hook_EndEv(ID3D12GraphicsCommandList* cl)
{
    o_EndEv(cl);
    if (g_histMode != 3) return;
    AcquireSRWLockExclusive(&g_dLock);
    ListConsts& c = g_dConsts[cl];
    if (c.depth > 0) c.depth--;
    c.ev[0] = 0;
    if (c.depth > 0 && c.depth <= 8) strcpy_s(c.ev, c.stack[c.depth - 1]);
    ReleaseSRWLockExclusive(&g_dLock);
}
// texture barriers inside the reflection / water / SSGI sections, with the section path, for two frames
bool ScopeOfInterest(const ListConsts& c, char* path, size_t cap)
{
    path[0] = 0;
    bool hit = false;
    for (int i = 0; i < c.depth && i < 8; i++) {
        const char* n = c.stack[i];
        if (strstr(n, "Reflect") || strstr(n, "Water") || strstr(n, "SSGI") || strstr(n, "RTBuffer") || strstr(n, "FPlusPlus") || strstr(n, "SSR"))
            hit = true;
        if (strlen(path) + strlen(n) + 3 < cap) {
            if (i) strcat_s(path, cap, " > ");
            strcat_s(path, cap, n);
        }
    }
    return hit;
}
void ScopeBarrier7(ID3D12GraphicsCommandList* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    LONG64 f;
    if (!g || !DescWindow2(&f)) return;
    char path[400];
    AcquireSRWLockShared(&g_dLock);
    auto it = g_dConsts.find(cl);
    bool hit = it != g_dConsts.end() && ScopeOfInterest(it->second, path, sizeof(path));
    ReleaseSRWLockShared(&g_dLock);
    if (!hit) return;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
            InterlockedIncrement(&g_dLines);
            Log("scope F%lld list %p [%s]: %p %llux%u fmt %d mips %u layout %d -> %d flags %d", f, (void*)cl, path, (void*)t.pResource, d.Width,
                d.Height, int(d.Format), d.MipLevels, int(t.LayoutBefore), int(t.LayoutAfter), int(t.Flags));
        }
    }
}
void STDMETHODCALLTYPE Hook_SetMarker(ID3D12GraphicsCommandList* cl, UINT meta, const void* data, UINT size)
{
    o_SetMarker(cl, meta, data, size);
    InterlockedIncrement(&g_cEvents);
}
// textures behind root-constant values read as indices into the shader-visible heaps
int DescFromConsts(ID3D12GraphicsCommandList* cl, char* s, int len, int cap)
{  // (declared above)
    auto it = g_dConsts.find(cl);
    if (it == g_dConsts.end() || !g_dInc) return len;
    for (int pi = 0; pi < 8 && len < cap; pi++)
        for (UINT k = 0; k < it->second.n[pi] && len < cap; k++) {
            UINT v = it->second.v[pi][k];
            for (auto& hp : g_dHeaps) {
                if (hp.n < 100000 || v >= hp.n) continue;   // the bindless heap only
                auto d = g_dMap.find(hp.cpu + SIZE_T(v) * g_dInc);
                if (d == g_dMap.end()) continue;
                const D3D12_RESOURCE_DESC& rd = d->second.rd;
                len += sprintf_s(s + len, 1800 - len, " c%d.%u=%u:%c%p:%llux%u:f%d:m%u", pi, k, v, d->second.uav ? 'U' : 'S', (void*)d->second.res,
                                 rd.Width, rd.Height, int(rd.Format), rd.MipLevels);
            }
        }
    return len;
}
void DescLogLaunch(ID3D12GraphicsCommandList* cl, const char* kind, UINT x, UINT y, UINT z)
{
    LONG64 f;
    if (!DescWindow2(&f)) return;
    char s[1800];
    int len = 0;
    AcquireSRWLockShared(&g_dLock);
    len = DescFromConsts(cl, s, len, 1650);
    const char* ev = "";
    auto it = g_dConsts.find(cl);
    if (it != g_dConsts.end()) ev = it->second.ev;
    char evc[64];
    strcpy_s(evc, ev);
    ReleaseSRWLockShared(&g_dLock);
    InterlockedIncrement(&g_dLines);
    Log("%s F%lld list %p [%s] (%u,%u,%u):%s", kind, f, (void*)cl, evc, x, y, z, len ? s : " (nothing from constants)");
}
// round 3 (2026-11-11): command signatures and constant buffers. FH6 launches everything with ExecuteIndirect and binds
// nothing through tables or root constants, so the texture indices (bindless) and the matrices a pass uses must sit in
// its constant buffers or in the argument buffer. Signatures are recorded at creation, mapped buffers at Map (GPU
// address -> CPU pointer), root constant-buffer addresses per list; at an ExecuteIndirect inside the two-frame window
// the arguments are decoded and each bound constant buffer is read, scanned for heap indices and dumped.
struct SigInfo { UINT stride, n; D3D12_INDIRECT_ARGUMENT_DESC a[8]; };
std::unordered_map<ID3D12CommandSignature*, SigInfo> g_dSigs;
struct BufMap { UINT64 size; uint8_t* ptr; };
std::map<UINT64, BufMap> g_dBufs;                          // by GPU address
std::unordered_map<ID3D12Resource*, uint8_t*> g_dBufPtr;
struct ListCbv { UINT64 c[12], g[12], cs[12], gs[12], cu[12], gu[12], ct[12], gt[12]; void* pso; void* rt; UINT rtW, rtH, rtFmt; bool fresh; };
struct HotConsts { UINT v[8][16]; UINT n[8]; };
std::unordered_map<ID3D12GraphicsCommandList*, HotConsts> g_hotCC, g_hotGC;   // compute / graphics root constants
std::map<UINT64, BufMap> g_dShadow;                        // GPU-only buffers: address range -> the mapped bytes last copied into it
volatile LONG g_cCopyBuf, g_cCopyShadow, g_cRootView, g_cGTable;
std::unordered_map<ID3D12GraphicsCommandList*, ListCbv> g_dCbv;
volatile LONG g_cMaps, g_cCbvMiss, g_cCbvHit;
using CreateSigFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Resource*, UINT, const D3D12_RANGE*, void**);
using SetCbvFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
CreateSigFn o_CreateSig;
MapFn o_ResMap;
SetCbvFn o_SetCCbv, o_SetGCbv;
constexpr int SLOT_CREATESIG = 41, SLOT_RESMAP = 8, SLOT_SETCCBV = 37, SLOT_SETGCBV = 38;
const char* ArgName(int t)
{
    static const char* n[] = {"draw", "drawi", "dispatch", "vbv", "ibv", "const", "cbv", "srv", "uav", "rays", "mesh"};
    return t >= 0 && t < 11 ? n[t] : "?";
}
HRESULT STDMETHODCALLTYPE Hook_CreateSig(ID3D12Device* dev, const D3D12_COMMAND_SIGNATURE_DESC* d, ID3D12RootSignature* rs, REFIID iid, void** out)
{
    HRESULT hr = o_CreateSig(dev, d, rs, iid, out);
    if (SUCCEEDED(hr) && d && out && *out) {
        SigInfo si{};
        si.stride = d->ByteStride;
        si.n = d->NumArgumentDescs < 8 ? d->NumArgumentDescs : 8;
        char s[400] = "";
        int len = 0;
        for (UINT i = 0; i < si.n; i++) {
            si.a[i] = d->pArgumentDescs[i];
            const D3D12_INDIRECT_ARGUMENT_DESC& a = si.a[i];
            if (a.Type == D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT)
                len += sprintf_s(s + len, sizeof(s) - len, " const(p%u+%u x%u)", a.Constant.RootParameterIndex, a.Constant.DestOffsetIn32BitValues,
                                 a.Constant.Num32BitValuesToSet);
            else if (a.Type >= D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW && a.Type <= D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW)
                len += sprintf_s(s + len, sizeof(s) - len, " %s(p%u)", ArgName(int(a.Type)), a.ConstantBufferView.RootParameterIndex);
            else len += sprintf_s(s + len, sizeof(s) - len, " %s", ArgName(int(a.Type)));
        }
        AcquireSRWLockExclusive(&g_dLock);
        g_dSigs[static_cast<ID3D12CommandSignature*>(*out)] = si;
        ReleaseSRWLockExclusive(&g_dLock);
        Log("desc: command signature %p stride %u, %u args:%s%s", *out, d->ByteStride, d->NumArgumentDescs, s, rs ? " (with root signature)" : "");
    }
    return hr;
}
HRESULT STDMETHODCALLTYPE Hook_ResMap(ID3D12Resource* r, UINT sub, const D3D12_RANGE* rg, void** pp)
{
    HRESULT hr = o_ResMap(r, sub, rg, pp);
    if (SUCCEEDED(hr) && pp && *pp && sub == 0) {
        D3D12_RESOURCE_DESC d = r->GetDesc();
        UINT64 va = d.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? r->GetGPUVirtualAddress() : 0;
        if (va) {
            InterlockedIncrement(&g_cMaps);
            AcquireSRWLockExclusive(&g_dLock);
            auto it = g_dBufs.lower_bound(va);
            if (it != g_dBufs.begin()) {
                auto pv = std::prev(it);
                if (pv->first + pv->second.size > va) g_dBufs.erase(pv);
            }
            while (it != g_dBufs.end() && it->first < va + d.Width) it = g_dBufs.erase(it);
            g_dBufs[va] = {d.Width, static_cast<uint8_t*>(*pp)};
            g_dBufPtr[r] = static_cast<uint8_t*>(*pp);
            ReleaseSRWLockExclusive(&g_dLock);
        }
    }
    return hr;
}
void STDMETHODCALLTYPE Hook_SetCCbv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    o_SetCCbv(cl, idx, va);
    if (!g_dArmed || idx >= 12) return;
    AcquireSRWLockExclusive(&g_dLock);
    g_dCbv[cl].c[idx] = va;
    ReleaseSRWLockExclusive(&g_dLock);
}
void STDMETHODCALLTYPE Hook_SetGCbv(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)
{
    o_SetGCbv(cl, idx, va);
    if (!g_dArmed || idx >= 12) return;
    AcquireSRWLockExclusive(&g_dLock);
    g_dCbv[cl].g[idx] = va;
    ReleaseSRWLockExclusive(&g_dLock);
}
#define ROOTVIEW_HOOK(name, orig, field)                                                                  \
    SetCbvFn orig;                                                                                        \
    void STDMETHODCALLTYPE name(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)    \
    {                                                                                                     \
        orig(cl, idx, va);                                                                                \
        InterlockedIncrement(&g_cRootView);                                                               \
        if (!g_dArmed || idx >= 12) return;                                                               \
        AcquireSRWLockExclusive(&g_dLock);                                                                \
        g_dCbv[cl].field[idx] = va;                                                                       \
        ReleaseSRWLockExclusive(&g_dLock);                                                                \
    }
ROOTVIEW_HOOK(Hook_SetCSrv, o_SetCSrv, cs)
ROOTVIEW_HOOK(Hook_SetGSrv, o_SetGSrv, gs)
ROOTVIEW_HOOK(Hook_SetCUav, o_SetCUav, cu)
ROOTVIEW_HOOK(Hook_SetGUav, o_SetGUav, gu)
using SetGTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
SetGTableFn o_SetGTable;
void STDMETHODCALLTYPE Hook_SetGTable(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)
{
    o_SetGTable(cl, idx, h);
    InterlockedIncrement(&g_cGTable);
}
using CopyBufFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, UINT64, ID3D12Resource*, UINT64, UINT64);
CopyBufFn o_CopyBuf;
constexpr int SLOT_COPYBUF = 15, SLOT_SETGTABLE = 32, SLOT_SETCSRV = 39, SLOT_SETGSRV = 40, SLOT_SETCUAV = 41, SLOT_SETGUAV = 42;
void STDMETHODCALLTYPE Hook_CopyBuf(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, UINT64 dOff, ID3D12Resource* src, UINT64 sOff, UINT64 n)
{
    o_CopyBuf(cl, dst, dOff, src, sOff, n);
    InterlockedIncrement(&g_cCopyBuf);
    if (g_histMode != 3 || !dst || !src || !n) return;
    UINT64 va = dst->GetGPUVirtualAddress();
    if (!va) return;
    va += dOff;
    AcquireSRWLockExclusive(&g_dLock);
    auto is = g_dBufPtr.find(src);
    if (is != g_dBufPtr.end()) {
        auto it = g_dShadow.lower_bound(va);
        if (it != g_dShadow.begin()) {
            auto pv = std::prev(it);
            if (pv->first + pv->second.size > va) {   // keep the part in front of the new range
                pv->second.size = va - pv->first;
            }
        }
        while (it != g_dShadow.end() && it->first < va + n) it = g_dShadow.erase(it);
        g_dShadow[va] = {n, is->second + sOff};
        InterlockedIncrement(&g_cCopyShadow);
    }
    ReleaseSRWLockExclusive(&g_dLock);
}
// call census: every command-list vtable slot gets a tiny counting stub (lock inc [counter]; jmp [original]), so the
// 5 s report shows which calls the game really makes. Slots other hooks own are chained, not replaced.
void** g_listVtPatched;   // the vtable the census patched (from our own list)
constexpr int kCensusLo = 9, kCensusHi = 85;
struct CensusStub { uint8_t code[16]; volatile LONG64 count; void* orig; };
CensusStub* g_census2;
int g_census2Hi;
void CensusInstall(void* list)
{
    auto** vt = *reinterpret_cast<void***>(list);
    auto* st = static_cast<CensusStub*>(VirtualAlloc(nullptr, sizeof(CensusStub) * 128, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!st) return;
    HMODULE home = nullptr, m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(vt[80]), &home);
    int hi = kCensusLo - 1;
    for (int i = kCensusLo; i <= kCensusHi; i++) {
        if (i > 80) {   // newer interfaces: only while the slot still points into the same DLL
            MEMORY_BASIC_INFORMATION mbi{};
            if (!VirtualQuery(&vt[i], &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) break;
            m = nullptr;
            if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(vt[i]), &m) ||
                m != home)
                break;
        }
        CensusStub& c = st[i];
        const uint8_t code[14] = {0xF0, 0x48, 0xFF, 0x05, 8, 0, 0, 0,     // lock inc qword [rip+9]  -> count (at +16)
                                  0xFF, 0x25, 10, 0, 0, 0};                    // jmp [rip+10]            -> orig  (at +24)
        memcpy(c.code, code, sizeof(code));
        DWORD old;
        if (!VirtualProtect(&vt[i], sizeof(void*), PAGE_READWRITE, &old)) break;
        c.orig = vt[i];
        InterlockedExchangePointer(&vt[i], c.code);
        VirtualProtect(&vt[i], sizeof(void*), old, &old);
        hi = i;
    }
    FlushInstructionCache(GetCurrentProcess(), st, sizeof(CensusStub) * 128);
    g_census2Hi = hi;
    g_listVtPatched = vt;
    g_census2 = st;
    Log("desc: call census on command-list slots %d-%d", kCensusLo, hi);
}
void CensusReport()
{
    if (!g_census2) return;
    char s[1800];
    int len = 0;
    for (int i = kCensusLo; i <= g_census2Hi && len < 1700; i++) {
        LONG64 n = InterlockedExchange64(&g_census2[i].count, 0);
        if (n) len += sprintf_s(s + len, sizeof(s) - len, " %d:%lld", i, n);
    }
    Log("desc: calls per 5s by slot -%s", len ? s : " none");
}
bool DescSafeCopy(void* dst, const void* src, size_t n);
// where does an address live: "module+rva"
void WhereIs(const void* p, char* out, size_t cap)
{
    HMODULE m = nullptr;
    wchar_t w[MAX_PATH] = L"";
    if (p && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(p), &m) && m) {
        GetModuleFileNameW(m, w, MAX_PATH);
        const wchar_t* b = wcsrchr(w, L'\\');
        sprintf_s(out, cap, "%ls+%llx", b ? b + 1 : w, (unsigned long long)(reinterpret_cast<const uint8_t*>(p) - reinterpret_cast<const uint8_t*>(m)));
    } else sprintf_s(out, cap, "%p", p);
}
// one-off: what kind of object is a list the game really records into?
void ListProbe(ID3D12GraphicsCommandList* cl, const char* from)
{
    static ID3D12GraphicsCommandList* seen[6];
    static volatile LONG n;
    for (int i = 0; i < 6; i++)
        if (seen[i] == cl) return;
    LONG k = InterlockedIncrement(&n) - 1;
    if (k >= 6) return;
    seen[k] = cl;
    void** vt = *reinterpret_cast<void***>(cl);
    char a[300], b[300];
    WhereIs(vt, a, sizeof(a));
    WhereIs(g_listVtPatched, b, sizeof(b));
    Log("probe %s list %p type %d: vtable %s, patched vtable %s (%s)", from, (void*)cl, int(cl->GetType()), a, b, vt == g_listVtPatched ? "same" : "DIFFERENT");
    static const int slots[] = {12, 13, 21, 25, 29, 30, 31, 32, 37, 38, 39, 40, 43, 44, 46, 59};
    for (int sl : slots) {
        void* cur = vt[sl];
        bool stub = g_census2 && cur == g_census2[sl].code;
        void* fn = cur;
        // follow our own chain to the real function
        if (stub) fn = g_census2[sl].orig;
        uint8_t by[16] = {};
        DescSafeCopy(by, fn, 16);
        WhereIs(fn, a, sizeof(a));
        Log("probe   slot %d: %s -> %s, bytes %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", sl, stub ? "our stub" : "NOT ours", a, by[0], by[1], by[2],
            by[3], by[4], by[5], by[6], by[7], by[8], by[9], by[10], by[11]);
    }
    // the object's first words: other vtables (other interfaces) show up as pointers into a DLL's data
    void* w[24] = {};
    DescSafeCopy(w, cl, sizeof(w));
    for (int i = 0; i < 24; i++) {
        HMODULE m = nullptr;
        if (w[i] && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(w[i]), &m) && m) {
            WhereIs(w[i], a, sizeof(a));
            Log("probe   object +0x%02x: %s", i * 8, a);
        }
    }
    static const GUID* ids[] = {&__uuidof(ID3D12GraphicsCommandList), &__uuidof(ID3D12GraphicsCommandList1), &__uuidof(ID3D12GraphicsCommandList4),
                                &__uuidof(ID3D12GraphicsCommandList7), &__uuidof(ID3D12GraphicsCommandList9), &__uuidof(ID3D12GraphicsCommandList10)};
    static const char* nm[] = {"List", "List1", "List4", "List7", "List9", "List10"};
    for (int i = 0; i < 6; i++) {
        IUnknown* u = nullptr;
        HRESULT hr = cl->QueryInterface(*ids[i], reinterpret_cast<void**>(&u));
        if (SUCCEEDED(hr) && u) {
            WhereIs(*reinterpret_cast<void***>(u), a, sizeof(a));
            Log("probe   as %s: %p vtable %s", nm[i], (void*)u, a);
            u->Release();
        } else Log("probe   as %s: no (0x%08lx)", nm[i], hr);
    }
}
bool DescSafeCopy(void* dst, const void* src, size_t n)
{
    __try {
        memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
// words that are indices of tracked textures in the bindless heap (g_dLock held)
int DescScanWords(const UINT* w, int n, char* s, int len, int cap, int total)
{
    for (int k = 0; k < n && len < cap; k++) {
        UINT v = w[k];
        if (!v) continue;
        for (auto& hp : g_dHeaps) {
            if (hp.n < 100000 || v >= hp.n) continue;
            auto d = g_dMap.find(hp.cpu + SIZE_T(v) * g_dInc);
            if (d == g_dMap.end()) continue;
            const D3D12_RESOURCE_DESC& rd = d->second.rd;
            len += sprintf_s(s + len, total - len, " +%x=%u:%c%p:%llux%u:f%d:m%u", k * 4, v, d->second.uav ? 'U' : 'S', (void*)d->second.res, rd.Width,
                             rd.Height, int(rd.Format), rd.MipLevels);
        }
    }
    return len;
}
void DescDumpCb(LONG64 f, ID3D12GraphicsCommandList* cl, const char* tag, int idx, UINT64 va)
{
    static uint8_t buf[2048];
    static SRWLOCK one = SRWLOCK_INIT;   // one dump at a time (the static buffer)
    AcquireSRWLockExclusive(&one);
    UINT got = 0;
    uint8_t* src = nullptr;
    AcquireSRWLockShared(&g_dLock);
    auto it = g_dBufs.upper_bound(va);
    if (it != g_dBufs.begin()) {
        --it;
        if (va < it->first + it->second.size) {
            UINT64 left = it->first + it->second.size - va;
            got = UINT(left < sizeof(buf) ? left : sizeof(buf)) & ~3u;
            src = it->second.ptr + (va - it->first);
        }
    }
    const char* how = "mapped";
    if (!src) {
        auto sh = g_dShadow.upper_bound(va);
        if (sh != g_dShadow.begin()) {
            --sh;
            if (va < sh->first + sh->second.size) {
                UINT64 left = sh->first + sh->second.size - va;
                got = UINT(left < sizeof(buf) ? left : sizeof(buf)) & ~3u;
                src = sh->second.ptr + (va - sh->first);
                how = "copied";
            }
        }
    }
    ReleaseSRWLockShared(&g_dLock);
    if (!src || !DescSafeCopy(buf, src, got)) {
        InterlockedIncrement(&g_cCbvMiss);
        Log("  cb F%lld list %p %s%d va %llx: not readable (%s)", f, (void*)cl, tag, idx, (unsigned long long)va, src ? "fault" : "no mapped buffer");
        ReleaseSRWLockExclusive(&one);
        return;
    }
    InterlockedIncrement(&g_cCbvHit);
    char s[1800];
    AcquireSRWLockShared(&g_dLock);
    int len = DescScanWords(reinterpret_cast<const UINT*>(buf), int(got / 4), s, 0, 1650, sizeof(s));
    ReleaseSRWLockShared(&g_dLock);
    Log("  cb F%lld list %p %s%d va %llx read %u (%s):%s", f, (void*)cl, tag, idx, (unsigned long long)va, got, how, len ? s : " (no texture indices)");
    const UINT* w = reinterpret_cast<const UINT*>(buf);
    UINT words = got / 4;
    while (words && !w[words - 1]) words--;   // trailing zeros
    for (UINT o = 0; o < words; o += 32) {
        int l = 0;
        for (UINT k = o; k < o + 32 && k < words; k++) l += sprintf_s(s + l, sizeof(s) - l, " %08x", w[k]);
        Log("  cbw %s%d +%03x:%s", tag, idx, o * 4, s);
    }
    ReleaseSRWLockExclusive(&one);
}
// round 4 (2026-11-11): the probe showed every command list carries a PRIVATE vtable inside the object, in which the
// hot calls (draws, Dispatch, pipeline, root signature, every root binding, viewports, IA) point straight into the
// driver (nvwgf2umx). Patches on D3D12Core's shared vtable never see those. So: at every Reset (not hot, reaches us)
// the list's private table gets our hooks for the hot calls we care about; each calls the driver function it replaced.
void* g_hot[64];                 // slot -> the driver function first seen there
volatile LONG g_hotPatched, g_hotOther, g_hotCalls[64];
void DescLogHot(ID3D12GraphicsCommandList* cl, const char* kind, bool comp, UINT x, UINT y, UINT z);
#define HOT_VIEW(name, slot, field)                                                                       \
    void STDMETHODCALLTYPE name(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_VIRTUAL_ADDRESS va)    \
    {                                                                                                     \
        reinterpret_cast<SetCbvFn>(g_hot[slot])(cl, idx, va);                                             \
        InterlockedIncrement(&g_hotCalls[slot]);                                                          \
        if (!g_dArmed || idx >= 12) return;                                                               \
        AcquireSRWLockExclusive(&g_dLock);                                                                \
        g_dCbv[cl].field[idx] = va;                                                                       \
        ReleaseSRWLockExclusive(&g_dLock);                                                                \
    }
HOT_VIEW(Hot_CCbv, 37, c)
HOT_VIEW(Hot_GCbv, 38, g)
HOT_VIEW(Hot_CSrv, 39, cs)
HOT_VIEW(Hot_GSrv, 40, gs)
HOT_VIEW(Hot_CUav, 41, cu)
HOT_VIEW(Hot_GUav, 42, gu)
#define HOT_TABLE(name, slot, field)                                                                      \
    void STDMETHODCALLTYPE name(ID3D12GraphicsCommandList* cl, UINT idx, D3D12_GPU_DESCRIPTOR_HANDLE h)   \
    {                                                                                                     \
        reinterpret_cast<SetGTableFn>(g_hot[slot])(cl, idx, h);                                           \
        InterlockedIncrement(&g_hotCalls[slot]);                                                          \
        if ((!g_dArmed && g_histSwap < 8) || idx >= 12) return;                                                       \
        AcquireSRWLockExclusive(&g_dLock);                                                                \
        g_dCbv[cl].field[idx] = h.ptr;                                                                    \
        ReleaseSRWLockExclusive(&g_dLock);                                                                \
    }
HOT_TABLE(Hot_CTable, 31, ct)
HOT_TABLE(Hot_GTable, 32, gt)
#define HOT_CONST1(name, slot, map)                                                                       \
    void STDMETHODCALLTYPE name(ID3D12GraphicsCommandList* cl, UINT idx, UINT v, UINT off)                \
    {                                                                                                     \
        reinterpret_cast<SetC32Fn>(g_hot[slot])(cl, idx, v, off);                                         \
        InterlockedIncrement(&g_hotCalls[slot]);                                                          \
        if (!g_dArmed || idx >= 8 || off >= 16) return;                                                   \
        AcquireSRWLockExclusive(&g_dLock);                                                                \
        HotConsts& c = map[cl];                                                                           \
        c.v[idx][off] = v;                                                                                \
        if (c.n[idx] < off + 1) c.n[idx] = off + 1;                                                       \
        ReleaseSRWLockExclusive(&g_dLock);                                                                \
    }
HOT_CONST1(Hot_CConst, 33, g_hotCC)
HOT_CONST1(Hot_GConst, 34, g_hotGC)
#define HOT_CONSTS(name, slot, map)                                                                       \
    void STDMETHODCALLTYPE name(ID3D12GraphicsCommandList* cl, UINT idx, UINT n, const void* p, UINT off) \
    {                                                                                                     \
        reinterpret_cast<SetC32sFn>(g_hot[slot])(cl, idx, n, p, off);                                     \
        InterlockedIncrement(&g_hotCalls[slot]);                                                          \
        if (!g_dArmed || idx >= 8 || !p) return;                                                          \
        AcquireSRWLockExclusive(&g_dLock);                                                                \
        HotConsts& c = map[cl];                                                                           \
        for (UINT i = 0; i < n && off + i < 16; i++) c.v[idx][off + i] = static_cast<const UINT*>(p)[i];  \
        UINT top = off + n > 16 ? 16 : off + n;                                                           \
        if (c.n[idx] < top) c.n[idx] = top;                                                               \
        ReleaseSRWLockExclusive(&g_dLock);                                                                \
    }
HOT_CONSTS(Hot_CConsts, 35, g_hotCC)
HOT_CONSTS(Hot_GConsts, 36, g_hotGC)
using HotPsoFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
void STDMETHODCALLTYPE Hot_SetPso(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso)
{
    reinterpret_cast<HotPsoFn>(g_hot[25])(cl, pso);
    InterlockedIncrement(&g_hotCalls[25]);
    if (!g_dArmed) return;
    AcquireSRWLockExclusive(&g_dLock);
    g_dCbv[cl].pso = pso;
    ReleaseSRWLockExclusive(&g_dLock);
}
using HotDispFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT);
// hist_swap=8 (2026-11-11, needs history_diag=3 for the section names): the game copies the scene colour into a second
// full-size image once per frame; the "RenderMode::World" compute passes of the NEXT frame read that copy - in alternate-eye
// stereo the other eye's picture. Keep our own copy per eye (taken on the game's list right after its copy) and point
// those passes' descriptors at this eye's copy from two frames ago. Nothing of the game's is written or swapped.
struct S8State { ID3D12Resource* target; ID3D12Resource* stash[2]; LONG64 stashFrame[2]; };
S8State g_s8 = {nullptr, {nullptr, nullptr}, {-10, -10}};
// second version (2026-11-11): the first one matched the section name "RenderMode::World" and caught under one reader per
// frame - the names on a list are not reliable. Now EVERY compute launch, indirect launch and non-indexed draw that holds
// the scene copy and is recorded before this frame's copy is made gets the eye's own (hist_swap=8) or a never-written
// black image (hist_swap=12, the probe: do the reflections come from this image at all?).
LONG64 g_s8CopyFrame = -1;
ID3D12Resource* g_s8Blank;
volatile LONG g_s8Saves, g_s8Redir, g_s8Stale;
void S8OnCopy(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src)
{
    if ((g_histSwap != 8 && g_histSwap != 12 && g_histSwap != 13) || !g_rtW || !dst || !src) return;
    D3D12_RESOURCE_DESC a = src->GetDesc(), b = dst->GetDesc();
    if (a.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || a.Format != DXGI_FORMAT_R11G11B10_FLOAT || b.Format != a.Format || a.Width != g_rtW ||
        b.Width != a.Width || b.Height != a.Height || a.MipLevels != 1 || b.MipLevels != 1 || a.SampleDesc.Count != 1)
        return;
    if (g_histSwap == 13) {
        if (g_s13.scene != dst) Log("hist13: the scene copy is %p", (void*)dst);
        g_s13.scene = dst;
        return;
    }
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    int eye = e.eye & 1;
    LONG64 frame = LONG64(e.frameNo);
    g_s8CopyFrame = frame;
    if (g_s8.stashFrame[eye] == frame) return;
    for (int q = 0; q < 2; q++) {
        if (g_s8.stash[q]) {
            D3D12_RESOURCE_DESC c = g_s8.stash[q]->GetDesc();
            if (c.Width != a.Width || c.Height != a.Height) {
                g_s8.stash[q] = nullptr;   // (leaked on a size change: a test switch)
                g_s8.stashFrame[q] = -10;
            }
        }
        if (!g_s8.stash[q]) {
            ID3D12Device* dev = nullptr;
            if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev)))) return;
            D3D12_RESOURCE_DESC sd = a;
            sd.Flags = D3D12_RESOURCE_FLAG_NONE;
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_s8.stash[q]))))
                g_s8.stash[q] = nullptr;
            dev->Release();
            Log("hist8: stash %d %s (%llux%u)", q, g_s8.stash[q] ? "ready" : "FAILED", a.Width, a.Height);
            if (!g_s8.stash[q]) return;
        }
    }
    ID3D12GraphicsCommandList7* l7 = nullptr;
    if (FAILED(cl->QueryInterface(IID_PPV_ARGS(&l7))) || !l7) return;
    ID3D12Resource* st = g_s8.stash[eye];
    EBarrier(l7, st, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COMMON,
             D3D12_BARRIER_ACCESS_COPY_DEST);
    l7->CopyResource(st, src);
    EBarrier(l7, st, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_DEST,
             D3D12_BARRIER_ACCESS_COMMON);
    l7->Release();
    if (g_s8.target != dst) Log("hist8: the scene copy is %p (from %p), section seen on its list", (void*)dst, (void*)src);
    g_s8.target = dst;
    g_s8.stashFrame[eye] = frame;
    if (InterlockedIncrement(&g_s8Saves) % 450 == 0)
        Log("hist8: %ld copies kept, %ld descriptors pointed at the eye's own copy, %ld dispatches without one from two frames ago (per 450 frames)",
            InterlockedExchange(&g_s8Saves, 0), InterlockedExchange(&g_s8Redir, 0), InterlockedExchange(&g_s8Stale, 0));
}
void S8OnDispatch(ID3D12GraphicsCommandList* cl)
{
    ID3D12Resource* target = g_s8.target;
    if (!target || !g_dInc) return;
    SIZE_T at[8];
    int n = 0;
    AcquireSRWLockShared(&g_dLock);
    auto ic = g_dConsts.find(cl);
    auto ib = g_dCbv.find(cl);
    if (ib != g_dCbv.end()) {
      for (int set = 0; set < 2; set++) {
        const UINT64* tb = set ? ib->second.gt : ib->second.ct;
        for (int p = 0; p < 12; p++) {
            if (!tb[p]) continue;
            for (auto& hp : g_dHeaps) {
                if (tb[p] < hp.gpu || tb[p] >= hp.gpu + UINT64(hp.n) * g_dInc) continue;
                UINT64 a0 = (tb[p] - hp.gpu) / g_dInc, stop = a0 + 16;
                for (int q = 0; q < 12; q++) {
                    if (q == p || !tb[q] || tb[q] < hp.gpu) continue;
                    UINT64 o = (tb[q] - hp.gpu) / g_dInc;
                    if (o > a0 && o < stop) stop = o;
                }
                for (UINT64 k = a0; k < stop && k < hp.n && n < 8; k++) {
                    SIZE_T cpu = hp.cpu + SIZE_T(k) * g_dInc;
                    auto d = g_dMap.find(cpu);
                    if (d != g_dMap.end() && !d->second.uav && d->second.res == target) at[n++] = cpu;
                }
            }
        }
      }
    }
    ReleaseSRWLockShared(&g_dLock);
    if (!n) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    int eye = e.eye & 1;
    if (g_s8CopyFrame == LONG64(e.frameNo)) return;   // this frame's copy is made: these readers want it
    if (g_histSwap == 12) {
        ID3D12Device* dv = nullptr;
        if (!g_s8.stash[0] || FAILED(cl->GetDevice(IID_PPV_ARGS(&dv)))) return;
        if (!g_s8Blank) {
            D3D12_RESOURCE_DESC sd = g_s8.stash[0]->GetDesc();
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dv->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_s8Blank)))) g_s8Blank = nullptr;
            Log("hist12: blank scene copy %s", g_s8Blank ? "ready" : "FAILED");
        }
        for (int i = 0; i < n && g_s8Blank; i++) {
            D3D12_CPU_DESCRIPTOR_HANDLE h{at[i]};
            dv->CreateShaderResourceView(g_s8Blank, nullptr, h);
            InterlockedIncrement(&g_s8Redir);
        }
        dv->Release();
        return;
    }
    if (!g_s8.stash[eye] || g_s8.stashFrame[eye] != LONG64(e.frameNo) - 2) {
        InterlockedIncrement(&g_s8Stale);
        return;
    }
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev)))) return;
    for (int i = 0; i < n; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{at[i]};
        dev->CreateShaderResourceView(g_s8.stash[eye], nullptr, h);   // (through our own hook: the map follows)
        InterlockedIncrement(&g_s8Redir);
    }
    dev->Release();
}
// hist_swap=9 (2026-11-11, needs history_diag=3): the shot with the real GPU order showed the section
// "CPresentationView::RenderRTBufferEffectsSSGI" (one full-screen draw, indirect dispatches) reading the quarter-size
// colour pyramid (R11G11B10, 10 mips) that the frame BEFORE built at its end - the other eye's picture. Keep a copy of the
// finished pyramid per eye and point that section's descriptors at this eye's copy from two frames ago.
// curFrame / curEye: the frame as the SSGI section saw it. The pyramid is built at the very end of the frame's recording,
// where the frame queue has already moved on (the first build labelled every copy with the NEXT frame and eye: 0 re-points).
struct S9State { ID3D12Resource* target; ID3D12Resource* stash[2]; LONG64 stashFrame[2]; int done; LONG64 curFrame; int curEye; };
S9State g_s9 = {nullptr, {nullptr, nullptr}, {-10, -10}, 0, -1, 0};
volatile LONG g_s9StaleLog;
ID3D12Resource* g_s9Blank;   // hist_swap=10: never written
volatile LONG g_s9Saves, g_s9Redir, g_s9Stale;
void S9OnBarrier(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    if ((g_histSwap != 9 && g_histSwap != 10 && g_histSwap != 13 && g_histSwap != 15 && !ReflFixOn()) || !g || !cl || !g_rtW) return;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            D3D12_RESOURCE_DESC rd = t.pResource->GetDesc();
            if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.Format != DXGI_FORMAT_R11G11B10_FLOAT || rd.Width != g_rtW / 4 || rd.MipLevels < 8)
                continue;
            if (g_histSwap == 0) {   // reflection_fix
                ReflFixOnBarrier(cl, t, rd);
                continue;
            }
            if (g_histSwap == 13 || g_histSwap == 15) {
                g_s13.pyr = t.pResource;
                continue;
            }
            if (t.LayoutAfter == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS) {   // the frame's pyramid begins (mip 0 from the scene)
                g_s9.done = 0;
                continue;
            }
            if (t.LayoutBefore != D3D12_BARRIER_LAYOUT_RENDER_TARGET || t.LayoutAfter != D3D12_BARRIER_LAYOUT_SHADER_RESOURCE) continue;
            if (++g_s9.done != int(rd.MipLevels)) continue;
            // the last mip is done: every level is a shader resource now
            EyeRender e;
            if (!XrPeekRenderFrame(&e) || e.eye < 0) continue;
            int eye = e.eye & 1;
            LONG64 saveFrame = LONG64(e.frameNo);
            if (g_s9.curFrame >= 0) eye = g_s9.curEye, saveFrame = g_s9.curFrame;
            for (int q = 0; q < 2; q++) {
                if (g_s9.stash[q]) {
                    D3D12_RESOURCE_DESC c = g_s9.stash[q]->GetDesc();
                    if (c.Width != rd.Width || c.Height != rd.Height || c.MipLevels != rd.MipLevels) {
                        g_s9.stash[q] = nullptr;
                        g_s9.stashFrame[q] = -10;
                    }
                }
                if (!g_s9.stash[q]) {
                    ID3D12Device* dev = nullptr;
                    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev)))) return;
                    D3D12_RESOURCE_DESC sd = rd;
                    sd.Flags = D3D12_RESOURCE_FLAG_NONE;
                    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_s9.stash[q]))))
                        g_s9.stash[q] = nullptr;
                    dev->Release();
                    Log("hist9: stash %d %s (%llux%u, %u mips)", q, g_s9.stash[q] ? "ready" : "FAILED", rd.Width, rd.Height, rd.MipLevels);
                    if (!g_s9.stash[q]) return;
                }
            }
            ID3D12Resource* r = t.pResource;
            ID3D12Resource* st = g_s9.stash[eye];
            EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                     D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
            EBarrier(cl, st, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_SYNC_COPY,
                     D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_DEST);
            cl->CopyResource(st, r);
            EBarrier(cl, st, D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_LAYOUT_COMMON, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                     D3D12_BARRIER_ACCESS_COPY_DEST, D3D12_BARRIER_ACCESS_COMMON);
            EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_SYNC_ALL,
                     D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
            if (g_s9.target != r) Log("hist9: the colour pyramid is %p", (void*)r);
            g_s9.target = r;
            g_s9.stashFrame[eye] = saveFrame;
            if (InterlockedIncrement(&g_s9Saves) % 450 == 0)
                Log("hist9: %ld pyramids kept, %ld descriptors pointed at the eye's own, %ld launches without one from two frames ago (per 450 frames)",
                    InterlockedExchange(&g_s9Saves, 0), InterlockedExchange(&g_s9Redir, 0), InterlockedExchange(&g_s9Stale, 0));
        }
    }
}
void S9Redirect(ID3D12GraphicsCommandList* cl)
{
    ID3D12Resource* target = g_s9.target;
    if (!target || !g_dInc) return;
    SIZE_T at[8];
    int n = 0;
    AcquireSRWLockShared(&g_dLock);
    auto ic = g_dConsts.find(cl);
    auto ib = g_dCbv.find(cl);
    if (ic != g_dConsts.end() && ib != g_dCbv.end() && strstr(ic->second.ev, "RenderRTBufferEffectsSSGI")) {
        for (int set = 0; set < 2; set++) {
            const UINT64* tb = set ? ib->second.gt : ib->second.ct;
            for (int p = 0; p < 12; p++) {
                if (!tb[p]) continue;
                for (auto& hp : g_dHeaps) {
                    if (tb[p] < hp.gpu || tb[p] >= hp.gpu + UINT64(hp.n) * g_dInc) continue;
                    UINT64 a0 = (tb[p] - hp.gpu) / g_dInc, stop = a0 + 16;
                    for (int q = 0; q < 12; q++) {
                        if (q == p || !tb[q] || tb[q] < hp.gpu) continue;
                        UINT64 o = (tb[q] - hp.gpu) / g_dInc;
                        if (o > a0 && o < stop) stop = o;
                    }
                    for (UINT64 k = a0; k < stop && k < hp.n && n < 8; k++) {
                        SIZE_T cpu = hp.cpu + SIZE_T(k) * g_dInc;
                        auto d = g_dMap.find(cpu);
                        if (d != g_dMap.end() && !d->second.uav && d->second.res == target) at[n++] = cpu;
                    }
                }
            }
        }
    }
    ReleaseSRWLockShared(&g_dLock);
    if (!n) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    int eye = e.eye & 1;
    g_s9.curFrame = LONG64(e.frameNo);
    g_s9.curEye = eye;
    if (g_histSwap == 10) {
        ID3D12Device* dv = nullptr;
        if (!g_s9.stash[0] || FAILED(cl->GetDevice(IID_PPV_ARGS(&dv)))) return;
        if (!g_s9Blank) {
            D3D12_RESOURCE_DESC sd = g_s9.stash[0]->GetDesc();
            D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
            if (FAILED(dv->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &sd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_s9Blank)))) g_s9Blank = nullptr;
            Log("hist10: blank pyramid %s", g_s9Blank ? "ready" : "FAILED");
        }
        for (int i = 0; i < n && g_s9Blank; i++) {
            D3D12_CPU_DESCRIPTOR_HANDLE h{at[i]};
            dv->CreateShaderResourceView(g_s9Blank, nullptr, h);
            InterlockedIncrement(&g_s9Redir);
        }
        dv->Release();
        return;
    }
    if (!g_s9.stash[eye] || g_s9.stashFrame[eye] != LONG64(e.frameNo) - 2) {
        if (InterlockedIncrement(&g_s9StaleLog) <= 12)
            Log("hist9: no copy for frame %lld eye %d (kept: eye 0 from frame %lld, eye 1 from frame %lld)", LONG64(e.frameNo), eye, g_s9.stashFrame[0],
                g_s9.stashFrame[1]);
        InterlockedIncrement(&g_s9Stale);
        return;
    }
    ID3D12Device* dev = nullptr;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev)))) return;
    for (int i = 0; i < n; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{at[i]};
        dev->CreateShaderResourceView(g_s9.stash[eye], nullptr, h);
        InterlockedIncrement(&g_s9Redir);
    }
    dev->Release();
}
// hist_swap=14: the black probe by image class (2026-11-11). hist_swap=13 (the scene copy and the colour pyramid swapped
// at the true frame start) left the doubling, so the second reflection comes from another image kept across frames.
// Every compute launch, indirect launch and non-indexed draw reading a texture of the class picked by hist_extra (live)
// gets a never-written one of the same shape instead. Which class makes the reflection (or only its double) go?
//   1 full R10G10B10A2 (shadow-mask filter pair)   2 full R16G16F   3 full RGBA8   4 full R32F with mips (depth pyramids)
//   5 half R8   6 full R8_UINT   7 quarter RGBA16F   8 half R11G11B10   9 quarter R11G11B10 with mips (colour pyramid)
//   10 full R11G11B10 (scene colour and its copy, every reader)
ID3D12Resource* g_s14Blank[16];
volatile LONG g_s14Redir;
bool S14Match(int c, const D3D12_RESOURCE_DESC& rd)
{
    UINT64 w = g_rtW;
    switch (c) {
    case 1: return rd.Format == DXGI_FORMAT_R10G10B10A2_UNORM && rd.Width == w;
    case 2: return rd.Format == DXGI_FORMAT_R16G16_FLOAT && rd.Width == w;
    case 3: return rd.Format == DXGI_FORMAT_R8G8B8A8_UNORM && rd.Width == w;
    case 4: return rd.Format == DXGI_FORMAT_R32_FLOAT && rd.Width == w && rd.MipLevels > 1;
    case 5: return rd.Format == DXGI_FORMAT_R8_UNORM && rd.Width == w / 2;
    case 6: return rd.Format == DXGI_FORMAT_R8_UINT && rd.Width == w;
    case 7: return rd.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && rd.Width == w / 4;
    case 8: return rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && rd.Width == w / 2;
    case 9: return rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && rd.Width == w / 4 && rd.MipLevels > 1;
    case 10: return rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && rd.Width == w && rd.MipLevels == 1;
    }
    return false;
}
void S14Redirect(ID3D12GraphicsCommandList* cl)
{
    int c = g_histExtra;
    if (c < 1 || c > 10 || !g_dInc || !g_rtW) return;
    SIZE_T at[12];
    int n = 0;
    D3D12_RESOURCE_DESC like{};
    ID3D12Resource* blank = g_s14Blank[c];
    AcquireSRWLockShared(&g_dLock);
    auto ic = g_dConsts.find(cl);
    auto ib = g_dCbv.find(cl);
    if (ib != g_dCbv.end() && !(ic != g_dConsts.end() && strstr(ic->second.ev, "FinalCombine"))) {
        for (int set = 0; set < 2; set++) {
            const UINT64* tb = set ? ib->second.gt : ib->second.ct;
            for (int p = 0; p < 12; p++) {
                if (!tb[p]) continue;
                for (auto& hp : g_dHeaps) {
                    if (tb[p] < hp.gpu || tb[p] >= hp.gpu + UINT64(hp.n) * g_dInc) continue;
                    UINT64 a0 = (tb[p] - hp.gpu) / g_dInc, stop = a0 + 16;
                    for (int q = 0; q < 12; q++) {
                        if (q == p || !tb[q] || tb[q] < hp.gpu) continue;
                        UINT64 o = (tb[q] - hp.gpu) / g_dInc;
                        if (o > a0 && o < stop) stop = o;
                    }
                    for (UINT64 k = a0; k < stop && k < hp.n && n < 12; k++) {
                        SIZE_T cpu = hp.cpu + SIZE_T(k) * g_dInc;
                        auto d = g_dMap.find(cpu);
                        if (d == g_dMap.end() || d->second.uav || d->second.res == blank || !S14Match(c, d->second.rd)) continue;
                        if (n && (d->second.rd.Height != like.Height || d->second.rd.MipLevels != like.MipLevels)) continue;
                        at[n++] = cpu;
                        like = d->second.rd;
                    }
                }
            }
        }
    }
    ReleaseSRWLockShared(&g_dLock);
    if (!n) return;
    ID3D12Device* dv = nullptr;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dv)))) return;
    if (blank) {
        D3D12_RESOURCE_DESC bd = blank->GetDesc();
        if (bd.Width != like.Width || bd.Height != like.Height || bd.MipLevels != like.MipLevels || bd.Format != like.Format) {
            dv->Release();
            return;   // (another shape of the class: left alone)
        }
    } else {
        like.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(dv->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &like, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&blank)))) blank = nullptr;
        g_s14Blank[c] = blank;
        Log("hist14: class %d blank %s (%llux%u fmt %d mips %u)", c, blank ? "ready" : "FAILED", like.Width, like.Height, int(like.Format), like.MipLevels);
    }
    for (int i = 0; i < n && blank; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{at[i]};
        dv->CreateShaderResourceView(blank, nullptr, h);
        if (InterlockedIncrement(&g_s14Redir) % 3000 == 0) Log("hist14: 3000 inputs re-pointed (class %d now)", c);
    }
    dv->Release();
}
void STDMETHODCALLTYPE Hot_Dispatch(ID3D12GraphicsCommandList* cl, UINT x, UINT y, UINT z)
{
    if (g_histSwap == 14) S14Redirect(cl);
    if (g_histSwap == 9 || g_histSwap == 10) S9Redirect(cl);
    if (g_histSwap == 8 || g_histSwap == 12) S8OnDispatch(cl);
    reinterpret_cast<HotDispFn>(g_hot[14])(cl, x, y, z);
    InterlockedIncrement(&g_hotCalls[14]);
    if (g_dArmed) DescLogHot(cl, "dispatch", true, x, y, z);
}
volatile LONG g_hotDrawLines;
// the render target a list draws into (from OMSetRenderTargets), so full-screen passes can be told apart
void DescOnSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts)
{
    RtvInfo ri{};
    if (n && rts) {
        AcquireSRWLockShared(&g_rtvLock);
        auto it = g_rtv.find(rts[0].ptr);
        if (it != g_rtv.end()) ri = it->second;
        ReleaseSRWLockShared(&g_rtvLock);
    }
    AcquireSRWLockExclusive(&g_dLock);
    ListCbv& c = g_dCbv[cl];
    c.rt = ri.res, c.rtW = ri.w, c.rtH = ri.h, c.rtFmt = ri.fmt, c.fresh = true;
    ReleaseSRWLockExclusive(&g_dLock);
}
bool HotDrawWanted(ID3D12GraphicsCommandList* cl)   // draws: the first one after each render-target bind (400 per shot)
{
    if (g_hotDrawLines > 400) return false;
    bool hit = false;
    AcquireSRWLockExclusive(&g_dLock);
    auto ib = g_dCbv.find(cl);
    if (ib != g_dCbv.end() && ib->second.fresh) {
        ib->second.fresh = false;
        hit = ib->second.rt && ib->second.rtW >= 300;
    }
    ReleaseSRWLockExclusive(&g_dLock);
    return hit;
}
// a draw that samples a full-size R11G11B10 image (the scene colour or a copy of it): water and the post passes. One per
// pipeline, 80 per shot.
std::unordered_set<void*> g_hotScenePso;
volatile LONG g_hotSceneLines;
bool HotDrawReadsScene(ID3D12GraphicsCommandList* cl)
{
    if (g_hotSceneLines > 80 || !g_dInc || !g_rtW) return false;
    bool hit = false;
    AcquireSRWLockExclusive(&g_dLock);
    auto ib = g_dCbv.find(cl);
    if (ib != g_dCbv.end() && !g_hotScenePso.count(ib->second.pso)) {
        for (int p = 0; p < 12 && !hit; p++) {
            UINT64 tb = ib->second.gt[p];
            if (!tb) continue;
            for (auto& hp : g_dHeaps) {
                if (tb < hp.gpu || tb >= hp.gpu + UINT64(hp.n) * g_dInc) continue;
                UINT64 at = (tb - hp.gpu) / g_dInc;
                for (UINT64 k = at; k < at + 16 && k < hp.n && !hit; k++) {
                    auto d = g_dMap.find(hp.cpu + SIZE_T(k) * g_dInc);
                    if (d == g_dMap.end() || d->second.uav) continue;
                    const D3D12_RESOURCE_DESC& rd = d->second.rd;
                    hit = rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && rd.Width == g_rtW;
                }
            }
        }
        if (hit) g_hotScenePso.insert(ib->second.pso);
    }
    ReleaseSRWLockExclusive(&g_dLock);
    if (hit) InterlockedIncrement(&g_hotSceneLines);
    return hit;
}
// texture copies inside the shot: which image is copied where, and in which section
void DescLogCopy(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src, const char* how)
{
    LONG64 f;
    if (!g_dArmed || !dst || !src || !DescWindow2(&f)) return;
    D3D12_RESOURCE_DESC a = src->GetDesc(), b = dst->GetDesc();
    if (a.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || a.Width < 600) return;
    char evc[64] = "";
    AcquireSRWLockShared(&g_dLock);
    auto ic = g_dConsts.find(cl);
    if (ic != g_dConsts.end()) strcpy_s(evc, ic->second.ev);
    ReleaseSRWLockShared(&g_dLock);
    Log("copy F%lld list %p [%s] %s: %p:%llux%u:f%d:m%u -> %p:%llux%u:f%d", f, (void*)cl, evc, how, (void*)src, a.Width, a.Height, int(a.Format), a.MipLevels,
        (void*)dst, b.Width, b.Height, int(b.Format));
}
using CopyTexFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*,
                                           const D3D12_BOX*);
using CopyResFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*);
CopyTexFn o_DescCopyTex;
CopyResFn o_DescCopyRes;
constexpr int SLOT_COPYTEX = 16, SLOT_COPYRES = 17;
void STDMETHODCALLTYPE Hook_DescCopyTex(ID3D12GraphicsCommandList* cl, const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z,
                                        const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* b)
{
    o_DescCopyTex(cl, d, x, y, z, s, b);
    if ((g_histSwap == 8 || g_histSwap == 12 || g_histSwap == 13) && d && s) S8OnCopy(cl, d->pResource, s->pResource);
    if (g_dArmed && d && s) DescLogCopy(cl, d->pResource, s->pResource, "region");
}
void STDMETHODCALLTYPE Hook_DescCopyRes(ID3D12GraphicsCommandList* cl, ID3D12Resource* d, ID3D12Resource* s)
{
    o_DescCopyRes(cl, d, s);
    if (g_dArmed) DescLogCopy(cl, d, s, "whole");
}
using HotDrawFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, UINT);
// hist_swap=11: calibration of the re-pointing itself. hist_swap=10 fed the SSGI section a black pyramid and nothing in the
// picture changed (2026-11-11) - does a descriptor rewritten at draw time reach the shader at all? The final combine's
// full-size scene-colour inputs become a never-written texture: the picture must change visibly, or the tables we decode
// are not what the shaders read.
ID3D12Resource* g_s11Blank;
volatile LONG g_s11Redir;
void S11Redirect(ID3D12GraphicsCommandList* cl)
{
    if (!g_dInc || !g_rtW) return;
    SIZE_T at[8];
    int n = 0;
    D3D12_RESOURCE_DESC like{};
    AcquireSRWLockShared(&g_dLock);
    auto ic = g_dConsts.find(cl);
    auto ib = g_dCbv.find(cl);
    if (ic != g_dConsts.end() && ib != g_dCbv.end() && strstr(ic->second.ev, "FinalCombine")) {
        const UINT64* tb = ib->second.gt;
        for (int p = 0; p < 12; p++) {
            if (!tb[p]) continue;
            for (auto& hp : g_dHeaps) {
                if (tb[p] < hp.gpu || tb[p] >= hp.gpu + UINT64(hp.n) * g_dInc) continue;
                UINT64 a0 = (tb[p] - hp.gpu) / g_dInc, stop = a0 + 16;
                for (int q = 0; q < 12; q++) {
                    if (q == p || !tb[q] || tb[q] < hp.gpu) continue;
                    UINT64 o = (tb[q] - hp.gpu) / g_dInc;
                    if (o > a0 && o < stop) stop = o;
                }
                for (UINT64 k = a0; k < stop && k < hp.n && n < 8; k++) {
                    SIZE_T cpu = hp.cpu + SIZE_T(k) * g_dInc;
                    auto d = g_dMap.find(cpu);
                    if (d == g_dMap.end() || d->second.uav || d->second.res == g_s11Blank) continue;
                    const D3D12_RESOURCE_DESC& rd = d->second.rd;
                    if (rd.Format == DXGI_FORMAT_R11G11B10_FLOAT && rd.Width == g_rtW && rd.MipLevels == 1) {
                        at[n++] = cpu;
                        like = rd;
                    }
                }
            }
        }
    }
    ReleaseSRWLockShared(&g_dLock);
    if (!n) return;
    ID3D12Device* dv = nullptr;
    if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dv)))) return;
    if (!g_s11Blank) {
        like.Flags = D3D12_RESOURCE_FLAG_NONE;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(dv->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &like, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&g_s11Blank)))) g_s11Blank = nullptr;
        Log("hist11: blank scene image %s", g_s11Blank ? "ready" : "FAILED");
    }
    for (int i = 0; i < n && g_s11Blank; i++) {
        D3D12_CPU_DESCRIPTOR_HANDLE h{at[i]};
        dv->CreateShaderResourceView(g_s11Blank, nullptr, h);
        if (InterlockedIncrement(&g_s11Redir) % 2000 == 0) Log("hist11: 2000 final-combine inputs re-pointed at the blank image");
    }
    dv->Release();
}
void STDMETHODCALLTYPE Hot_Draw(ID3D12GraphicsCommandList* cl, UINT a, UINT b, UINT c, UINT d)
{
    if (g_histSwap == 11 && a == 3) S11Redirect(cl);
    if (g_histSwap == 14) S14Redirect(cl);
    if (g_histSwap == 8 || g_histSwap == 12) S8OnDispatch(cl);
    if ((g_histSwap == 9 || g_histSwap == 10) && a == 3) S9Redirect(cl);   // (the section's full-screen triangle)
    reinterpret_cast<HotDrawFn>(g_hot[12])(cl, a, b, c, d);
    InterlockedIncrement(&g_hotCalls[12]);
    LONG64 f;
    if (g_dArmed && DescWindow2(&f) && (HotDrawWanted(cl) || HotDrawReadsScene(cl))) {
        InterlockedIncrement(&g_hotDrawLines);
        DescLogHot(cl, "draw", false, a, b, 0);
    }
}
using HotDrawIdxFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, UINT, UINT, INT, UINT);
void STDMETHODCALLTYPE Hot_DrawIdx(ID3D12GraphicsCommandList* cl, UINT a, UINT b, UINT c, INT d, UINT e)
{
    reinterpret_cast<HotDrawIdxFn>(g_hot[13])(cl, a, b, c, d, e);
    InterlockedIncrement(&g_hotCalls[13]);
    LONG64 f;
    if (g_dArmed && DescWindow2(&f) && (HotDrawWanted(cl) || HotDrawReadsScene(cl))) {
        InterlockedIncrement(&g_hotDrawLines);
        DescLogHot(cl, "drawi", false, a, b, 0);
    }
}
struct HotSlot { int slot; void* hook; };
const HotSlot kHot[] = {{12, (void*)&Hot_Draw},   {13, (void*)&Hot_DrawIdx}, {14, (void*)&Hot_Dispatch}, {25, (void*)&Hot_SetPso},  {31, (void*)&Hot_CTable},
                        {32, (void*)&Hot_GTable}, {33, (void*)&Hot_CConst},  {34, (void*)&Hot_GConst},   {35, (void*)&Hot_CConsts}, {36, (void*)&Hot_GConsts},
                        {37, (void*)&Hot_CCbv},   {38, (void*)&Hot_GCbv},    {39, (void*)&Hot_CSrv},     {40, (void*)&Hot_GSrv},    {41, (void*)&Hot_CUav},
                        {42, (void*)&Hot_GUav}};
bool HotWrite(void** at, void* v)
{
    __try {
        *at = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
void HotPatchList(ID3D12GraphicsCommandList* cl)
{
    void** vt = *reinterpret_cast<void***>(cl);
    // only a table that sits inside the object itself (the probe: object + 0x5C8); never a DLL's shared one
    uintptr_t d = reinterpret_cast<uintptr_t>(vt) - reinterpret_cast<uintptr_t>(cl);
    if (d == 0 || d > 0x4000) return;
    for (const HotSlot& h : kHot) {
        void* cur = vt[h.slot];
        if (cur == h.hook) continue;
        HMODULE m = nullptr;
        static HMODULE core = GetModuleHandleW(L"D3D12Core.dll"), self = nullptr;
        if (!self) GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&HotWrite), &self);
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(cur), &m);
        if (!m || m == core || m == self) continue;   // not the driver's direct entry (or already ours through the shared table)
        void* first = InterlockedCompareExchangePointer(&g_hot[h.slot], cur, nullptr);
        if (first && first != cur) {   // another driver function for this slot (another list type): left alone
            InterlockedIncrement(&g_hotOther);
            continue;
        }
        if (HotWrite(&vt[h.slot], h.hook)) InterlockedIncrement(&g_hotPatched);
    }
}
void HotOnReset(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso, HRESULT hr)   // from the list Reset hook
{
    if (SUCCEEDED(hr) && g_histMode == 3 && g_descOn) {
        HotPatchList(cl);
        if (g_dArmed) {
            AcquireSRWLockExclusive(&g_dLock);
            g_dCbv[cl] = ListCbv{};
            g_dCbv[cl].pso = pso;
            g_hotCC.erase(cl);
            g_hotGC.erase(cl);
            ReleaseSRWLockExclusive(&g_dLock);
        }
    }
}
void HotReport()
{
    char s[600];
    int len = 0;
    for (const HotSlot& h : kHot) len += sprintf_s(s + len, sizeof(s) - len, " %d:%ld", h.slot, InterlockedExchange(&g_hotCalls[h.slot], 0));
    Log("desc: %ld constant-buffer views created (5s), %zu known", InterlockedExchange(&g_cCreateCbv, 0), g_dCbvDesc.size());
    Log("desc: hot calls per 5s by slot -%s; private tables patched %ld slots (5s), %ld left alone (another driver function)", s,
        InterlockedExchange(&g_hotPatched, 0), InterlockedExchange(&g_hotOther, 0));
}
void DescLogHot(ID3D12GraphicsCommandList* cl, const char* kind, bool comp, UINT x, UINT y, UINT z)
{
    LONG64 f;
    if (!DescWindow2(&f)) return;
    char s[1800] = "", path[400] = "", evc[64] = "";
    int len = 0;
    ListCbv cb{};
    HotConsts hc{};
    AcquireSRWLockShared(&g_dLock);
    auto ic = g_dConsts.find(cl);
    if (ic != g_dConsts.end()) {
        strcpy_s(evc, ic->second.ev);
        ScopeOfInterest(ic->second, path, sizeof(path));
    }
    auto ib = g_dCbv.find(cl);
    if (ib != g_dCbv.end()) cb = ib->second;
    auto& cm = comp ? g_hotCC : g_hotGC;
    auto ih = cm.find(cl);
    if (ih != cm.end()) hc = ih->second;
    for (int p = 0; p < 8 && len < 1400; p++) {
        if (!hc.n[p]) continue;
        len += sprintf_s(s + len, sizeof(s) - len, " const p%d:", p);
        for (UINT k = 0; k < hc.n[p]; k++) len += sprintf_s(s + len, sizeof(s) - len, " %x", hc.v[p][k]);
        len = DescScanWords(hc.v[p], int(hc.n[p]), s, len, 1400, sizeof(s));
    }
    const UINT64* tb = comp ? cb.ct : cb.gt;
    struct TabCb { int p, k; UINT64 va; };
    TabCb tcb[10];
    int tcbN = 0;
    char t[1800] = "";
    int tl = 0;
    for (int p = 0; p < 12 && tl < 1500; p++) {
        if (!tb[p]) continue;
        for (auto& hp : g_dHeaps) {
            if (!g_dInc || tb[p] < hp.gpu || tb[p] >= hp.gpu + UINT64(hp.n) * g_dInc) continue;
            UINT64 at = (tb[p] - hp.gpu) / g_dInc;
            tl += sprintf_s(t + tl, sizeof(t) - tl, " | p%d +%llu:", p, (unsigned long long)at);
            // a table's length is not known here: up to the next table of this launch, 16 at most
            UINT64 stop = at + 16;
            for (int q = 0; q < 12; q++) {
                if (q == p || !tb[q] || tb[q] < hp.gpu) continue;
                UINT64 o = (tb[q] - hp.gpu) / g_dInc;
                if (o > at && o < stop) stop = o;
            }
            for (UINT64 k = at; k < stop && k < hp.n && tl < 1500; k++) {
                SIZE_T cpu = hp.cpu + SIZE_T(k) * g_dInc;
                auto d = g_dMap.find(cpu);
                if (d != g_dMap.end()) {
                    const D3D12_RESOURCE_DESC& rd = d->second.rd;
                    tl += sprintf_s(t + tl, sizeof(t) - tl, " %d=%c%p:%llux%u:f%d:m%u", int(k - at), d->second.uav ? 'U' : 'S', (void*)d->second.res, rd.Width,
                                    rd.Height, int(rd.Format), rd.MipLevels);
                }
                auto c = g_dCbvDesc.find(cpu);
                if (c != g_dCbvDesc.end()) {
                    tl += sprintf_s(t + tl, sizeof(t) - tl, " %d=CB(%u)", int(k - at), c->second.size);
                    if (tcbN < 10) tcb[tcbN++] = {p, int(k - at), c->second.va};
                }
            }
        }
    }
    ReleaseSRWLockShared(&g_dLock);
    InterlockedIncrement(&g_dLines);
    char rt[80] = "";
    if (!comp) sprintf_s(rt, " rt %p:%ux%u:f%u", cb.rt, cb.rtW, cb.rtH, cb.rtFmt);
    Log("%s F%lld list %p pso %p [%s] {%s} (%u,%u,%u):%s%s%s", kind, f, (void*)cl, cb.pso, evc, path, x, y, z, rt, s, t);
    for (int i = 0; i < tcbN; i++) {
        char tag[16];
        sprintf_s(tag, "t%d_", tcb[i].p);
        DescDumpCb(f, cl, tag, tcb[i].k, tcb[i].va);
    }
    for (int i = 0; i < 12; i++) {
        if (comp) {
            if (cb.c[i]) DescDumpCb(f, cl, "c", i, cb.c[i]);
            if (cb.cs[i]) DescDumpCb(f, cl, "cs", i, cb.cs[i]);
            if (cb.cu[i]) DescDumpCb(f, cl, "cu", i, cb.cu[i]);
        } else {
            if (cb.g[i]) DescDumpCb(f, cl, "g", i, cb.g[i]);
            if (cb.gs[i]) DescDumpCb(f, cl, "gs", i, cb.gs[i]);
            if (cb.gu[i]) DescDumpCb(f, cl, "gu", i, cb.gu[i]);
        }
    }
}
void DescLogIndirect(LONG64 f, ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig, UINT mx, ID3D12Resource* a, UINT64 ao)
{
    char s[1800] = "", path[400] = "", evc[64] = "";
    int len = 0;
    SigInfo si{};
    ListCbv cb{};
    bool known = false;
    uint8_t* ap = nullptr;
    AcquireSRWLockShared(&g_dLock);
    auto is = g_dSigs.find(sig);
    if (is != g_dSigs.end()) si = is->second, known = true;
    auto ic = g_dConsts.find(cl);
    if (ic != g_dConsts.end()) {
        strcpy_s(evc, ic->second.ev);
        ScopeOfInterest(ic->second, path, sizeof(path));
    }
    auto ib = g_dCbv.find(cl);
    if (ib != g_dCbv.end()) cb = ib->second;
    auto ia = g_dBufPtr.find(a);
    if (ia != g_dBufPtr.end()) ap = ia->second;
    ReleaseSRWLockShared(&g_dLock);
    D3D12_HEAP_PROPERTIES hp{};
    D3D12_HEAP_FLAGS hf{};
    if (a) a->GetHeapProperties(&hp, &hf);
    uint8_t args[256] = {};
    UINT cmds = mx < 4 ? mx : 4;
    UINT argN = known ? si.stride * cmds : 64;
    if (argN > sizeof(args)) argN = sizeof(args);
    if (!ap && a) {
        UINT64 ava = a->GetGPUVirtualAddress() + ao;
        AcquireSRWLockShared(&g_dLock);
        auto sh = g_dShadow.upper_bound(ava);
        if (sh != g_dShadow.begin()) {
            --sh;
            if (ava + argN <= sh->first + sh->second.size) ap = sh->second.ptr + (ava - sh->first) - ao;
        }
        ReleaseSRWLockShared(&g_dLock);
    }
    if (!ap || !DescSafeCopy(args, ap + ao, argN)) argN = 0;
    bool comp = false, draw = false;
    UINT64 extra[4];
    int extraN = 0;
    if (known) {
        len += sprintf_s(s + len, sizeof(s) - len, "sig %p stride %u, args heap %d %s:", (void*)sig, si.stride, int(hp.Type),
                         argN ? "read" : ap ? "fault" : "not mapped");
        for (UINT c = 0; c < cmds && len < 1500; c++) {
            UINT o = c * si.stride;
            for (UINT i = 0; i < si.n && len < 1500; i++) {
                const D3D12_INDIRECT_ARGUMENT_DESC& d = si.a[i];
                const UINT* w = reinterpret_cast<const UINT*>(args + (o < sizeof(args) - 32 ? o : 0));
                bool have = argN && o + 20 <= argN;
                switch (d.Type) {
                case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW:
                    draw = true;
                    len += have ? sprintf_s(s + len, sizeof(s) - len, " draw(%u x%u)", w[0], w[1]) : sprintf_s(s + len, sizeof(s) - len, " draw");
                    o += 16;
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED:
                    draw = true;
                    len += have ? sprintf_s(s + len, sizeof(s) - len, " drawi(%u x%u)", w[0], w[1]) : sprintf_s(s + len, sizeof(s) - len, " drawi");
                    o += 20;
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH:
                    comp = true;
                    len += argN && o + 12 <= argN ? sprintf_s(s + len, sizeof(s) - len, " dispatch(%u,%u,%u)", w[0], w[1], w[2])
                                                  : sprintf_s(s + len, sizeof(s) - len, " dispatch");
                    o += 12;
                    break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW:
                case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: o += 16; break;
                case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: {
                    UINT nv = d.Constant.Num32BitValuesToSet;
                    len += sprintf_s(s + len, sizeof(s) - len, " const p%u:", d.Constant.RootParameterIndex);
                    if (argN && o + nv * 4 <= argN) {
                        for (UINT k = 0; k < nv && k < 8; k++) len += sprintf_s(s + len, sizeof(s) - len, " %x", w[k]);
                        AcquireSRWLockShared(&g_dLock);
                        len = DescScanWords(w, int(nv), s, len, 1500, sizeof(s));
                        ReleaseSRWLockShared(&g_dLock);
                    }
                    o += nv * 4;
                    break;
                }
                case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
                case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
                case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: {
                    UINT64 va = 0;
                    if (argN && o + 8 <= argN) memcpy(&va, args + o, 8);
                    len += sprintf_s(s + len, sizeof(s) - len, " %s p%u=%llx", ArgName(int(d.Type)), d.ConstantBufferView.RootParameterIndex,
                                     (unsigned long long)va);
                    if (va && extraN < 4) extra[extraN++] = va;
                    o += 8;
                    break;
                }
                default: len += sprintf_s(s + len, sizeof(s) - len, " %s", ArgName(int(d.Type))); break;
                }
            }
            if (mx > 1) len += sprintf_s(s + len, sizeof(s) - len, " |");
        }
    } else {
        len += sprintf_s(s + len, sizeof(s) - len, "sig %p UNKNOWN, args heap %d %s:", (void*)sig, int(hp.Type), argN ? "read" : ap ? "fault" : "not mapped");
        for (UINT k = 0; k < argN / 4 && k < 12; k++) len += sprintf_s(s + len, sizeof(s) - len, " %x", reinterpret_cast<const UINT*>(args)[k]);
    }
    InterlockedIncrement(&g_dLines);
    Log("indirect F%lld list %p [%s] {%s} max %u: %s", f, (void*)cl, evc, path, mx, s);
    for (int i = 0; i < 12; i++) {
        if (cb.c[i] && !draw) DescDumpCb(f, cl, "c", i, cb.c[i]);
        if (cb.g[i] && !comp) DescDumpCb(f, cl, "g", i, cb.g[i]);
        if (cb.cs[i] && !draw) DescDumpCb(f, cl, "cs", i, cb.cs[i]);
        if (cb.gs[i] && !comp) DescDumpCb(f, cl, "gs", i, cb.gs[i]);
        if (cb.cu[i] && !draw) DescDumpCb(f, cl, "cu", i, cb.cu[i]);
        if (cb.gu[i] && !comp) DescDumpCb(f, cl, "gu", i, cb.gu[i]);
    }
    for (int i = 0; i < extraN; i++) DescDumpCb(f, cl, "arg", i, extra[i]);
}
void STDMETHODCALLTYPE Hook_ExecInd(ID3D12GraphicsCommandList* cl, ID3D12CommandSignature* sig, UINT mx, ID3D12Resource* a, UINT64 ao,
                                    ID3D12Resource* c, UINT64 co)
{
    if (g_histSwap == 9 || g_histSwap == 10) S9Redirect(cl);
    if (g_histSwap == 8 || g_histSwap == 12) S8OnDispatch(cl);
    if (g_histSwap == 14) S14Redirect(cl);
    o_ExecInd(cl, sig, mx, a, ao, c, co);
    InterlockedIncrement(&g_cExecInd);
    LONG64 f;
    if (DescWindow2(&f)) {
        bool comp = false;
        AcquireSRWLockShared(&g_dLock);
        auto is = g_dSigs.find(sig);
        if (is != g_dSigs.end())
            for (UINT i = 0; i < is->second.n; i++) comp |= is->second.a[i].Type == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        ReleaseSRWLockShared(&g_dLock);
        DescLogHot(cl, comp ? "idispatch" : "idraw", comp, mx, 0, 0);
    }
}
void DescCountReport()
{
    if (!g_descOn) return;
    Log("desc: per 5s - %ld Dispatch, %ld ExecuteIndirect, %ld compute tables, %ld root constants, %ld events/markers; %zu views tracked",
        InterlockedExchange(&g_cDispatch, 0), InterlockedExchange(&g_cExecInd, 0), InterlockedExchange(&g_cTable, 0), InterlockedExchange(&g_cConst, 0),
        InterlockedExchange(&g_cEvents, 0), g_dMap.size());
    Log("desc: %zu command signatures, %zu mapped buffers (%ld Map calls / 5s); constant buffers read %ld, not readable %ld", g_dSigs.size(), g_dBufs.size(),
        InterlockedExchange(&g_cMaps, 0), g_cCbvHit, g_cCbvMiss);
    CensusReport();
    HotReport();
    Log("desc: per 5s - %ld root buffer views (SRV/UAV), %ld graphics tables, %ld buffer copies (%ld from mapped buffers while armed)",
        InterlockedExchange(&g_cRootView, 0), InterlockedExchange(&g_cGTable, 0), InterlockedExchange(&g_cCopyBuf, 0), InterlockedExchange(&g_cCopyShadow, 0));
}

void HistDiagSet(bool on)
{
    if (on != g_histDiag) Log("history diag: %s (history_diag)", on ? "on" : "off");
    g_histDiag = on;
}
bool LayoutIsRead(D3D12_BARRIER_LAYOUT l)
{
    return l == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE || l == D3D12_BARRIER_LAYOUT_GENERIC_READ || l == D3D12_BARRIER_LAYOUT_COPY_SOURCE ||
           l == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_READ || l == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_SHADER_RESOURCE ||
           l == D3D12_BARRIER_LAYOUT_DIRECT_QUEUE_GENERIC_READ || l == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_SHADER_RESOURCE ||
           l == D3D12_BARRIER_LAYOUT_COMPUTE_QUEUE_GENERIC_READ;
}
void HistDiag7(UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    if (!g_histDiag || !g) return;
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) return;
    LONG64 frame = LONG64(e.frameNo);
    AcquireSRWLockExclusive(&g_histLock);
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            auto it = g_hist.find(t.pResource);
            if (it == g_hist.end()) {
                if (g_hist.size() > 20000) continue;
                D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
                if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width < 256) continue;
                it = g_hist.emplace(t.pResource, HistInfo{d.Width, d.Height, d.MipLevels, d.DepthOrArraySize, d.Format, d.Flags, -1, 0, 0, 0, 0}).first;
            }
            HistInfo& h = it->second;
            if (h.lastFrame == frame) continue;
            h.lastFrame = frame;
            h.frames++;
            if (LayoutIsRead(t.LayoutAfter) && t.LayoutBefore != D3D12_BARRIER_LAYOUT_UNDEFINED) {
                h.firstRead++;
                h.lb = int(t.LayoutBefore), h.la = int(t.LayoutAfter);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_histLock);
}
void HistDiagReport()
{
    static int reports;
    if (!g_histDiag || reports >= 3) return;
    std::vector<std::pair<ID3D12Resource*, HistInfo>> v;
    AcquireSRWLockExclusive(&g_histLock);
    for (auto& kv : g_hist)
        if (kv.second.frames >= 20 && kv.second.firstRead * 2 >= kv.second.frames) v.push_back(kv);
    for (auto& kv : g_hist) kv.second.frames = kv.second.firstRead = 0;
    ReleaseSRWLockExclusive(&g_histLock);
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.w * a.second.h > b.second.w * b.second.h; });
    Log("history diag: %zu textures read before written in most frames (5s, render %ux%u):", v.size(), g_rtW, g_rtH);
    int rows = 0;
    for (auto& kv : v) {
        const HistInfo& h = kv.second;
        if (rows++ >= 40) break;
        Log("history diag: %p %llux%u fmt %d mips %u arr %u flags 0x%x: first access a read in %ld of %ld frames (layout %d -> %d)",
            (void*)kv.first, h.w, h.h, int(h.fmt), h.mips, h.depth, unsigned(h.flags), h.firstRead, h.frames, h.lb, h.la);
    }
    reports++;
}

__declspec(noinline) void STDMETHODCALLTYPE HookPost_Barrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    CeBarrier7(cl, n, g);   // (car exposure: the exposure pass's texture moved on - FH6 uses these)
    S9OnBarrier(cl, n, g);
    TaaOnBarrier7(cl, n, g);
    BbOnBarrier7(cl, n, g);
    HistDiag7(n, g);
    Seq7(cl, n, g);
    ScopeBarrier7(cl, n, g);
    if (g_dArmed) DescLogBarriers(cl, n, g);
    HistSwap7(cl, n, g);
    if (!g_capOn || !g) return;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
            if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Width != g_rtW || d.Height != g_rtH) continue;
            CapEv* e = CapNew(CAP_EBARRIER, cl);
            if (!e) return;
            e->a = t.pResource;
            e->w = UINT(t.LayoutBefore);
            e->h = UINT(t.LayoutAfter);
            e->dw = UINT(t.AccessBefore);
            e->dh = UINT(t.AccessAfter);
            e->dfmt = UINT(t.SyncBefore);
            e->dsamples = UINT(t.SyncAfter);
            e->fmt = UINT(t.Flags);
            e->n = t.Subresources.IndexOrFirstMipLevel;
            e->samples = UINT(d.Format);
        }
    }
}

void STDMETHODCALLTYPE Hook_Barrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    o_Barrier7(cl, n, g);   // the driver with only this small frame under it
    static GhStackSlot slot = {"Barrier (enhanced)", kGhStackNeed};
    if (!GhStackLow(slot)) HookPost_Barrier7(cl, n, g);
}

void WriteCapture()
{
    wchar_t path[MAX_PATH];
    XrSettingsPath(path);
    wcscpy_s(wcsrchr(path, L'\\') + 1, 32, L"gh6vr_frames.log");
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
            if (e.n > 1) {
                fprintf(f, "                 more targets:");
                for (UINT j = 1; j < e.n && j < 8; j++) fprintf(f, " rt%u %p f%u", j, e.more[j - 1], e.moreFmt[j - 1]);
                fprintf(f, "\n");
            }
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
        case CAP_EBARRIER:
            fprintf(f, "%5ld t%-5lu L%p EBAR  %p f%u layout %u -> %u  access 0x%x -> 0x%x  sync 0x%x -> 0x%x  flags %u sub %d\n",
                    i, e.tid, e.list, e.a, e.samples, e.w, e.h, e.dw, e.dh, e.dfmt, e.dsamples, e.fmt,
                    e.n == 0xffffffffu ? -1 : int(e.n));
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
    Log("frame capture %d written to gh6vr_frames.log (%ld events)", g_capDone, n);
}

// Present hook, before XrOnPresent: arm, count and finish captures.
volatile bool g_capRequest;

void CapOnPresent()
{
    {   // menu detector, per frame
        LONG c = InterlockedExchange(&g_blur8Binds, 0);
        g_blurLast = c;
        if (c > g_blurMax) g_blurMax = c;
        if (c >= 6) g_menuBlurMs = GetTickCount64();
    }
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
    if (g_capRequest && o_ClearDSV) {   // capture hotkey: the next two frames, 3D or flat
        g_capRequest = false;
        if (!g_cap) g_cap = static_cast<CapEv*>(VirtualAlloc(nullptr, sizeof(CapEv) * kCapMax, MEM_COMMIT | MEM_RESERVE,
                                                             PAGE_READWRITE));
        if (!g_cap) return;
        g_capN = 0;
        g_capFramesLeft = 2;
        g_capOn = true;
        Log("frame capture requested (hotkey)");
        return;
    }
    if (!stereo) return;
    g_stereoPresents++;
    if (g_capDone < 3 && g_stereoPresents == kCapAt[g_capDone] && o_ClearDSV) {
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
// depth both NON_PIXEL|PIXEL_SHADER_RESOURCE. gh6vr.ini anti_aliasing, hotkey.
volatile bool g_taaOn;
volatile bool g_taaFh6 = true;   // FH6 pipeline: run right after the scene batch (see Hook_Exec)
volatile bool g_dlssOn;          // upscale=dlss (set at launch)
// afr_warp without an upscaler (2026-11-13): the warp needs the scene depth, which only TAA and the upscalers snapshot.
// With neither on, the depth is snapshotted on its own (as with the upscaler: the same capture, jobs dropped after the
// snapshot), no TAA runs and nothing is jittered (jitter follows anti_aliasing / the upscaler in camhook). Set by xrhook.
volatile bool g_warpDepth;
volatile LONG g_depthSeq;        // scene depth snapshots taken (xrhook: is g_taa.depth this frame's?)
inline bool DepthOnly() { return g_warpDepth && !g_taaOn && !g_dlssOn; }
inline bool TaaCapture() { return g_taaOn || g_dlssOn || g_warpDepth; }
volatile LONG g_taaRuns, g_taaResets, g_taaSkips, g_taaRelabel;
volatile LONG g_taaOcPasses;   // TAA other-car passes (5 s)
volatile LONG g_tcResolve, g_tcNoEye, g_tcReg, g_tcHere, g_tcTake, g_tcPeek, g_tcDst, g_tcNoDepth;   // FH6 TAA step counters
char g_taaStatus[80] = "off";
float g_taaFeedback = 0.9f;
volatile float g_taaSharp = 0.8f;   // gh6vr.ini taa_sharpness, 0 = off

struct TaaJob {
    ID3D12GraphicsCommandList* list;
    ID3D12Resource* scene;     // resolved HDR, UAV-capable
    ID3D12Resource* depth;     // MSAA depth of the scene pass
    EyeRender e;
    ULONGLONG ms;
    bool armed;                // its resolve list has been executed
    bool msaa;                 // depth is multisampled (else: MSAA off in FH4's menu)
    bool backup;               // registered by the scene's UAV barrier (no resolve this frame)
    bool raw;                  // depth copied inside the game's list into g_taaRawDepth (FH6)
    D3D12_RESOURCE_STATES depthState;   // MSAA depth state after the job's batch
    bool enhanced;             // FH6: the game tracks the scene with Enhanced Barriers (TaaRun follows suit)
};
// FH6 anchor (frame captures 2026-10-01): the full-res ResolveSubresource of the MSAA scene
// is a MID-scene copy (the game keeps drawing into the MSAA target afterwards) and only
// happens in some frames, so TAA hooked there dropped out for minutes. Every frame ends the
// MSAA scene the same way: the MSAA target goes RENDER_TARGET -> shader resource and, in the
// same command list, a shader pass draws the final single-sample R11G11B10 scene image
// (RT|UAV, with its own single-sample depth). That image is what TAA must write; the job is
// registered at its RENDER_TARGET barrier and runs after the batch, where the MSAA depth
// and the image are both shader resources.
ID3D12GraphicsCommandList* volatile g_taaSceneDoneList;   // list in which the MSAA scene just ended
// The MSAA depth is NOT valid by the end of that batch (depth probe 2026-10-01: values up to
// 1e10, NaNs - its memory is reused), so like FH4 with MSAA off the depth is copied inside the
// game's list: the scene-image pass writes its own single-sample depth (R32), which goes
// DEPTH_WRITE -> shader resource right after it; CopyResource there into g_taaRawDepth (kept
// in COPY_DEST between uses). Jobs whose copy didn't happen are skipped (no TAA, not garbage).
ID3D12GraphicsCommandList* volatile g_taaImgList;         // list holding this frame's job, until its depth copy
// Reflections Extreme adds a second candidate each frame: a reflections buffer drawn together
// with a second target (2 RTs) - whichever list recorded first got TAA, flicker (2026-10-02).
// The real scene image is drawn ALONE with its own depth: the depth copy only counts when the
// list's last bind was exactly (1 target = the candidate image, that depth); a candidate without
// a valid copy doesn't block the frame, so the real one registered later still gets the job.
ID3D12Resource* volatile g_taaImgDst;                     // the candidate g_taaImgList belongs to
volatile LONG64 g_taaRawFrame = -1;                       // frame whose job got its depth copy
struct ListBind { ID3D12GraphicsCommandList* list; UINT n; ID3D12Resource* rt; ID3D12Resource* ds; };
ListBind g_listBind[256];                                 // last bind per command list (hashed)
volatile LONG g_taaBindReject;
inline ListBind& ListBindSlot(ID3D12GraphicsCommandList* cl)
{
    return g_listBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 255];
}
ID3D12Resource* g_taaRawDepth;
volatile LONG g_taaNoCopy;
ID3D12Resource* volatile g_taaSceneDst;
ID3D12Resource* volatile g_taaSceneDepth;
volatile LONG g_taaSceneDepthState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                     D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
volatile LONG64 g_taaRegFrame = -1;     // frame number of the last registered job
volatile LONG g_taaBackupRuns;
SRWLOCK g_taaLock = SRWLOCK_INIT;
TaaJob g_taaJobs[4];
// Each queued job holds a reference on the game's scene image (j.scene) until it has run or
// been dropped: a settings change frees and recreates the game's targets, and a job left for a
// command list that never ran matched the reused list object later and ran TAA on the freed
// image -> driver crash, bugcheck 0x139 (2026-10-02 20:26, Extreme preset).
void TaaJobRelease(TaaJob& j)
{
    if (j.scene) {
        j.scene->Release();
        j.scene = nullptr;
    }
}
// TaaHold (2026-10-28, found in the FH3 port): the game's scene / depth targets the temporal AA / DLSS code caches
// were bare pointers. When the game rebuilds its targets mid-session (FH3: switching to canted per-eye) it frees the
// old ones, and a cached one was then used anyway - AddRef'd in TaaRegister (an access violation in our DLL) or
// recorded into a command list (the device removed for an invalid call, the game's own stop). Each cached one is now
// HELD (a reference of ours) until the next one replaces it, swapped under g_taaLock, the lock TaaRegister takes its
// job references under. (Never a back buffer: holding one would block the game's ResizeBuffers.)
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
// FH6: several full-resolution MSAA targets exist; only R11G11B10 ones drawn with a depth
// buffer count, each with its own depth (a stray pass used to steal the single slot above
// and TAA stopped, 2026-09-30).
constexpr int kMsaaPairs = 4;
ID3D12Resource* volatile g_taaPairRt[kMsaaPairs];
ID3D12Resource* volatile g_taaPairDepth[kMsaaPairs];
volatile LONG g_taaPairNext;

void TaaNotePair(ID3D12Resource* rt, ID3D12Resource* depth)
{
    for (int i = 0; i < kMsaaPairs; i++)
        if (g_taaPairRt[i] == rt) {
            g_taaPairDepth[i] = depth;
            return;
        }
    int i = int(InterlockedIncrement(&g_taaPairNext) - 1) % kMsaaPairs;
    g_taaPairDepth[i] = depth;
    g_taaPairRt[i] = rt;
    Log("taa: MSAA scene target %p with depth %p (slot %d)", (void*)rt, (void*)depth, i);
}

// FH6: when the scene's RTV/DSV were created before our device hooks went in (a race at
// launch), the bind hook can't name them. The resolve names the MSAA scene directly; the MSAA
// depth is then taken from the game's own barriers, which also carry the resource.
volatile bool g_taaWantDepth;
ID3D12Resource* volatile g_taaBarrierDepth;

bool IsMsaaSceneDepth(ID3D12Resource* r)
{
    D3D12_RESOURCE_DESC d = r->GetDesc();
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == g_rtW && d.Height == g_rtH &&
           d.SampleDesc.Count > 1 && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
           (d.Format == DXGI_FORMAT_R32G8X24_TYPELESS || d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
            d.Format == DXGI_FORMAT_R32_TYPELESS || d.Format == DXGI_FORMAT_D32_FLOAT);
}

ID3D12Resource* TaaPairDepth(ID3D12Resource* rt)
{
    for (int i = 0; i < kMsaaPairs; i++)
        if (g_taaPairRt[i] == rt) return g_taaPairDepth[i];
    return nullptr;
}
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
ID3D12Resource* volatile g_taaBBRes[kBB];            // the back buffer it draws into
volatile LONG g_taaBBLayout[kBB];                    // FH6: its Enhanced Barrier layout after this list's last barrier (-1 unknown)
struct BbSeen { ID3D12GraphicsCommandList* list; ID3D12Resource* res; LONG layout; };
thread_local BbSeen t_bbSeen;                        // the back-buffer barrier this thread recorded last (before the bind)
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
    ID3D12PipelineState* psoDepthSSRev;   // single-sample depth that is already reverse Z (FH6)
    ID3D12PipelineState* psoSharp;        // RCAS sharpening of the AA output
    ID3D12Resource* depth;                // snapshot of the scene depth (R32F), taken at the resolve
    D3D12_RESOURCE_STATES depthState;
    ID3D12DescriptorHeap* heap;
    UINT inc, ring;
    ID3D12Resource* cur;                  // copy of this frame's scene (input)
    ID3D12Resource* hist[3];              // pool: each eye's latest + one to write
    D3D12_RESOURCE_STATES histState[3];
    int latest[2] = {-1, -1};
    EyeRender prev[2];
    ID3D12CommandAllocator* alloc[4];
    ID3D12GraphicsCommandList* list;
    ID3D12Fence* fence;
    UINT64 fenceVal, allocFence[4];
    UINT allocIdx;
    HANDLE ev;
} g_taa;
volatile LONG g_taaRing;
// Descriptor blocks (5 each) for our passes. Each eye frame takes about six (pre-HUD copy, depth copy, motion vectors,
// upscale, HUD). With 32 the ring came round in ~5 eye frames, close to how far the CPU can run ahead of a busy GPU,
// and the Present thread and the render thread both took blocks with a plain ++ (found in FH3 2026-11-06).
constexpr UINT kTaaBlocks = 512;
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
    float carHit = 0;   // this pixel moves with the car (stored in the history's alpha; 2 = another car)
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
                // never inside the player's own car (A carries its eye -> car-local matrix in this pass; 2026-11-23)
                float3 own = pe.x * A0.xyz + pe.y * A1.xyz + pe.z * A2.xyz + float3(A0.w, A1.w, A2.w);
                float oz = abs(A2.w) < 2.5 && abs(A0.w) < 1.5 ? A2.w : 0;   // eye outside the car (chase view): the box on the car origin
                if (abs(own.x) < 1.25 && own.y > -0.15 && own.y < 1.9 && own.z > oz - 3.0 && own.z < oz + 3.2) return;
                pp = loc.x * E0.xyz + loc.y * E1.xyz + loc.z * E2.xyz + float3(E0.w, E1.w, E2.w);
                carHit = 2;
            } else if (misc.z > 1.5) {
                // inside the player car (cabin, wheel, bonnet): it moves with the car. Front to
                // back the box is centred on the eye (B2.w = eye z in the car), not the car
                // origin: FH6's origin is 1.3 m ahead of the driver in an open-wheeler, which
                // left its sidepods / rear outside and ghosting in turns (2026-10-02). With the eye outside the car
                // (chase_view=3d: 5 m+ behind it) the box goes on the car origin instead - centred on the eye it sat
                // behind the car and the body ghosted (2026-11-24)
                float3 loc = pe.x * B0.xyz + pe.y * B1.xyz + pe.z * B2.xyz + float3(B0.w, B1.w, B2.w);
                float bz = abs(B2.w) < 2.5 && abs(B0.w) < 1.5 ? B2.w : 0;   // (and not beside it: the mouse orbit)
                if (abs(loc.x) < 1.25 && loc.y > -0.15 && loc.y < 1.9 && loc.z > bz - 3.0 && loc.z < bz + 3.2 &&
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
            // car/world must match: in a turn the world slides out from behind the body, and
            // there the history still holds body colour that the colour clamp lets through at
            // the edge (ghosting with TAA on, 2026-10-02)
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
                float3 mu = m1 / 9, sig = sqrt(max(0, m2 / 9 - mu * mu));
                float3 lo = max(cmin, mu - 1.25 * sig), hi = min(cmax, mu + 1.25 * sig);
                hy = clamp(hy, lo, hi);                           // no ghosting from stale history
                float3 r = lerp(cy, hy, abs(misc.w));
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
#ifdef REVZ
    // FH6 main scene depth (D32S8, cleared to 0 - capture 2026-10-03) is already reverse Z.
    // Inverting it like FH5's put the sky 10 cm from the eye: trails on head movement.
    OutDepth[id.xy] = DepthSS.Load(int3(id.xy, 0));
#else
    // FH5: the scene-image pass's single-sample depth is standard Z (1 = far; probe
    // 2026-10-01: 0.95..1.0, sky 1.0), the MSAA scene depth reverse Z; TAA wants reverse Z.
    OutDepth[id.xy] = 1.0 - DepthSS.Load(int3(id.xy, 0));
#endif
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
        if (FAILED(D3DCompile(kTaaHlsl, sizeof(kTaaHlsl) - 1, nullptr, nullptr, nullptr, "CS", "cs_5_0",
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
            dcs = nullptr;
            D3D_SHADER_MACRO singleRev[] = {{"SINGLE", "1"}, {"REVZ", "1"}, {nullptr, nullptr}};
            ok = ok && SUCCEEDED(D3DCompile(kDepthHlsl, sizeof(kDepthHlsl) - 1, nullptr, singleRev, nullptr, "CS",
                                            "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &dcs, nullptr));
            if (ok) pdd.CS = {dcs->GetBufferPointer(), dcs->GetBufferSize()};
            ok = ok && SUCCEEDED(dev->CreateComputePipelineState(&pdd, IID_PPV_ARGS(&t.psoDepthSSRev)));
            if (dcs) dcs->Release();
            ID3DBlob* scs = nullptr;
            ok = ok && SUCCEEDED(D3DCompile(kTaaHlsl, sizeof(kTaaHlsl) - 1, nullptr, nullptr, nullptr, "SH", "cs_5_0",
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
        for (int i = 0; ok && i < 4; i++)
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
volatile int g_outsideCam;   // camhook (DxSetOutsideCam): 1 hood, 2 bumper, 3 forzavista - the exposure as in the chase view (FH4 2026-12-09)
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
volatile LONG g_ocOn = 1;          // gh6vr.ini other_cars (re-read every 5 s)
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
    *ai = t.allocIdx++ % 4;
    if (t.fence->GetCompletedValue() < t.allocFence[*ai]) {
        t.fence->SetEventOnCompletion(t.allocFence[*ai], t.ev);
        // (was 100 ms, then the allocator was reset anyway - undefined while the GPU still runs its commands: under a
        // maxed GPU a hitch could make our TAA / upscaler / depth jobs run half-overwritten commands. 2 s, then say so.)
        if (WaitForSingleObject(t.ev, 2000) != WAIT_OBJECT_0 && t.fence->GetCompletedValue() < t.allocFence[*ai]) {
            static volatile LONG late;
            if (InterlockedIncrement(&late) <= 5) Log("gpu jobs: an allocator was still in use after 2 s - reused anyway (GPU hung?)");
        }
    }
    t.alloc[*ai]->Reset();
    t.list->Reset(t.alloc[*ai], pso);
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
void TaaDepthCopy(ID3D12CommandQueue* q, const TaaJob& j,
                  D3D12_RESOURCE_STATES depthState = D3D12_RESOURCE_STATE_DEPTH_WRITE)
{
    Taa& t = g_taa;
    ID3D12Device* dev = nullptr;
    if (!j.depth || !j.scene) return;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC sd = j.scene->GetDesc();
    if (!TaaInit(dev, UINT(sd.Width), sd.Height, sd.Format)) {
        dev->Release();
        return;
    }
    UINT ai;
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    ID3D12GraphicsCommandList* l = TaaBegin(&ai, &h, &g, j.msaa ? t.psoDepth : j.enhanced ? t.psoDepthSSRev : t.psoDepthSS);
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
    D3D12_RESOURCE_DESC dd = j.depth->GetDesc();
    dv.Format = dd.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS
              : dd.Format == DXGI_FORMAT_R32_TYPELESS     ? DXGI_FORMAT_R32_FLOAT
                                                          : DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    dev->CreateShaderResourceView(j.depth, &dv, h);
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
    const bool readable = (depthState & kSrv) != 0;   // FH6: already a shader resource after its scene batch
    if (!readable) TaaBarrier(l, j.depth, depthState, kSrv);
    TaaBarrier(l, t.depth, t.depthState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {t.heap};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(t.rs);
    l->SetComputeRootDescriptorTable(1, g);
    l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    if (!readable) TaaBarrier(l, j.depth, kSrv, depthState);
    TaaBarrier(l, t.depth, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kSrv);
    t.depthState = kSrv;
    int csSlot = CarSizeRecord(l, dev, j.e);   // other cars' size from this depth (2026-11-23)
    TaaSubmit(q, ai, "the mod's list from TaaDepthCopy");
    CarSizeSubmitted(csSlot);
    InterlockedIncrement(&g_depthSeq);
    dev->Release();
}

// Right before tone mapping: blend with this eye's history, write back into the scene image.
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
    dev->CreateUnorderedAccessView(j.scene, nullptr, &uv, h);
    h.ptr += t.inc;
    uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    dev->CreateUnorderedAccessView(t.hist[out], nullptr, &uv, h);

    const D3D12_RESOURCE_STATES kScene = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    // FH6 drives its scene image with Enhanced Barriers (layout SHADER_RESOURCE after its scene
    // batch); the game's image follows that model here, our own images keep legacy states.
    ID3D12GraphicsCommandList7* l7 = nullptr;
    if (j.enhanced && (!o_Barrier7 || FAILED(l->QueryInterface(IID_PPV_ARGS(&l7))))) l7 = nullptr;
    if (j.enhanced && !l7) {   // can't follow the game's model: leave the frame alone
        g_tmTaa.End(l, tmSlot);
        TaaSubmit(q, ai, "the mod's list from TaaRun");
        dev->Release();
        return;
    }
    auto sceneTo = [&](D3D12_BARRIER_LAYOUT lb, D3D12_BARRIER_LAYOUT la, D3D12_BARRIER_SYNC sb, D3D12_BARRIER_SYNC sa,
                       D3D12_BARRIER_ACCESS ab, D3D12_BARRIER_ACCESS aa) { EBarrier(l7, j.scene, lb, la, sb, sa, ab, aa); };
    if (l7)
        sceneTo(D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL,
                D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    else
        TaaBarrier(l, j.scene, kScene, D3D12_RESOURCE_STATE_COPY_SOURCE);
    TaaBarrier(l, t.hist[in], t.histState[in], kSrv);
    t.histState[in] = kSrv;
    l->CopyResource(t.cur, j.scene);
    TaaBarrier(l, t.cur, D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
    if (l7)
        sceneTo(D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_COPY,
                D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
    else
        TaaBarrier(l, j.scene, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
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
        // smear / flicker on passing cars with TAA, AMD tester). Same constants as the main pass, car matrices swapped.
        auto kc = k;
        kc.misc[2] = 3.f;
        OwnCarIntoA(car ? k.B : nullptr, kc.A);
        for (int i = 0; i < j.e.nCars && i < kOtherCars; i++) {
            if (!OtherCarMotion(j.e, i, pv, kc.B, kc.E)) continue;
            OcBoxApply(j.e.ocId[i], kc.B, kc.E);
            if (l7) {
                sceneTo(D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                        D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
            } else {
                D3D12_RESOURCE_BARRIER sb{};
                sb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                sb.UAV.pResource = j.scene;
                l->ResourceBarrier(1, &sb);
            }
            D3D12_RESOURCE_BARRIER hb{};
            hb.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            hb.UAV.pResource = t.hist[out];
            l->ResourceBarrier(1, &hb);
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
        if (l7) {
            sceneTo(D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                    D3D12_BARRIER_SYNC_COMPUTE_SHADING, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
        } else {
            D3D12_RESOURCE_BARRIER ub{};
            ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            ub.UAV.pResource = j.scene;
            l->ResourceBarrier(1, &ub);
        }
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
        dev->CreateUnorderedAccessView(j.scene, nullptr, &uv, h2);
        h2.ptr += t.inc;
        uv.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        dev->CreateUnorderedAccessView(nullptr, nullptr, &uv, h2);
        k.misc[3] = sharp;
        l->SetPipelineState(t.psoSharp);
        l->SetComputeRoot32BitConstants(0, 32, &k, 0);
        l->SetComputeRootDescriptorTable(1, g2);
        l->Dispatch((t.w + 7) / 8, (t.h + 7) / 8, 1);
    }
    if (l7) {
        sceneTo(D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COMPUTE_SHADING,
                D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_UNORDERED_ACCESS, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
        l7->Release();
    } else {
        TaaBarrier(l, j.scene, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kScene);
    }
    TaaBarrier(l, t.cur, kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    g_tmTaa.End(l, tmSlot);
    TaaSubmit(q, ai, "the mod's list from TaaRun");
    t.latest[eye] = out;
    t.prev[eye] = j.e;
    InterlockedIncrement(&g_taaRuns);
    dev->Release();
}

// Recording thread: the scene resolve of a stereo frame -> remember its list.
void TaaRegister(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth, bool msaa,
                 bool backup = false);

// FH6: the MSAA scene's depth (bind pairs, else the game's own barriers).
ID3D12Resource* TaaSceneDepthFor(ID3D12Resource* src)
{
    ID3D12Resource* depth = TaaPairDepth(src);
    if (depth) return depth;
    // the depth must be found after this scene target showed up (buffers get recreated)
    static ID3D12Resource* askedFor;
    depth = askedFor == src ? g_taaBarrierDepth : nullptr;
    if (!depth) {
        if (askedFor != src) {
            askedFor = src;
            TaaHold(&g_taaBarrierDepth, nullptr);
        }
        g_taaWantDepth = true;   // Hook_Barrier looks for it
        InterlockedIncrement(&g_tcNoDepth);
        return nullptr;
    }
    TaaNotePair(src, depth);
    return depth;
}

void TaaOnResolve(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* src)
{
    if (!TaaCapture() || g_taa.failed || !src || !dst) return;
    if (g_taaFh6) {
        // FH6: diagnostics only (the scene's resolve is a mid-scene copy, see g_taaSceneDoneList)
        static ID3D12Resource* seen[16];
        static LONG nSeen;
        bool known = false;
        for (LONG i = 0; i < nSeen && i < 16; i++) known |= seen[i] == src;
        if (!known && nSeen < 16) {
            seen[nSeen++] = src;
            D3D12_RESOURCE_DESC a = src->GetDesc(), b = dst->GetDesc();
            Log("taa: resolve src %p %llux%u fmt %d s%u -> dst %p %llux%u fmt %d flags 0x%x; paired depth %p",
                (void*)src, a.Width, a.Height, int(a.Format), a.SampleDesc.Count, (void*)dst, b.Width, b.Height,
                int(b.Format), unsigned(b.Flags), (void*)TaaPairDepth(src));
        }
        return;
    }
    if (src != g_taaMsaaRt || !g_taaMsaaDepth) return;
    TaaRegister(cl, dst, g_taaMsaaDepth, true);
}

// MSAA off: the list that copies the scene into the tone-mapped image plays the resolve
// list's part. The depth is still DEPTH_WRITE after it; by the time the game makes it a
// shader resource (end of that batch) its memory already holds other data (probe, run 4d).
void TaaOnBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    if (g_taaFh6) {
        if (!TaaCapture() || g_taa.failed || !b) return;
        const D3D12_RESOURCE_STATES srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        for (UINT i = 0; i < n; i++) {
            if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || !b[i].Transition.pResource) continue;
            ID3D12Resource* r = b[i].Transition.pResource;
            D3D12_RESOURCE_STATES before = b[i].Transition.StateBefore, after = b[i].Transition.StateAfter;
            if (before == D3D12_RESOURCE_STATE_RENDER_TARGET && (after & srv)) {
                D3D12_RESOURCE_DESC d = r->GetDesc();
                // any sample count: with FH6's MSAA off the frame is the same, single-sample
                // (capture 2026-10-02 20:00: scene f26 s1 + D32S8 -> SRV, then the scene-image
                // pass with its own f40 depth); a later full-res f26 going to SRV in the same
                // list can't steal it - one registration per frame (g_taaRegFrame)
                if (d.Width != g_rtW || d.Height != g_rtH || d.Format != DXGI_FORMAT_R11G11B10_FLOAT)
                    continue;
                if (d.SampleDesc.Count == 1) {
                    // MSAA off: no MSAA depth to pair (the lookup only knows multisampled ones,
                    // 'no-depth' 1440/5s, 2026-10-02); the job's depth is the in-list copy below
                    // anyway, and a job without that copy is skipped
                    TaaHold(&g_taaSceneDepth, nullptr);
                    g_taaSceneDoneList = cl;
                } else if (ID3D12Resource* depth = TaaSceneDepthFor(r)) {   // the scene is finished
                    TaaHold(&g_taaSceneDepth, depth);
                    g_taaSceneDoneList = cl;
                }
            } else if (after == D3D12_RESOURCE_STATE_RENDER_TARGET && cl == g_taaSceneDoneList) {
                D3D12_RESOURCE_DESC d = r->GetDesc();
                if (d.Width != g_rtW || d.Height != g_rtH || d.SampleDesc.Count != 1 ||
                    d.Format != DXGI_FORMAT_R11G11B10_FLOAT || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
                    continue;
                g_taaSceneDoneList = nullptr;
                InterlockedIncrement(&g_tcResolve);
                // Some settings (Reflections Extreme) make the game alternate between two scene
                // images every frame - 13,000 'new targets' resets in 8 minutes, TAA history never
                // built up (flicker, 2026-10-02). Only a never-seen image is a real rebuild.
                static ID3D12Resource* known[4];
                static int knownNext;
                bool seen = false;
                for (ID3D12Resource* k : known) seen |= k == r;
                if (g_taaSceneDst != r && seen) TaaHold(&g_taaSceneDst, r);
                if (g_taaSceneDst != r) {
                    // new targets (settings change, MSAA on/off): nothing queued for the old ones
                    // may run, and the history belongs to the old image
                    TaaHold(&g_taaSceneDst, r);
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
                EyeRender e;
                if (XrPeekRenderFrame(&e) && e.eye >= 0 && LONG64(e.frameNo) == g_taaRegFrame &&
                    g_taaRawFrame == g_taaRegFrame)
                    continue;   // one per frame (the one that got its depth copy)
                TaaRegister(cl, r, g_taaSceneDepth, true);
                g_taaImgList = cl;
                TaaHold(&g_taaImgDst, r);
            } else if (cl == g_taaImgList && before == D3D12_RESOURCE_STATE_DEPTH_WRITE && (after & srv)) {
                D3D12_RESOURCE_DESC d = r->GetDesc();
                if (d.Width != g_rtW || d.Height != g_rtH || d.SampleDesc.Count != 1 ||
                    !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
                    continue;
                g_taaImgList = nullptr;
                {
                    ListBind lb = ListBindSlot(cl);
                    if (lb.list != cl || lb.n != 1 || lb.rt != g_taaImgDst || lb.ds != r) {
                        InterlockedIncrement(&g_taaBindReject);   // not the scene image's own pass
                        continue;
                    }
                }
                if (g_taaRawDepth) {   // resolution changed
                    D3D12_RESOURCE_DESC a = g_taaRawDepth->GetDesc();
                    if (a.Width != d.Width || a.Height != d.Height || a.Format != d.Format) {
                        // the GPU may still be running last frame's TAA on it: retire it and
                        // release it a few seconds later instead of now
                        DxRetire(g_taaRawDepth);   // released 30 presents later
                        g_taaRawDepth = nullptr;
                    }
                }
                if (!g_taaRawDepth) {
                    ID3D12Device* dev = nullptr;
                    if (SUCCEEDED(cl->GetDevice(IID_PPV_ARGS(&dev)))) {
                        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
                        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                               nullptr, IID_PPV_ARGS(&g_taaRawDepth))))
                            g_taaRawDepth = nullptr;
                        Log("taa: scene depth %p - in-list copy %s (%llux%u format %u)", (void*)r,
                            g_taaRawDepth ? "ready" : "FAILED", d.Width, d.Height, UINT(d.Format));
                        dev->Release();
                    }
                    if (!g_taaRawDepth) continue;
                }
                D3D12_RESOURCE_BARRIER t{};
                t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                t.Transition.pResource = r;
                t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                t.Transition.StateBefore = after;
                t.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                o_Barrier(cl, 1, &t);
                cl->CopyResource(g_taaRawDepth, r);
                t.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
                t.Transition.StateAfter = after;
                o_Barrier(cl, 1, &t);
                g_taaRawFrame = g_taaRegFrame;
                AcquireSRWLockExclusive(&g_taaLock);
                for (auto& j : g_taaJobs)
                    if (j.list == cl && !j.armed) {
                        j.depth = g_taaRawDepth;
                        j.msaa = false;
                        j.raw = true;
                        j.depthState = D3D12_RESOURCE_STATE_COPY_DEST;
                    }
                ReleaseSRWLockExclusive(&g_taaLock);
            }
        }
        return;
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
                TaaHold(&g_taaSsScene, r);
            }
        }
    }
    ID3D12Resource* scene = g_taaSsScene;
    if (!scene) return;
    for (UINT i = 0; i < n; i++)
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == scene &&
            b[i].Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_DEST) {
            TaaRegister(cl, scene, depth, false);
            return;
        }
}

void TaaRegister(ID3D12GraphicsCommandList* cl, ID3D12Resource* dst, ID3D12Resource* depth, bool msaa, bool backup)
{
    D3D12_RESOURCE_DESC d = dst->GetDesc();
    if (d.Width != g_rtW || d.Height != g_rtH || !(d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
        InterlockedIncrement(&g_tcDst);
        return;
    }
    EyeRender e;
    if (!XrPeekRenderFrame(&e) || e.eye < 0) {
        InterlockedIncrement(&g_tcNoEye);
        return;
    }
    InterlockedIncrement(&g_tcReg);
    g_taaRegFrame = LONG64(e.frameNo);
    AcquireSRWLockExclusive(&g_taaLock);
    ULONGLONG now = GetTickCount64();
    int slot = -1;
    for (int i = 0; i < 4; i++) {
        TaaJob& o = g_taaJobs[i];
        // lists are recorded in parallel: a backup job of this frame recorded before the
        // resolve list gives way to it (one TAA run per frame)
        if (!backup && o.list && o.backup && !o.armed && o.e.frameNo == e.frameNo) {
            o.list = nullptr;
            TaaJobRelease(o);
            InterlockedDecrement(&g_taaJobCount);
        }
        if (!o.list || now - o.ms > 500 || o.list == cl) slot = i;
    }
    if (slot >= 0) {
        D3D12_RESOURCE_STATES ds = backup ? D3D12_RESOURCE_STATES(g_taaSceneDepthState)
                                          : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (g_taaJobs[slot].list) InterlockedDecrement(&g_taaJobCount);   // replaced (stale or same list)
        TaaJobRelease(g_taaJobs[slot]);
        dst->AddRef();
        g_taaJobs[slot] = {cl, dst, depth, e, now, false, msaa, backup, false, ds};
        InterlockedIncrement(&g_taaJobCount);
    } else {
        InterlockedIncrement(&g_taaSkips);
    }
    ReleaseSRWLockExclusive(&g_taaLock);
}

// --- FH6 TAA anchor (Enhanced Barriers) ----------------------------------------------------------
// Frame captures 2026-10-03 (both eyes alike): exactly one list per frame - the last of its
// batch, the one that also discards the G-buffer - moves the R11G11B10 scene RENDER_TARGET ->
// SHADER_RESOURCE and, as the very next full-res barrier, the D32S8 scene depth
// DEPTH_STENCIL_WRITE -> SHADER_RESOURCE. Other lists touch both mid-frame, but never back to back
// and they go back to writing. The next batch starts post-processing. So: register the job there,
// snapshot the depth inside this list (the batch reuses memory, as in FH5), run after the batch.
struct Eb7State { ID3D12GraphicsCommandList7* list; ID3D12Resource* scene; ID3D12Resource* depth; bool registered; };
thread_local Eb7State t_eb7;            // a list is recorded by one thread at a time
volatile LONG g_tc7Pair, g_tc7Cancel, g_tc7Other;   // FH6 TAA: pairs seen, jobs cancelled (list wrote again), pairs of other passes

bool IsSceneImage(const D3D12_RESOURCE_DESC& d)
{
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == g_rtW && d.Height == g_rtH &&
           d.SampleDesc.Count == 1 && d.Format == DXGI_FORMAT_R11G11B10_FLOAT &&
           (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
}

bool IsSceneDepth(const D3D12_RESOURCE_DESC& d)
{
    return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == g_rtW && d.Height == g_rtH &&
           d.SampleDesc.Count == 1 && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) &&
           (d.Format == DXGI_FORMAT_R32G8X24_TYPELESS || d.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
            d.Format == DXGI_FORMAT_R32_TYPELESS || d.Format == DXGI_FORMAT_D32_FLOAT);
}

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

// In-list depth snapshot (Enhanced Barriers on the game's depth; our copy stays legacy COPY_DEST).
bool TaaDepthSnapshot7(ID3D12GraphicsCommandList7* cl, ID3D12Resource* r)
{
    D3D12_RESOURCE_DESC d = r->GetDesc();
    if (g_taaRawDepth) {
        D3D12_RESOURCE_DESC a = g_taaRawDepth->GetDesc();
        if (a.Width != d.Width || a.Height != d.Height || a.Format != d.Format) {
            DxRetire(g_taaRawDepth);   // resolution change: queued TAA may still read it (live render size, 2026-12-04)
            g_taaRawDepth = nullptr;
        }
    }
    if (!g_taaRawDepth) {
        ID3D12Device* dev = nullptr;
        if (FAILED(cl->GetDevice(IID_PPV_ARGS(&dev)))) return false;
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&g_taaRawDepth))))
            g_taaRawDepth = nullptr;
        Log("taa: FH6 scene depth %p - in-list copy %s (%llux%u format %u)", (void*)r, g_taaRawDepth ? "ready" : "FAILED",
            d.Width, d.Height, UINT(d.Format));
        dev->Release();
        if (!g_taaRawDepth) return false;
    }
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL,
             D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_SHADER_RESOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
    cl->CopyResource(g_taaRawDepth, r);
    EBarrier(cl, r, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT_SHADER_RESOURCE, D3D12_BARRIER_SYNC_COPY,
             D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_SHADER_RESOURCE);
    return true;
}

void TaaOnBarrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    if (!TaaCapture() || g_taa.failed || !g) return;
    Eb7State& s = t_eb7;
    if (s.list != cl) s = {cl, nullptr, nullptr, false};
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (!t.pResource) continue;
            D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
            if (d.Width != g_rtW || d.Height != g_rtH) continue;   // only full-res images matter
            bool toWrite = t.LayoutAfter == D3D12_BARRIER_LAYOUT_RENDER_TARGET ||
                           t.LayoutAfter == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS ||
                           t.LayoutAfter == D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE;
            if (s.registered) {   // the scene list writes again: not the end of the scene after all
                if (toWrite && (t.pResource == s.scene || t.pResource == s.depth)) {
                    TaaCancelList(cl);
                    InterlockedIncrement(&g_tc7Cancel);
                    s.registered = false;
                }
                continue;
            }
            if (t.LayoutBefore == D3D12_BARRIER_LAYOUT_RENDER_TARGET && t.LayoutAfter == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE &&
                IsSceneImage(d)) {
                s.scene = t.pResource;   // candidate: the very next full-res barrier must be the depth
                continue;
            }
            ID3D12Resource* scene = s.scene;
            s.scene = nullptr;
            if (!scene || t.LayoutBefore != D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE ||
                t.LayoutAfter != D3D12_BARRIER_LAYOUT_SHADER_RESOURCE || !IsSceneDepth(d))
                continue;
            InterlockedIncrement(&g_tc7Pair);
            // only the main scene (G-buffer target 0 + its depth); the mid-frame 2-target pass
            // ends with the same pair of barriers twice per frame
            if (scene != g_fh6MainScene || t.pResource != g_fh6MainDepth) {
                InterlockedIncrement(&g_tc7Other);
                continue;
            }
            EyeRender e;
            if (XrPeekRenderFrame(&e) && e.eye >= 0 && LONG64(e.frameNo) == g_taaRegFrame && g_taaRawFrame == g_taaRegFrame)
                continue;   // one per frame
            {   // a new scene image (settings change): history and queued jobs belong to the old one
                static ID3D12Resource* lastScene;
                if (lastScene != scene) {
                    if (lastScene) Log("taa: FH6 scene image %p (new game targets) - history reset", (void*)scene);
                    else Log("taa: FH6 scene image %p, depth %p (Enhanced Barriers)", (void*)scene, (void*)t.pResource);
                    lastScene = scene;
                    g_taa.latest[0] = g_taa.latest[1] = -1;
                }
            }
            TaaRegister(cl, scene, nullptr, false);
            if (!TaaDepthSnapshot7(cl, t.pResource)) {
                TaaCancelList(cl);
                continue;
            }
            g_taaRawFrame = g_taaRegFrame;
            AcquireSRWLockExclusive(&g_taaLock);
            for (auto& j : g_taaJobs)
                if (j.list == cl && !j.armed) {
                    j.depth = g_taaRawDepth;
                    j.msaa = false;
                    j.raw = true;
                    j.enhanced = true;
                    j.depthState = D3D12_RESOURCE_STATE_COPY_DEST;
                }
            ReleaseSRWLockExclusive(&g_taaLock);
            s.scene = scene;
            s.depth = t.pResource;
            s.registered = true;
        }
    }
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
                *out = j;                         // its reference goes to the caller
                j.scene = nullptr;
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

bool TaaIsBBList(ID3D12CommandList* cl)
{
    for (auto* l : g_taaBBList)
        if (l && static_cast<ID3D12CommandList*>(l) == cl) return true;
    return false;
}

void TaaAddBBList(ID3D12GraphicsCommandList* cl, ID3D12Resource* bb)
{
    if (TaaIsBBList(cl)) return;
    InterlockedIncrement(&g_dcBind);
    for (int i = 0; i < kBB; i++)
        if (!g_taaBBList[i] &&
            !InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(&g_taaBBList[i]), cl, nullptr)) {
            g_taaBBRes[i] = bb;
            g_taaBBLayout[i] = (t_bbSeen.list == cl && t_bbSeen.res == bb) ? t_bbSeen.layout : -1;
            return;
        }
    InterlockedIncrement(&g_dcNoSlot);
}

LONG TaaBBLayout(ID3D12CommandList* cl)
{
    for (int i = 0; i < kBB; i++)
        if (g_taaBBList[i] && static_cast<ID3D12CommandList*>(g_taaBBList[i]) == cl) return g_taaBBLayout[i];
    return -1;
}

// FH6 moves its back buffer with Enhanced Barriers. The upscaler copies it between two of the
// game's lists (after the tone map, before the HUD), so it has to know the layout the list left
// it in: remember the last one per list (the barrier to RENDER_TARGET comes before the bind
// that registers the list, hence t_bbSeen).
void BbOnBarrier7(ID3D12GraphicsCommandList7* cl, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    if ((!g_dlssOn && !g_uiOn) || !g) return;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            if (t.pResource && !IsBackBuf(t.pResource) && !IsGameBB(t.pResource) &&
                (t.LayoutBefore == D3D12_BARRIER_LAYOUT_COMMON || t.LayoutAfter == D3D12_BARRIER_LAYOUT_COMMON)) {
                D3D12_RESOURCE_DESC d = t.pResource->GetDesc();
                if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == g_rtW && d.Height == g_rtH &&
                    d.SampleDesc.Count == 1 && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
                    (d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                     d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                     d.Format == DXGI_FORMAT_R10G10B10A2_UNORM)) {
                    if (g_dlssOn) {
                        LONG slot = (InterlockedIncrement(&g_gameBBNext) - 1) & 7;
                        g_gameBB[slot] = t.pResource;
                    } else {
                        LONG slot = (InterlockedIncrement(&g_uiBBNext) - 1) & 7;
                        g_uiBB[slot] = t.pResource;
                    }
                    static LONG nLogged;
                    if (InterlockedIncrement(&nLogged) <= 8)
                        Log("dlss: game back buffer %p (%llux%u format %u, layout %d -> %d)", (void*)t.pResource, d.Width,
                            d.Height, UINT(d.Format), int(t.LayoutBefore), int(t.LayoutAfter));
                }
                else if (d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && (d.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)) {
                    // diagnostic (2026-10-27): a user's FH6 never had its back buffer found (HUD stayed on the monitor) -
                    // what the render targets passing through COMMON looked like instead; each size/format once, 24 at most
                    static UINT64 seen[24];
                    static LONG nSeen;
                    UINT64 key = (d.Width << 40) ^ (UINT64(d.Height) << 16) ^ (UINT64(d.Format) << 4) ^ (d.SampleDesc.Count & 15);
                    bool known = false;
                    LONG cnt = nSeen < 24 ? nSeen : 24;
                    for (LONG j = 0; j < cnt; j++)
                        if (seen[j] == key) known = true;
                    if (!known && nSeen < 24) {
                        seen[nSeen++] = key;
                        Log("dlss: not the back buffer: %p %llux%u format %u samples %u flags 0x%x, layout %d -> %d (looking for %ux%u)",
                            (void*)t.pResource, d.Width, d.Height, UINT(d.Format), d.SampleDesc.Count, UINT(d.Flags),
                            int(t.LayoutBefore), int(t.LayoutAfter), g_rtW, g_rtH);
                    }
                }
            }
            // without the upscaler the swapchain's own buffers count too: an AMD player's FH6 (7900 XT, 2026-11-08) draws
            // the frame straight into them, no game back buffer is ever learnt, so the tone-map list went unrecognised, its
            // binds were redirected into the HUD layer like UI lists and the world froze (HUD layer only, upscale=off)
            // - only while no game back buffer is known: with one (NVIDIA, upscale=off) the swapchain is taken from COMMON
            // again by the copy after the HUD, and taking that list for the tone-map list would wipe the HUD layer
            if (!g_dlssOn && !IsGameBB(t.pResource) && !(IsBackBuf(t.pResource) && !AnyUiBB())) continue;
            if (!IsBackBuf(t.pResource) && !IsGameBB(t.pResource)) continue;
            if (t.LayoutBefore == D3D12_BARRIER_LAYOUT_COMMON) {
                t_tonemapList = cl;   // not the UI list
                // HUD layer: wiped here, once per frame, in the list that runs before all UI lists.
                // FH6 records the HUD and the world-space UI (name tags, checkpoint markers) in
                // separate lists on different threads; a wipe per list erased part of the other's
                // work (blank name tags, striped checkpoint info in races, 2026-10-03).
                if (g_uiReady && o_ClearRTV && UiRedirectWanted()) {
                    const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
                    o_ClearRTV(cl, g_uiRtv, zero, 0, nullptr);
                    g_uiTmClearMs = GetTickCount64();
                    InterlockedIncrement(&g_uiTmClears);
                }
            }
            if (!g_dlssOn) continue;
            t_bbSeen = {cl, t.pResource, LONG(t.LayoutAfter)};
            for (int j = 0; j < kBB; j++)
                if (g_taaBBList[j] == cl && g_taaBBRes[j] == t.pResource) g_taaBBLayout[j] = LONG(t.LayoutAfter);
        }
    }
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
    for (auto& u : g_uiLists)
        if (u.list == cl) {
            u.redirected = u.cleared = false;
            u.wRedirected = u.wCleared = false;
            u.nvp = u.nsc = 0;
            u.list = nullptr;
        }
    {
        UiLastView& lv = UiLastSlot(cl);
        if (lv.list == cl) lv.list = nullptr;
    }
    if (t_tonemapList == cl) t_tonemapList = nullptr;
    HRESULT hr = o_ListReset(cl, a, ps);
    HotOnReset(cl, ps, hr);
    if (g_uiReady) UiPatchList(cl, false);   // a known UI list: Reset may have put the driver's functions back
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
    float4 misc;                       // MV: jitter ndc xy, mv sign, w = car known   HUD: x = no DLSS (and T.x = sharpening)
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
    // clamp hides it). No real movement crosses the picture in a frame. (A guard, from FH3 2026-11-06.)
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

// hud_layer: opacity of the UI drawn into our transparent texture. misc.z: 0 = additive (alpha
// not written by the game's UI blending), 1 = the stored alpha, 2 = its square root (the UI
// blends alpha with SrcAlpha too, which stores a squared).
float UiAlpha(float4 u)
{
    return misc.z > 1.5 ? sqrt(saturate(u.a)) : (misc.z > 0.5 ? saturate(u.a) : 0.0);
}

// Sharpening of the upscaler's image: AMD FidelityFX RCAS (FSR 1, MIT licence) on the 4-neighbour
// cross. T.x = strength: 0..1 up to RCAS's stock maximum, 1..2 its limit raised.
float3 Sharp(int2 p, float3 e)
{
    if (T.x < 0.001) return e;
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
    float lim = 0.1875 + 0.0375 * saturate(T.x - 1.0);
    float lobe = max(-lim, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * saturate(T.x);
    return saturate((lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0));
}

// headset image: DLSS output (or the game image scaled) + the HUD, scaled up
[numthreads(8, 8, 1)]
void HUD(uint3 id : SV_DispatchThreadID)
{
    int2 p = int2(id.xy);
    if (p.x >= int(sz.x) || p.y >= int(sz.y)) return;
    float2 uv = (float2(p) + 0.5) * sz.zw;
    float4 o;
    if (misc.x > 0.5) {
        o = T2.SampleLevel(Lin, uv, 0);
        if (misc.y > 1.5) {                                     // plain scaling, HUD from the layer
            float4 u = T0.Load(int3(p.x - int(misc.w), p.y, 0));
            o.rgb = saturate(o.rgb * (1.0 - UiAlpha(u)) + u.rgb);
        }
    } else {
        // The HUD exists only at the game's (smaller) size. Bilinear scaling made it soft and
        // blocky, and adding (final - pre-HUD) onto the DLSS image let the difference between
        // the rebuilt scene and the low-res one show through names and dials as noise
        // (FH6, 2026-10-03). Now: Catmull-Rom for both, and a proper alpha blend (below).
        // Edge / translucent HUD pixels are a mix of HUD and the raw low-res scene, which is
        // jittered for the upscaler and flickers frame to frame - names shimmered like before TAA.
        // So: estimate the HUD's opacity a per pixel (the smallest alpha that explains the change
        // in every channel with a HUD colour inside 0..1) and blend the HUD over the DLSS image
        // instead of over the raw scene:  out = dlss * (1 - a) + pre * a + (fin - pre)
        //   a = 1: the HUD pixel itself;  a = 0: untouched DLSS image.
        float a;
        float3 h;                                               // HUD colour premultiplied by a
        if (misc.y > 3.5) {                                     // nothing laid over it: the warp's world-only picture
            a = 0.0;
            h = 0.0;
        } else if (misc.y > 2.5) {
            float4 u = CR(T0, uv);                              // T0 = the tag layer (world-space UI at the game size)
            a = UiAlpha(u);
            h = max(u.rgb, 0.0);
        } else if (misc.y > 1.5) {
            float4 u = T0.Load(int3(p.x - int(misc.w), p.y, 0));   // T0 = the HUD layer at the headset size (hud_layer), shifted for this eye
            a = UiAlpha(u);
            h = u.rgb;
        } else {
            float3 fin = CR(T2, uv).rgb, pre = CR(T0, uv).rgb;
            float3 d = fin - pre;
            float3 room = lerp(pre, 1.0 - pre, step(0.0, d));  // how far a channel could move
            float3 ac = abs(d) / max(room, 1e-3);
            a = saturate(max(ac.r, max(ac.g, ac.b)));
            h = d + pre * a;
        }
        o = TDlss(p);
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
    volatile LONG preHudSkips;         // FH6: back buffer layout unknown at the split - no pre-HUD image that frame
    LONG usedSeq;
    EyeRender prev[2];
    bool havePrev[2];
    char status[96] = "off";
    volatile LONG evals, fallbacks, resets;
    float jitSign = 1.f, mvSign = 1.f;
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
    // DLSS model: gh6vr.ini dlss_preset (0 = NVIDIA's default, K for Quality: the transformer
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
static bool g_upPresetTry;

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
    // the AMD DLLs: beside the settings (Steam: the game folder), else beside this DLL, else beside the game's exe.
    // On Game Pass the settings are in Documents, while the game's own DLLs are in its folder.
    HMODULE m = nullptr;
    for (int i = 0; i < 3 && !m; i++) {
        HMODULE self = nullptr;
        if (i == 0) XrSettingsPath(path);
        else if (i == 1 && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                              reinterpret_cast<LPCWSTR>(&FsrInit), &self))
            GetModuleFileNameW(self, path, MAX_PATH);
        else if (i == 2) GetModuleFileNameW(nullptr, path, MAX_PATH);
        else continue;
        wchar_t* slash = wcsrchr(path, L'\\');
        if (!slash) continue;
        wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"amd_fidelityfx_loader_dx12.dll");
        m = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (m) Log("fsr: loaded %ls", path);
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

bool DlssInitNgx(ID3D12Device* dev)
{
    Dlss& d = g_dl;
    if (d.tried) return d.ngxOk;
    d.tried = true;
    wchar_t dir[MAX_PATH];
    // the game folder (our DLL's): nvngx_dlss.dll lives there. (1.5.0, 2026-11-22: was the settings folder, which on
    // Game Pass is Documents\GrayHorizon\FH<n> - NGX then fell back to the copy the game had loaded itself)
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&DlssInitNgx), &self);
    if (!self || !GetModuleFileNameW(self, dir, MAX_PATH)) XrSettingsPath(dir);
    *wcsrchr(dir, L'\\') = 0;
    const wchar_t* paths[] = {dir};
    NVSDK_NGX_FeatureCommonInfo fi{};
    fi.PathListInfo.Path = paths;
    fi.PathListInfo.Length = 1;
    fi.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_OFF;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D12_Init_with_ProjectID("5f3c9a2e-7d41-4b8e-9a6f-0c2d4e6f8a1b",
                                                            NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", dir, dev, &fi);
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
    // the game's buffer is the swapchain's kind; anything else is another image taken for it (2026-12-16, FH5
    // gh5vr.prev2.log 21:42:45: the new R11G11B10 scene target got a freed game buffer's address, the buffers below were
    // made in its format, and copying them into the eye images removed the device - DXGI_ERROR_INVALID_CALL)
    if (g_scFmt && FmtKind(fmt) != FmtKind(g_scFmt)) {
        static volatile LONG said;
        if (InterlockedIncrement(&said) <= 10)
            Log("dlss: a %ux%u picture in format %d was taken for the game's buffer, but the swapchain's is format %d - skipped "
                "(not the game's buffer: a new image at a freed one's address?)", lw, lh, (int)fmt, (int)g_scFmt);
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
            DlssSetStatus("FAILED (shaders, see gh6vr.log)");
            return false;
        }
    }
    if (d.lw == lw && d.lh == lh && d.preHud) return true;
    // (retired, not released: the eye frame in flight may still read the old ones - live render size, 2026-12-04)
    for (ID3D12Resource** r : {&d.preHud, &d.finalLow, &d.mv, &d.outDlss, &d.outFinal})
        if (*r) DxRetire(*r), *r = nullptr;
    bool ok = DlssMakeTex(dev, &d.preHud, lw, lh, fmt, false, D3D12_RESOURCE_STATE_COPY_DEST) &&
              DlssMakeTex(dev, &d.finalLow, lw, lh, fmt, false, D3D12_RESOURCE_STATE_COPY_DEST) &&
              DlssMakeTex(dev, &d.mv, lw, lh, DXGI_FORMAT_R16G16_FLOAT, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
              DlssMakeTex(dev, &d.outDlss, d.ow, d.oh, fmt, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) &&
              DlssMakeTex(dev, &d.outFinal, d.ow, d.oh, fmt, true, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (!ok) {
        Log("dlss: could not allocate buffers - off");
        d.failed = true;
        DlssSetStatus("FAILED (buffers)");
        return false;
    }
    d.preHudState = D3D12_RESOURCE_STATE_COPY_DEST;
    d.lw = lw, d.lh = lh;
    Log("dlss: buffers %ux%u -> %ux%u (format %d)", lw, lh, d.ow, d.oh, (int)fmt);
    if (g_uiLayer && (g_uiW != d.ow || g_uiH != d.oh || g_uiLW != lw || g_uiLH != lh)) {
        g_uiReady = false;   // sizes changed under it: off for this run (the old texture may still be bound)
        Log("hud layer: sizes changed - off until the next launch");
    } else {
        UiLayerCreate(dev, d.ow, d.oh, lw, lh, fmt);
    }
    return true;
}

// Exec, between the tone-mapping list and the HUD lists: save the pre-HUD image.
// The back buffer is NON_PIXEL|PIXEL_SHADER_RESOURCE there (frame captures).
void DlssPreHud(ID3D12CommandQueue* q, ID3D12Resource* bb, LONG layout = -1)
{
    Dlss& d = g_dl;
    InterlockedIncrement(&g_dcPreCall);
    if (!g_taa.list || !bb) {
        InterlockedIncrement(&g_dcPreNoList);
        return;
    }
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
    // FH6 (Enhanced Barriers): copy from the layout the game's list left the back buffer in
    // and put it back exactly; a layout we don't know = no pre-HUD image this frame.
    ID3D12GraphicsCommandList7* l7 = nullptr;
    D3D12_BARRIER_SYNC bsync = D3D12_BARRIER_SYNC_ALL;
    D3D12_BARRIER_ACCESS bacc = D3D12_BARRIER_ACCESS_COMMON;
    if (o_Barrier7) {
        bool known = true;
        if (layout == LONG(D3D12_BARRIER_LAYOUT_RENDER_TARGET))
            bsync = D3D12_BARRIER_SYNC_RENDER_TARGET, bacc = D3D12_BARRIER_ACCESS_RENDER_TARGET;
        else if (layout == LONG(D3D12_BARRIER_LAYOUT_SHADER_RESOURCE))
            bacc = D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        else if (layout != LONG(D3D12_BARRIER_LAYOUT_COMMON))
            known = false;
        static LONG nLogged;
        if (InterlockedIncrement(&nLogged) <= 6) Log("dlss: pre-HUD copy, back buffer %p layout %ld%s", (void*)bb, layout, known ? "" : " (unknown - skipped)");
        if (!known || FAILED(l->QueryInterface(IID_PPV_ARGS(&l7))) || !l7) {
            InterlockedIncrement(&d.preHudSkips);
            TaaSubmit(q, ai, "the mod's list from DlssPreHud");
            dev->Release();
            return;
        }
        EBarrier(l7, bb, D3D12_BARRIER_LAYOUT(layout), D3D12_BARRIER_LAYOUT_COPY_SOURCE, bsync, D3D12_BARRIER_SYNC_COPY, bacc,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE);
    } else {
        TaaBarrier(l, bb, kBBState, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    TaaBarrier(l, d.preHud, d.preHudState, D3D12_RESOURCE_STATE_COPY_DEST);
    l->CopyResource(d.preHud, bb);
    if (l7) {
        EBarrier(l7, bb, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_LAYOUT(layout), D3D12_BARRIER_SYNC_COPY, bsync,
                 D3D12_BARRIER_ACCESS_COPY_SOURCE, bacc);
        l7->Release();
    } else {
        TaaBarrier(l, bb, D3D12_RESOURCE_STATE_COPY_SOURCE, kBBState);
    }
    TaaBarrier(l, d.preHud, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    d.preHudState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    TaaSubmit(q, ai, "the mod's list from DlssPreHud");
    InterlockedIncrement(&d.preHudSeq);
    dev->Release();
}

// The HUD layer texture: w x h (what the eye images are), the game rendering lw x lh.
void UiLayerCreate(ID3D12Device* dev, UINT w, UINT h, UINT lw, UINT lh, DXGI_FORMAT fmt)
{
    if (!g_uiOn || g_uiLayer || !o_RSViewports || !o_RSScissors || !o_ClearRTV || !o_OMSetRT || !o_Barrier7) return;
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
    rd.Format = fmt;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    ID3D12Resource* tex = nullptr;
    if (SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_uiHeap))) &&
        SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv,
                                               IID_PPV_ARGS(&tex)))) {
        g_uiRtv = g_uiHeap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(tex, nullptr, g_uiRtv);
        g_uiW = w, g_uiH = h, g_uiLW = lw, g_uiLH = lh;
        g_uiLayer = tex;
        {
            // the tag layer (world-space UI), at the game size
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
        Log("hud layer: %ux%u texture ready (game size %ux%u, alpha mode %d)", w, h, lw, lh, g_uiAlpha);
    } else {
        Log("hud layer: could not create the texture - off");
    }
}

// Live headset image size (FH4 port, 2026-12-04). With DLSS / FSR the headset images change size only when asked (camhook:
// DxSetHeadsetSize before the render size request); without an upscaler they are the game's size and follow every
// resize. Applied in the ResizeBuffers hook (the game's GPU work drained): the upscaler's output buffers and features
// are made again at their next use, the HUD layer (headset image size) now; xrhook remakes the eye images at the next
// present (XrGameResized).
static volatile LONG g_pendOw, g_pendOh;
void DxSetHeadsetSizeNs(unsigned ow, unsigned oh)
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
    if (!g_uiReady || !g_uiLayer || (g_uiW == ow && g_uiH == oh)) return;
    // the HUD layer is the headset image's size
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

// The game changed its render size while running (live render size, FH4 port 2026-12-04). With an upscaler the HUD layer is
// the headset image's size and stays; only the tag layer (game size) and the game size the HUD hooks scale from follow.
// The old tag texture is released some frames later (an eye frame in flight may still read it). (Until now FH6 turned the
// HUD layer off for the rest of the run: the HUD went into the game's picture.)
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
    Log("hud layer: game size %ux%u -> %ux%u (layer %ux%u kept%s)", g_uiLW, g_uiLH, lw, lh, g_uiW, g_uiH, wt ? ", tag layer rebuilt" : "");
    g_uiLW = lw, g_uiLH = lh;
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
                                      DXGI_FORMAT fu)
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
    dev->CreateUnorderedAccessView(nullptr, nullptr, &uv, h);
    return g;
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
    } else {   // never seen: FH6's UI works with the full frame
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
    InterlockedIncrement(&g_uiVpCalls);
    if (g_uiReady && v && n && n <= 16) {
        if (UiList* u = UiFind(cl)) {
            UILOG("ui %p t%lu: viewport %.0fx%.0f at %.0f,%.0f (%u) %s", (void*)cl, GetCurrentThreadId(), v[0].Width, v[0].Height,
                  v[0].TopLeftX, v[0].TopLeftY, n, u->redirected ? "-> scaled" : "as is");
            u->nvp = n;
            memcpy(u->vp, v, n * sizeof(D3D12_VIEWPORT));
            if (u->redirected) {
                UiList one = *u;
                one.nsc = 0;                       // viewports only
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
    if (g_uiReady && r && n && n <= 16) {
        if (UiList* u = UiFind(cl)) {
            UILOG("ui %p t%lu: scissor %ld,%ld - %ld,%ld (%u) %s", (void*)cl, GetCurrentThreadId(), r[0].left, r[0].top, r[0].right,
                  r[0].bottom, n, u->redirected ? "-> scaled" : "as is");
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

// back-buffer binds that were not redirected, by reason (5 s): 0 tone-map list, 1 xr off, 2 layer not live, 3 no eye,
// 4 menu, 5 no camera update, 6 changed while asked, 7 has depth, 8 no list slot, 9 world fov
volatile LONG g_uiSkip[10];
volatile LONG g_tmLogLeft = 120;   // tone-map list binds logged (diagnostic, 2026-10-28)
__declspec(noinline) void STDMETHODCALLTYPE HookBody_OMSetRT(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rts,
                                    BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* dsv)
{
    bool uiBind = false;   // this bind belongs to the HUD list: no foveated rendering on it
    {
        // HUD layer: the UI list's back-buffer binds go to our headset-size texture instead
        UiList* ul = g_uiReady ? UiFind(cl) : nullptr;
        bool redir = false, wredir = false;
        RtvInfo r0{};
        bool bbBind = g_uiReady && n == 1 && rts && LookupView(g_rtv, rts[0].ptr, &r0) && IsOrLikeGameBB(r0.res);
        if (g_uiReady && t_tonemapList == cl && g_tmLogLeft > 0 && UiRedirectWanted()) {
            // diagnostic (2026-10-28): a player's FH6 draws the HUD every other frame and binds the back buffer in the
            // tone-map list on the frames between (HUD seen twice in one eye) - every bind of the tone-map list, in order
            static thread_local ID3D12GraphicsCommandList* tmList;
            static thread_local int tmIdx, tmFrame;
            if (tmList != cl) tmList = cl, tmIdx = 0, tmFrame++;
            RtvInfo o{};
            bool known = n && rts && LookupView(g_rtv, rts[0].ptr, &o);
            RtvInfo dd{};
            bool depth = dsv && LookupView(g_dsv, dsv->ptr, &dd) && dd.res;
            if (InterlockedDecrement(&g_tmLogLeft) >= 0)
                Log("tonemap list %p t%lu (list #%d): bind #%d, %u target(s), rt0 %p %ux%u fmt %u%s%s", (void*)cl, GetCurrentThreadId(),
                    tmFrame, tmIdx, n, known ? (void*)o.res : nullptr, known ? o.w : 0, known ? o.h : 0, known ? o.fmt : 0,
                    known && IsGameBB(o.res) ? " = BACK BUFFER" : "", depth ? " + depth" : "");
            tmIdx++;
        }
        if (bbBind && t_tonemapList == cl) InterlockedIncrement(&g_uiSkip[0]);
        else if (bbBind && !UiRedirectWanted()) InterlockedIncrement(&g_uiSkip[UiRedirectWhyNot() > 0 ? UiRedirectWhyNot() : 6]);
        if (bbBind && t_tonemapList != cl && UiRedirectWanted()) {
            RtvInfo dd{};
            bool depth = dsv && LookupView(g_dsv, dsv->ptr, &dd) && dd.res;
            bool world = t_uiFov >= 1.f, tagLayer = world && g_wuOn && g_wuLayer;
            if ((!depth || tagLayer) && !ul) {
                ul = UiClaim(cl);
                if (!ul) InterlockedIncrement(&g_uiNoSlot);
            }
            wredir = tagLayer && ul;
            if (world && !wredir) InterlockedIncrement(&g_uiWorldBinds);
            redir = !depth && ul && t_uiFov < 1.f;
            if (!redir && !wredir) InterlockedIncrement(&g_uiSkip[depth ? 7 : !ul ? 8 : 9]);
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
            // world-space UI: into the tag layer, at the game's own size (viewport and depth target as they are)
            if (ul->redirected) {
                ul->redirected = false;
                UiApplyView(cl, *ul, false);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE sub = g_wuRtv;
            o_OMSetRT(cl, 1, &sub, FALSE, dsv);
            ul->wRedirected = true;
        } else if (redir) {
            UILOG("ui %p t%lu: bind back buffer %p -> HUD layer%s (list had %u viewport(s) %.0fx%.0f, %u scissor(s))", (void*)cl,
                  GetCurrentThreadId(), (void*)r0.res, ul->cleared ? "" : " + clear", ul->nvp, ul->nvp ? ul->vp[0].Width : 0.f,
                  ul->nvp ? ul->vp[0].Height : 0.f, ul->nsc);
            D3D12_CPU_DESCRIPTOR_HANDLE sub = g_uiRtv;
            o_OMSetRT(cl, 1, &sub, FALSE, nullptr);
            if (!ul->cleared) {
                const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
                // fallback only: normally the tone-map list wipes the layer once per frame
                if (GetTickCount64() - g_uiTmClearMs > 200) o_ClearRTV(cl, sub, zero, 0, nullptr);
                ul->cleared = true;
                InterlockedIncrement(&g_uiRedirs);
            }
            ul->redirected = true;
            g_uiRedirMs = GetTickCount64();
            UiApplyView(cl, *ul, true);
        } else {
            o_OMSetRT(cl, n, rts, single, dsv);
            if (ul) {
                RtvInfo o{};
                bool known = n && rts && LookupView(g_rtv, rts[0].ptr, &o);
                UILOG("ui %p t%lu: bind %u target(s), rt0 %p %ux%u fmt %u%s%s", (void*)cl, GetCurrentThreadId(), n,
                      known ? (void*)o.res : nullptr, known ? o.w : 0, known ? o.h : 0, known ? o.fmt : 0,
                      known && IsGameBB(o.res) ? " = BACK BUFFER, NOT redirected" : "", ul->redirected ? " (leaving the layer)" : "");
            }
            if (ul && ul->redirected) {
                ul->redirected = false;
                UiApplyView(cl, *ul, false);
            }
        }
    }
    if (g_capOn) CapBind(cl, n, rts, dsv, single);
    if (g_taaOn && g_taaFh6) {
        RtvInfo r{}, d{};
        ListBind b{cl, n, nullptr, nullptr};
        if (n && rts && LookupView(g_rtv, rts[0].ptr, &r)) b.rt = r.res;
        if (dsv && LookupView(g_dsv, dsv->ptr, &d)) b.ds = d.res;
        ListBindSlot(cl) = b;
    }
    if (n && rts && g_rtW) {
        // Menu detector (frame captures 2026-10-02): with the pause menu or the map open, FH6
        // blurs the world behind it down to an R8G8B8A8 target 1/128 of the screen (40x27 at
        // 5240x3456), drawn every frame; never while driving (the same size in R11G11B10 is bloom).
        // Some pop-ups over driving use the same blur but keep the HUD (false flat screen,
        // captures 2026-10-02): the HUD's square R8G8B8A8 targets (819/821 px at 3456 high, about
        // a quarter of the height) are drawn while driving and under pop-ups, never in the pause
        // menu or the map - a menu needs the blur AND no HUD.
        RtvInfo r{};
        if (LookupView(g_rtv, rts[0].ptr, &r) && r.samples == 1 && r.fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
            // FH6 (captures 2026-10-03, 3136x2900, counts per single frame): the 1/128 and 1/8
            // targets are bound 3 times a frame driving or not, so they say nothing. With the map
            // or a menu up (cockpit camera still running) the 1/32-size blur target (98x90) is
            // bound 8 times a frame against 4 while driving, and the HUD's own targets - 492x490
            // and 494x492, nearly square, about 1/6 of the height - are missing. Counted per frame
            // (latched in CapOnPresent); a menu = heavy blur AND no HUD.
            if (r.w + 1 >= g_rtW / 32 && r.w <= g_rtW / 32 + 1 && r.h + 1 >= g_rtH / 32 && r.h <= g_rtH / 32 + 1)
                InterlockedIncrement(&g_blur8Binds);
            // FH6's HUD targets are 2 px wider than high and ~1/5.9 of the frame height (492x490,
            // 494x492 at 2900). A plain "nearly square, 1/7..1/4" test also caught the 512x512
            // target FH6 draws every frame, map or not (log 2026-10-03 10:50: HUD 'seen' in the map).
            else if (r.w == r.h + 2 && r.h * 63 >= g_rtH * 10 && r.h * 55 <= g_rtH * 10)
                g_hudSquareMs = GetTickCount64();
        }
    }
    if (TaaCapture() && n >= 6 && rts && dsv) {
        // FH6: the main scene = render target 0 of the G-buffer pass (8 targets) and its depth.
        // A mid-frame 2-target pass ends the same way as the scene (R11G11B10 + D32S8 to shader
        // resource, twice per frame - capture 2026-10-03), so the TAA anchor only takes these two.
        RtvInfo r{}, d{};
        // (a later 4/6-target pass draws into the same scene image with a D16 depth - capture
        // 2026-10-03 01:13 - so the main depth must be the D32S8 one)
        if (LookupView(g_rtv, rts[0].ptr, &r) && LookupView(g_dsv, dsv->ptr, &d) && r.res && d.res && r.samples == 1 &&
            r.w == g_rtW && r.h == g_rtH && r.fmt == DXGI_FORMAT_R11G11B10_FLOAT && d.w == g_rtW && d.h == g_rtH &&
            d.fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT && (g_fh6MainScene != r.res || g_fh6MainDepth != d.res)) {
            Log("taa: FH6 main scene %p, depth %p (G-buffer pass, %u targets)", (void*)r.res, (void*)d.res, n);
            TaaHold(&g_fh6MainScene, r.res);
            TaaHold(&g_fh6MainDepth, d.res);
        }
    }
    if (TaaCapture() && n && rts && dsv) {
        // the MSAA scene target and the depth drawn with it (temporal AA inputs)
        RtvInfo r{}, d{};
        bool haveR = LookupView(g_rtv, rts[0].ptr, &r), haveD = haveR && LookupView(g_dsv, dsv->ptr, &d);
        if (haveD && r.samples > 1 && r.w == g_rtW && r.h == g_rtH && d.w == g_rtW && d.h == g_rtH) {
            TaaHold(&g_taaMsaaRt, r.res);
            TaaHold(&g_taaMsaaDepth, d.res);
            if (r.fmt == DXGI_FORMAT_R11G11B10_FLOAT && d.res && TaaPairDepth(r.res) != d.res) TaaNotePair(r.res, d.res);
        } else if (haveD && r.res && r.samples == 1 && r.w == g_rtW && r.h == g_rtH &&
                   r.fmt == DXGI_FORMAT_R11G11B10_FLOAT && d.res && d.samples == 1 && d.w == g_rtW && d.h == g_rtH &&
                   d.fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT &&   // the main scene depth (other passes use D32)
                   (r.res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
            // FH6 alternates two such scenes every frame: ~440 log lines/s, flushed from the render
            // threads (2026-10-03 01:16) - log only the first few
            static LONG nLogged;
            if ((g_taaSsRt != r.res || g_taaSsDepth != d.res) && InterlockedIncrement(&nLogged) <= 6)
                Log("taa: MSAA off - scene %p, depth %p (single-sample)", (void*)r.res, (void*)d.res);
            TaaHold(&g_taaSsRt, r.res);
            TaaHold(&g_taaSsDepth, d.res);
        }
    }
    if (TaaCapture() && n && rts) {
        RtvInfo r{};
        if (LookupView(g_rtv, rts[0].ptr, &r) && IsBackBuf(r.res)) TaaAddBBList(cl, r.res);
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
    if (g_dArmed) DescOnSetRT(cl, n, rts);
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

    g_vrsAlloc->Reset();
    g_vrsList->Reset(g_vrsAlloc, nullptr);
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
    for (UINT i = 0; i < 8; i++) {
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

extern thread_local int t_execDepth;
extern volatile LONG g_reenterExec;
// FH6 submits on two DIRECT queues. The one that matters is the queue the presenting thread
// submitted to last (the frame being presented); copying the back buffer on the other one is
// unsynchronised and could grab the previous frame = the other eye (IPD looked 100+ mm).
thread_local ID3D12CommandQueue* t_lastDirect;
__declspec(noinline) void STDMETHODCALLTYPE HookBody_Exec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    if (t_execDepth > 0) {
        if (InterlockedIncrement(&g_reenterExec) <= 3) Log("ExecuteCommandLists re-entered - passing through");
        o_Exec(q, n, lists);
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
    if (g_dArmed) DescLogExec(q, n, lists);
    S13AtExec(q, n, lists);
    ReflFixAtExec(q, n, lists);
    HistSwapAtExec(q, n, lists);
    HistSwapHalfAtExec(q, n, lists);   // hist_swap=5: before the frame's first lists
    D3D12_COMMAND_QUEUE_DESC d = q->GetDesc();
    const char* gw = d.Type == D3D12_COMMAND_LIST_TYPE_DIRECT ? "the game's command lists (direct queue)"
                     : d.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "the game's command lists (compute queue)"
                     : "the game's command lists (other queue)";   // GitHub #27: GhDevCheck after each batch
    if (d.Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        g_gameQueue = q;
        t_lastDirect = q;
    }
    if (g_capOn)
        for (UINT i = 0; i < n; i++)
            if (CapEv* e = CapNew(CAP_EXEC, lists[i])) {
                e->a = q;
                e->n = i;
            }
    if (g_taaJobCount > 0 && g_taaFh6 && !g_dlssOn && g_taaOn && lists) {
        // FH6: the scene is final (resolved + the post-resolve passes) when the batch holding
        // the resolve list has run; FH6 has already made the MSAA depth and the scene image
        // shader resources there (frame capture 2026-09-30). Run depth snapshot + TAA right
        // after that batch, on the same queue, before post-processing reads the scene.
        TaaJob jd;
        bool here = false;
        for (UINT i = 0; i < n && !here; i++) here = TaaFindUnarmed(lists[i], &jd);
        o_Exec(q, n, lists), GhDevCheck(gw, int(n));
        if (here) {
            InterlockedIncrement(&g_tcHere);
            TaaArm(jd.list);
            TaaJob j;
            EyeRender now;
            bool took = TaaTakeArmed(&j);
            if (took) InterlockedIncrement(&g_tcTake);
            if (took && XrPeekRenderFrame(&now) && now.eye >= 0) {
                InterlockedIncrement(&g_tcPeek);
                if (now.frameNo != j.e.frameNo) InterlockedIncrement(&g_taaRelabel);
                j.e = now;
                if (!j.raw) {   // its in-list depth copy didn't happen: skip rather than reproject with garbage
                    InterlockedIncrement(&g_taaNoCopy);
                    TaaJobRelease(j);
                    return;
                }
                TaaDepthCopy(q, j, j.depthState);
                TaaRun(q, j);
                if (j.backup) InterlockedIncrement(&g_taaBackupRuns);
            }
            if (took) TaaJobRelease(j);
        }
        return;
    }
    if ((g_taaJobCount > 0 || g_dlssOn || DepthOnly()) && lists) {
        // Temporal AA runs right before the batch that tone-maps into the back buffer. After
        // ResolveSubresource FH4 still rebuilds the resolved scene twice (a compute pass at
        // the end of that batch, then a full draw into it in the next batch, after bloom);
        // both overwrote earlier attempts. The HUD draws after tone mapping.
        bool bb = false;
        for (UINT i = 0; i < n; i++) bb |= TaaIsBBList(lists[i]);
        TaaJob j{};
        bool tookBB = bb && g_taa.depth && !g_dlssOn && g_taaOn && TaaTakeArmed(&j);   // (forzavista too: FH6 has real scenes there, not FH4's white box)
        if (tookBB) {
            // The frame about to be tone-mapped and presented is the oldest queued one. The
            // resolve-time lookup can be a frame early (the next frame is recorded while the
            // previous one is still being submitted): that is the other eye.
            EyeRender now;
            if (XrPeekRenderFrame(&now) && now.eye >= 0) {
                if (now.frameNo != j.e.frameNo) InterlockedIncrement(&g_taaRelabel);
                j.e = now;
                TaaRun(q, j);   // before tone mapping reads the scene
            }
            TaaJobRelease(j);
        }
        // split after the resolve list: snapshot the depth while it is still the scene's;
        // with DLSS also after the tone-mapping list: save the image before the HUD
        UINT start = 0;
        bool preDone = false;
        for (UINT i = 0; i < n; i++) {
            TaaJob jd;
            bool depthHere = TaaFindUnarmed(lists[i], &jd);
            ID3D12Resource* bbRes = (g_dlssOn && !preDone) ? TaaBBRes(lists[i]) : nullptr;
            if (!depthHere && !bbRes) continue;
            o_Exec(q, i + 1 - start, lists + start), GhDevCheck(gw, int(i + 1 - start));
            start = i + 1;
            InterlockedIncrement(&g_dcSplit);
            if (depthHere) {
                InterlockedIncrement(&g_dcDepth);
                // FH6 jobs carry the in-list depth copy (COPY_DEST), FH4's the live depth buffer
                // only with the in-list depth copy: without it (the game's MSAA off) the job has no
                // depth buffer of ours - it crashed here on 2026-10-05
                if (jd.raw && jd.depth) TaaDepthCopy(q, jd, jd.depthState);
                else {
                    static ULONGLONG said;
                    InterlockedIncrement(&g_taaNoCopy);
                    if (GetTickCount64() - said > 30000) {
                        said = GetTickCount64();
                        Log("upscaler: no depth copy for this frame - is the game's MSAA off? (it needs MSAA on)");
                    }
                }
                // With the upscaler nothing takes armed jobs. FH4 re-registers on the same list
                // every frame (the slot is reused); FH6 records on a pool of lists, the four
                // slots filled up and only ~10 snapshots/s got through (2026-10-03). Done = dropped.
                if (g_dlssOn || DepthOnly()) TaaCancelList(static_cast<ID3D12GraphicsCommandList*>(lists[i]));
                else TaaArm(lists[i]);
            }
            if (bbRes) {
                DlssPreHud(q, bbRes, TaaBBLayout(lists[i]));
                preDone = true;
            }
        }
        if (start < n) o_Exec(q, n - start, lists + start), GhDevCheck(gw, int(n - start));
        return;
    }
    o_Exec(q, n, lists), GhDevCheck(gw, int(n));
}

void STDMETHODCALLTYPE Hook_Exec(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists)
{
    static GhStackSlot slot = {"ExecuteCommandLists", kGhStackNeed};
    GhCpuSample(1);   // which core the submit threads run on (ghcpu.inc)
    if (GhStackLow(slot)) return o_Exec(q, n, lists);
    SeqExec(q, n, lists);
    return HookBody_Exec(q, n, lists);
}

bool g_gpuMonitor;   // gh6vr.ini gpu_monitor=1 (NVML GPU load in the log)
thread_local int t_presentDepth, t_execDepth;
volatile LONG g_reenterPresent, g_reenterExec;

__declspec(noinline) HRESULT STDMETHODCALLTYPE HookBody_Present(IDXGISwapChain* sc, UINT sync, UINT flags)
{
    // FH6 crashed in __chkstk (stack overflow) at its first Present with this hook in place:
    // never nest, and log how much stack the presenting thread has.
    if (t_presentDepth > 0) {
        if (InterlockedIncrement(&g_reenterPresent) <= 3) Log("Present re-entered (depth %d) - passing through", t_presentDepth);
        return o_Present(sc, sync, flags);
    }
    static bool stackLogged;
    if (!stackLogged) {
        stackLogged = true;
        ULONG_PTR lo = 0, hi = 0;
        GetCurrentThreadStackLimits(&lo, &hi);
        volatile char here;
        Log("Present thread %lu: stack %llu KB, %llu KB free", GetCurrentThreadId(),
            (unsigned long long)(hi - lo) / 1024, (unsigned long long)((ULONG_PTR)&here - lo) / 1024);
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
        if (d.BufferDesc.Format != DXGI_FORMAT_UNKNOWN) g_scFmt = d.BufferDesc.Format;
        Log("game swapchain %p: %ux%u format %d buffers %u windowed %d, direct queue %p",
            sc, d.BufferDesc.Width, d.BufferDesc.Height, (int)d.BufferDesc.Format, d.BufferCount,
            d.Windowed, g_gameQueue);
        RECT cr{}, wr{};
        GetClientRect(d.OutputWindow, &cr);
        GetWindowRect(d.OutputWindow, &wr);
        Log("game window %p: client %ldx%ld, window %ld,%ld %ldx%ld, DPI %u", (void*)d.OutputWindow, cr.right - cr.left,
            cr.bottom - cr.top, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top, GetDpiForWindow(d.OutputWindow));
    }
    CapOnPresent();
    if (g_gpuMonitor) GpuUtilSample(g_gameQueue);
    VrsOnPresent(sc);   // before XrOnPresent, which retires the frame being presented
    ID3D12CommandQueue* pq = t_lastDirect ? t_lastDirect : g_gameQueue;
    static ID3D12CommandQueue* loggedQ;
    if (pq != loggedQ) {
        loggedQ = pq;
        Log("present queue %p (this thread's last DIRECT submit; global last %p)", pq, g_gameQueue);
    }
    XrFrameMark(1);   // FT_PRE: the hook's own work before the XR part
    GhDevCheck("the game's frame, before the mod's headset work at Present", -1, true);
    XrOnPresent(sc, pq);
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

long long DxPresentCount() { return g_totalPresents; }   // camhook: a 3D menu's repeat updates, one eye per presented frame

// --- D3D12's crash breadcrumbs (DRED) -----------------------------------------------------------------------------
// When the GPU device is lost the game stops itself with a store to address 0 (FH4: exe+0x333AA6C, "Video card"), and
// the crash report shows only the thread that noticed. So the crash report always gives the removal reason, and
// <mod>.ini [debug] dred=1 (off by default: it costs a few percent of GPU time) switches DRED on before the game makes
// its device (Worker, first thing): DxDredReport then lists the command lists that hadn't finished and their last
// operations, from Present (device removed / reset) and from the crash report. The mod's own lists are named
// "GrayHorizon ..." (TAA, VRS, XR = DLSS, warp, HUD, copies); anything else is the game's. Must be read with care: the
// mod's VRS and sampler changes sit inside the game's own lists.
// Test: [debug] crash_test=4 removes the device on purpose (crash_test_delay=75, so the game is running by then).
void DxEnableDred()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    if (!GetPrivateProfileIntW(L"debug", L"dred", 0, ini)) return;
    ID3D12DeviceRemovedExtendedDataSettings* s = nullptr;
    HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&s));
    if (SUCCEEDED(hr)) {
        s->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
        s->Release();
    }
    Log("DRED (D3D12 breadcrumbs + page faults) for the game's device: 0x%08lx", hr);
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
    static volatile LONG said, listed;
    ID3D12CommandQueue* q = g_gameQueue;
    ID3D12Device* dev = nullptr;
    if (listed || !q || FAILED(q->GetDevice(IID_PPV_ARGS(&dev))) || !dev) return;
    HRESULT reason = dev->GetDeviceRemovedReason();
    if (reason == S_OK) {   // an ordinary crash, nothing to do with the GPU
        dev->Release();
        return;
    }
    if (InterlockedIncrement(&said) == 1)
        Log("GPU device lost (%s): reason 0x%08lx (%s) - the game stops itself after this; the GPU, its driver or a graphics command, "
            "not a game thread", why, reason, reason == DXGI_ERROR_DEVICE_HUNG ? "hung" : reason == DXGI_ERROR_DEVICE_RESET ? "reset" :
            reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "driver internal error" : reason == DXGI_ERROR_DEVICE_REMOVED ? "removed" : "?");
    // from Present the runtime may not have finished yet: the crash report comes moments later and has the last word
    bool final = !strcmp(why, "crash");
    if (final) Sleep(1000);
    if (DxDredLists(dev, q, final)) listed = 1;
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
// A tester's FH3 (ported to all four mods; RTX 2080 SUPER, WMR via SteamVR, FSR, foveated) lost the device on the first stereo pair with reason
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

bool GhCloseList(ID3D12GraphicsCommandList* l, const char* what)
{
    HRESULT hr = l->Close();
    if (SUCCEEDED(hr)) return true;
    static volatile LONG said;
    if (InterlockedIncrement(&said) <= 20)
        Log("list check: the mod's command list \"%s\" closed with error 0x%08lx - NOT sent to the GPU (sending a list with "
            "errors makes D3D12 remove the device: GitHub #27)", what, hr);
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
    // the game frees its back buffers for a new size, and they were kept here: IsOrLikeGameBB called GetDesc on the
    // boot screen's 1600x900 one, long gone, and crashed (Game Pass, 2026-10-31, the first 3D frame after the menus)
    if (w && h && (w != g_rtW || h != g_rtH)) {
        for (auto& b : g_gameBB) b = nullptr;
        for (auto& b : g_uiBB) b = nullptr;
    }
    HRESULT hr = o_Resize(sc, n, w, h, f, fl);
    // the new size at once: the game moves its new back buffer through COMMON before the next Present, where g_rtW was
    // read, so BbOnBarrier7 turned it away for the old size and the HUD never left the flat screen (player log 10-27)
    if (SUCCEEDED(hr) && w && h && (w != g_rtW || h != g_rtH)) {
        g_rtW = w;
        g_rtH = h;
        g_vrsBuiltMode = -1;
    }
    if (SUCCEEDED(hr) && w && h) {   // (the game's GPU work is drained here: a safe point)
        DxOutputResized(w, h);
        DxHudLayerGameResized(w, h);
    }
    XrOnResize();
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
// most, seen at a shallow angle (players' "blurry ground"; GrayHorizon's FH5 ground looked better at an 82-89% render scale).
// The upscalers' makers recommend log2(render scale) - 1 more bias (-1.58 at 67%, -2 at 50%, -1 at 100% / DLAA).
// Only the game's own anisotropic samplers that wrap and have no bias of their own - its tiling surface textures - get
// it (mip_bias_scope=all: every anisotropic one; that took the tyre and skid marks out of the headset picture in FH5,
// 2026-10-23: they are a texture of their own that clamps at its edges), as they are created: samplers for
// descriptor heaps (CreateSampler) and the static samplers in its root signatures (CreateRootSignature). Post-processing,
// shadow and comparison samplers, the mod's own and the upscalers' are left alone. gh6vr.ini mip_bias: auto (that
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

#define GH_CE_ENHANCED       // FH6 moves the exposure texture with Enhanced Barriers
#define GH_CE_OWN_COPYDESC   // (dxhook's CopyDescriptors hook is not always in)
#define GH_CE_LAG 8          // (one pass a frame: ~8 frames of lag on the game's value)
// Chase view (2026-12-06, from FH4 - GrayHorizon: a car's own exposure, +3 stops for its dark cockpit, made the chase view far
// too bright): a car's stops are for its cockpit; behind the car only Exposure (global), the player's taste for every
// view, applies. [settings] chase_exposure=1: the car's stops there too (the old way). Read every 5 s.
int CeChaseTotal()
{
    static ULONGLONG at;
    static bool carToo;
    ULONGLONG now = GetTickCount64();
    if (!at || now - at > 5000) {
        at = now;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        carToo = GetPrivateProfileIntW(L"settings", L"chase_exposure", 0, ini) != 0;
    }
    return carToo ? ::XrExpoTotal() : ::XrGlobalExpo();
}
#define GH_CE_TOTAL() ((g_chaseOwn || g_outsideCam) ? CeChaseTotal() : ::XrExpoTotal())   // Exposure (global) + this car (2026-12-04); chase: global
#include "ghdepthclamp.inc"   // depth_clamp: graphics PSOs without depth clip (2026-11-17)
#include "ghcarexpo.inc"   // per-car exposure (menu "Car exposure", 2026-11-17)

LRESULT CALLBACK DummyProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }

}   // namespace

// FH6 crash bisect (gh6vr.ini dx_level): 0 no DX at all, 1 dummy device/swapchain only,
// 2 + Present hook, 3 + ResizeBuffers, 4 + ExecuteCommandLists (default, needed for VR).
int g_dxLevel = 4;

void** g_scVt;      // shared IDXGISwapChain / ID3D12CommandQueue vtables (from the dummies)
void** g_queueVt;

template <typename T>
bool PatchVt(void** vt, int slot, void* hook, T* orig)
{
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = reinterpret_cast<T>(vt[slot]);
    InterlockedExchangePointer(&vt[slot], hook);
    VirtualProtect(&vt[slot], sizeof(void*), old, &old);
    return true;
}

// start_early: our Present hook must go in AFTER the Steam overlay's (installed first, ours
// sat under it and the overlay crashed on the first frame - GameOverlayRenderer64.dll AV,
// 2026-10-02 19:00). The overlay hooks on its own schedule; it has done so once the shared
// Present slot or the start of the function it pointed to has changed.
void* g_presentAtLaunch;
uint8_t g_presentBytes[16];
bool g_presentPreHooked;   // Present was already patched when we first looked (the overlay was quicker)
bool DxPresentHookedByOthers()
{
    if (!g_scVt || !g_presentAtLaunch) return false;
    // (g_presentPreHooked is only logged: going in at once when the overlay was there first made FH5 exit at its
    // first Present, 2026-10-08 - guard-page exception at exe+0x582af94. The wait that follows is what keeps our
    // hooks out of the game's first frames.)
    if (g_scVt[SLOT_PRESENT] != g_presentAtLaunch) return true;
    uint8_t now[16];
    __try {
        memcpy(now, g_presentAtLaunch, sizeof(now));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return memcmp(now, g_presentBytes, sizeof(now)) != 0;
}

// Second half, once the world is loaded (camhook): the frame hooks.
// Retired resources (game-size textures replaced after a live resize): released 30 presents later, checked every present.
// Full: the oldest goes first - it is the furthest from any frame still in flight. (FH4 port, 2026-12-04.)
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

// ---- live render size (2026-12-04, port of FH4's): FH6's render thread, found by its code (its RTTI names are scrambled) ----
// RequestMode (render thread vtable +0x1c8; exe+0x2a5b0e0 in Steam 6B05E3C7) stores width / height at +0x2d8 / +0x2dc and
// sets the pending flag +0x2d6; the per-frame update (vtable +0x2c8, exe+0x29fb280) compares the render device ([rt+0x30])
// with the size the settings ask for (device +0x274 / +0x278, used while +0x270 is set) and asks for that size itself,
// with the game's own refresh / fullscreen / output values - as FH4 did, so the settings size is what we change.
static const uint8_t kRtRequestMode[] = {
    0x80, 0xb9, 0xd6, 0x02, 0x00, 0x00, 0x00, 0x75, 0x45, 0x8b, 0x44, 0x24, 0x28, 0x89, 0x81, 0xe4, 0x02, 0x00, 0x00,
    0x8b, 0x44, 0x24, 0x30, 0x89, 0x81, 0xe8, 0x02, 0x00, 0x00, 0x0f, 0xb6, 0x44, 0x24, 0x38, 0x88, 0x81, 0xec, 0x02,
    0x00, 0x00, 0x0f, 0xb6, 0x44, 0x24, 0x40, 0x88, 0x81, 0xed, 0x02, 0x00, 0x00, 0x89, 0x91, 0xd8, 0x02, 0x00, 0x00,
    0x44, 0x89, 0x81, 0xdc, 0x02, 0x00, 0x00, 0x44, 0x89, 0x89, 0xe0, 0x02, 0x00, 0x00, 0xc6, 0x81, 0xd6, 0x02, 0x00,
    0x00, 0x01, 0xc3};
// the per-frame update's start: ... sub rsp,0x90 / mov rsi,[rcx+0x30] / mov rdi,rcx
static const uint8_t kRtUpdate[] = {0x48, 0x81, 0xec, 0x90, 0x00, 0x00, 0x00, 0x48, 0x8b, 0x71, 0x30, 0x48, 0x8b, 0xf9};
// FH6's anti-tamper ends the game a few seconds after any write to its image (12-04: a vtable slot hook did) - so nothing is
// patched: the vtables are only found, and the render thread object is found on the heap by its vtable.
static uintptr_t g_rtVt[2];
static bool g_rtFindDone;
void* volatile g_rtObj;      // FH6's render thread
static void InstallRenderSizeFind()
{
    if (g_rtFindDone) return;
    g_rtFindDone = true;
    HMODULE exe = GetModuleHandleW(nullptr);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(exe);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(exe) + dos->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    uintptr_t lo = uintptr_t(exe), hi = lo + nt->OptionalHeader.SizeOfImage;
    uintptr_t req = 0;
    int reqHits = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections; s++) {
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        auto* p = reinterpret_cast<const uint8_t*>(lo + sec[s].VirtualAddress);
        size_t n = sec[s].Misc.VirtualSize;
        for (size_t i = 0; i + sizeof(kRtRequestMode) <= n; i++)
            if (p[i] == 0x80 && p[i + 1] == 0xb9 && !memcmp(p + i, kRtRequestMode, sizeof(kRtRequestMode))) req = uintptr_t(p + i), reqHits++;
    }
    if (reqHits != 1) {
        Log("render size: the render thread's RequestMode not found (%d matches) - live render size off", reqHits);
        return;
    }
    int found = 0;
    for (int s = 0; s < nt->FileHeader.NumberOfSections && found < 2; s++) {
        if (sec[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) continue;
        if (!(sec[s].Characteristics & IMAGE_SCN_MEM_READ) || (sec[s].Characteristics & IMAGE_SCN_MEM_WRITE)) continue;
        auto* q = reinterpret_cast<uintptr_t*>(lo + sec[s].VirtualAddress);
        size_t n = sec[s].Misc.VirtualSize / 8;
        for (size_t i = 0x1c8 / 8; i + (0x2c8 - 0x1c8) / 8 < n && found < 2; i++) {
            if (q[i] != req) continue;
            uintptr_t* vt = q + i - 0x1c8 / 8;
            uintptr_t up = vt[0x2c8 / 8];
            if (up < lo || up + 0x40 > hi || memcmp(reinterpret_cast<const uint8_t*>(up) + 12, kRtUpdate, sizeof(kRtUpdate))) continue;
            g_rtVt[found++] = uintptr_t(vt);
            Log("render size: render thread vtable exe+0x%llX (RequestMode exe+0x%llX, update exe+0x%llX)",
                (unsigned long long)(uintptr_t(vt) - lo), (unsigned long long)(req - lo), (unsigned long long)(up - lo));
        }
    }
    if (!found) Log("render size: no render thread vtable found - live render size off");
}
static bool RtLooksRight(uintptr_t obj)
{
    __try {
        if (*reinterpret_cast<uintptr_t*>(obj) != g_rtVt[0] && (!g_rtVt[1] || *reinterpret_cast<uintptr_t*>(obj) != g_rtVt[1])) return false;
        auto* dev = *reinterpret_cast<uint8_t**>(obj + 0x30);
        if (uintptr_t(dev) < 0x10000 || (uintptr_t(dev) & 7)) return false;
        UINT w = *reinterpret_cast<UINT*>(dev + 0x274), h = *reinterpret_cast<UINT*>(dev + 0x278);
        return dev[0x270] <= 1 && w <= 16384 && h <= 16384;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
static void RtScanRegion(uintptr_t* q, size_t n, uintptr_t* hit, int* hits)
{
    __try {
        for (size_t i = 0; i + 0x80 < n; i++) {
            uintptr_t v = q[i];
            if (v != g_rtVt[0] && v != g_rtVt[1]) continue;
            if (!RtLooksRight(uintptr_t(q + i))) continue;
            if (!*hit) *hit = uintptr_t(q + i);
            (*hits)++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
// The render thread object: kept while it still has its vtable, else found again (heap scan, ~1 s).
static uint8_t* RtObject()
{
    InstallRenderSizeFind();
    if (!g_rtVt[0]) return nullptr;
    uintptr_t rt = uintptr_t(g_rtObj);
    if (rt && RtLooksRight(rt)) return reinterpret_cast<uint8_t*>(rt);
    ULONGLONG t0 = GetTickCount64();
    uintptr_t hit = 0;
    int hits = 0;
    MEMORY_BASIC_INFORMATION mbi;
    for (uintptr_t a = 0x10000000; a < 0x7FF000000000ull; a = (uintptr_t)mbi.BaseAddress + mbi.RegionSize) {
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.Type != MEM_PRIVATE) continue;
        RtScanRegion(static_cast<uintptr_t*>(mbi.BaseAddress), mbi.RegionSize / 8, &hit, &hits);
    }
    g_rtObj = reinterpret_cast<void*>(hit);
    if (hit) {
        auto* dev = *reinterpret_cast<uint8_t**>(hit + 0x30);
        Log("render size: render thread %p (%d found, %llu ms), device %p (settings size %s %ux%u)", (void*)hit, hits,
            GetTickCount64() - t0, (void*)dev, dev[0x270] ? "on" : "off", *reinterpret_cast<UINT*>(dev + 0x274), *reinterpret_cast<UINT*>(dev + 0x278));
    } else
        Log("render size: render thread object not found (%llu ms)", GetTickCount64() - t0);
    return reinterpret_cast<uint8_t*>(hit);
}
// Ask FH6 for a new render (swap chain) size: its own path, applied at its next frame.
bool DxRequestRenderSize(UINT w, UINT h)
{
    auto* rt = RtObject();
    if (!rt) {
        Log("render size: %ux%u asked for, but the game's render thread is not known", w, h);
        return false;
    }
    if (rt[0x2d6]) {
        Log("render size: a mode change is already pending - %ux%u not asked for", w, h);
        return false;
    }
    auto* dev = *reinterpret_cast<uint8_t**>(rt + 0x30);
    if (!dev) return false;
    UINT sw = *reinterpret_cast<UINT*>(dev + 0x274), sh = *reinterpret_cast<UINT*>(dev + 0x278);
    if (!dev[0x270]) {
        // (not seen yet: the game follows its window then) - turn the settings size on, the game's own setter does the same
        Log("render size: the game's settings size is off (window size used) - turned on for %ux%u", w, h);
    }
    Log("render size: asking the game for %ux%u (now %ux%u, settings size %ux%u)", w, h, g_rtW, g_rtH, sw, sh);
    *reinterpret_cast<volatile UINT64*>(dev + 0x274) = UINT64(w) | (UINT64(h) << 32);
    if (!dev[0x270]) dev[0x270] = 1;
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
    if (!g_scVt || !g_queueVt || g_dxLevel < 2) return false;
    bool ok = PatchVt(g_scVt, SLOT_PRESENT, (void*)&Hook_Present, &o_Present)
              && (g_dxLevel < 3 || PatchVt(g_scVt, SLOT_RESIZE, (void*)&Hook_Resize, &o_Resize))
              && (g_dxLevel < 4 || PatchVt(g_queueVt, SLOT_EXEC, (void*)&Hook_Exec, &o_Exec));
    Log("dx_level %d: Present%s%s %s (Present %p, ResizeBuffers %p, ExecuteCommandLists %p)", g_dxLevel,
        g_dxLevel >= 3 ? " + ResizeBuffers" : "", g_dxLevel >= 4 ? " + ExecuteCommandLists" : "",
        ok ? "installed" : "FAILED", (void*)o_Present, (void*)o_Resize, (void*)o_Exec);
    return ok;
}

bool InstallDxHooks()
{
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        g_dxLevel = int(GetPrivateProfileIntW(L"settings", L"dx_level", 4, ini));
        g_gpuMonitor = GetPrivateProfileIntW(L"settings", L"gpu_monitor", 1, ini) != 0;
        if (g_dxLevel <= 0) {
            Log("dx_level 0: no DX hooks");
            return false;
        }
    }
    // Refuse to run on top of ReShade's d3d12.dll proxy: both would wrap the same objects.
    wchar_t path[MAX_PATH];
    HMODULE d3d = GetModuleHandleW(L"d3d12.dll");
    if (d3d && GetModuleFileNameW(d3d, path, MAX_PATH) && !wcsstr(_wcslwr(path), L"\\system32\\")) {
        Log("d3d12.dll loaded from %ls (ReShade?) - DX hooks disabled", path);
        return false;
    }

    WNDCLASSW wc{};
    wc.lpfnWndProc = DummyProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"gh6vr_dummy";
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
    } else if (g_dxLevel < 2) {
        Log("dx_level %d: dummy objects created, nothing patched", g_dxLevel);
    } else {
        // Present / ResizeBuffers / ExecuteCommandLists are patched later (InstallDxHooksLate):
        // patched at launch they sat under the Steam overlay's hooks and recursed. Remember
        // the shared vtables; the device / command-list hooks below go in now, so they see the
        // game create its render targets and depth buffers at load time.
        g_scVt = *reinterpret_cast<void***>(sc);
        g_queueVt = *reinterpret_cast<void***>(queue);
        g_presentAtLaunch = g_scVt[SLOT_PRESENT];
        memcpy(g_presentBytes, g_presentAtLaunch, sizeof(g_presentBytes));
        {
            HMODULE own = nullptr;
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(g_presentAtLaunch), &own);
            bool inDxgi = own && own == GetModuleHandleW(L"dxgi.dll");
            const uint8_t* b = g_presentBytes;
            bool jump = b[0] == 0xE9 || (b[0] == 0xFF && b[1] == 0x25) || (b[0] == 0x48 && b[1] == 0xB8 && b[10] == 0xFF && b[11] == 0xE0);
            g_presentPreHooked = jump || !inDxgi;
            Log("Present at launch: %p (%s), bytes %02x %02x %02x %02x %02x %02x %02x %02x - %s", g_presentAtLaunch, inDxgi ? "dxgi.dll" : "NOT dxgi.dll",
                b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], g_presentPreHooked ? "already hooked by something else" : "untouched");
            // ReShade in VR: whose vtables we are about to patch (ReShade's wrappers or the system runtime's)
            auto owner = [](void* obj, char* out, size_t n) {
                HMODULE m = nullptr;
                void* fn = (*reinterpret_cast<void***>(obj))[3];
                wchar_t p[MAX_PATH] = L"?";
                if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(fn), &m))
                    GetModuleFileNameW(m, p, MAX_PATH);
                const wchar_t* s = wcsrchr(p, L'\\');
                sprintf_s(out, n, "%ls", s ? s + 1 : p);
            };
            char a[64], q[64], s[64];
            owner(dev, a, sizeof(a)), owner(queue, q, sizeof(q)), owner(sc, s, sizeof(s));
            Log("dummy objects belong to: device %s, queue %s, swapchain %s", a, q, s);
        }
        ok = true;
        // foveated rendering: render-target binds on command lists, RTV creation / copies on the device.
        // FH6: on unless dx_extras=0 in the ini. Early on, with them FH6 crashed at boot (exe+0x53B0748, 2026-09-30).
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        bool extras = GetPrivateProfileIntW(L"settings", L"dx_extras", 1, ini) != 0;
        bool vrs = extras && SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) &&
                   SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                    IID_PPV_ARGS(&list))) &&
                   PatchSlot(dev, SLOT_CREATERTV, (void*)&Hook_CreateRTV, &o_CreateRTV) &&
                   PatchSlot(dev, SLOT_COPYDESCSIMPLE, (void*)&Hook_CopyDescSimple, &o_CopyDescSimple) &&
                   PatchSlot(list, SLOT_OMSETRT, (void*)&Hook_OMSetRT, &o_OMSetRT);
        if (!vrs) o_OMSetRT = nullptr;
        g_census = GetPrivateProfileIntW(L"settings", L"history_census", 0, ini) != 0;
        bool descWant = GetPrivateProfileIntW(L"settings", L"history_diag", 0, ini) == 3;
        if (g_census || descWant) Log("census/desc: UAV hook %s", PatchSlot(dev, SLOT_CREATEUAV, (void*)&Hook_CreateUAV, &o_CreateUAV) ? "on" : "FAILED");
        if (descWant) {
            g_descOn = PatchSlot(dev, SLOT_CREATEHEAP, (void*)&Hook_CreateHeap, &o_CreateHeap) &&
                       PatchSlot(dev, SLOT_CREATESRV, (void*)&Hook_CreateSRV, &o_CreateSRV) &&
                       PatchSlot(dev, SLOT_CREATECBV, (void*)&Hook_CreateCBV, &o_CreateCBV) &&
                       PatchSlot(dev, SLOT_COPYDESC, (void*)&Hook_CopyDesc, &o_CopyDesc) &&
                       PatchSlot(list, SLOT_SETCTABLE, (void*)&Hook_SetCTable, &o_SetCTable) &&
                       PatchSlot(list, SLOT_DISPATCH, (void*)&Hook_Dispatch, &o_Dispatch) &&
                       PatchSlot(list, SLOT_SETHEAPS, (void*)&Hook_SetHeaps, &o_SetHeaps) &&
                       PatchSlot(list, SLOT_SETC32, (void*)&Hook_SetC32, &o_SetC32) &&
                       PatchSlot(list, SLOT_SETC32S, (void*)&Hook_SetC32s, &o_SetC32s) &&
                       PatchSlot(list, SLOT_SETG32S, (void*)&Hook_SetG32s, &o_SetG32s) &&
                       PatchSlot(list, SLOT_EXECIND, (void*)&Hook_ExecInd, &o_ExecInd) &&
                       PatchSlot(list, SLOT_BEGINEV, (void*)&Hook_BeginEv, &o_BeginEv) &&
                       PatchSlot(list, SLOT_SETMARKER, (void*)&Hook_SetMarker, &o_SetMarker) &&
                       PatchSlot(list, SLOT_ENDEV, (void*)&Hook_EndEv, &o_EndEv);
            Log("desc: descriptor tracking hooks %s (history_diag=3)", g_descOn ? "on" : "FAILED");
            if (g_descOn) {
                // any resource gives the shared ID3D12Resource vtable
                D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, bd.Width = 65536, bd.Height = 1, bd.DepthOrArraySize = 1, bd.MipLevels = 1;
                bd.SampleDesc.Count = 1, bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ID3D12Resource* tmp = nullptr;
                bool r3 = SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&tmp))) &&
                          PatchSlot(tmp, SLOT_RESMAP, (void*)&Hook_ResMap, &o_ResMap) &&
                          PatchSlot(dev, SLOT_CREATESIG, (void*)&Hook_CreateSig, &o_CreateSig) &&
                          PatchSlot(list, SLOT_SETCCBV, (void*)&Hook_SetCCbv, &o_SetCCbv) &&
                          PatchSlot(list, SLOT_SETGCBV, (void*)&Hook_SetGCbv, &o_SetGCbv) &&
                          PatchSlot(list, SLOT_SETCSRV, (void*)&Hook_SetCSrv, &o_SetCSrv) &&
                          PatchSlot(list, SLOT_SETGSRV, (void*)&Hook_SetGSrv, &o_SetGSrv) &&
                          PatchSlot(list, SLOT_SETCUAV, (void*)&Hook_SetCUav, &o_SetCUav) &&
                          PatchSlot(list, SLOT_SETGUAV, (void*)&Hook_SetGUav, &o_SetGUav) &&
                          PatchSlot(list, SLOT_SETGTABLE, (void*)&Hook_SetGTable, &o_SetGTable) &&
                          PatchSlot(list, SLOT_COPYBUF, (void*)&Hook_CopyBuf, &o_CopyBuf) &&
                          PatchSlot(list, SLOT_COPYTEX, (void*)&Hook_DescCopyTex, &o_DescCopyTex) &&
                          PatchSlot(list, SLOT_COPYRES, (void*)&Hook_DescCopyRes, &o_DescCopyRes);
                if (tmp) tmp->Release();
                Log("desc: signature / Map / constant-buffer hooks %s", r3 ? "on" : "FAILED");
            }
        }
        Log("VRS hooks %s", vrs ? "installed" : extras ? "FAILED" : "off (dx_extras=0)");
        bool cap = vrs && PatchSlot(dev, SLOT_CREATEDSV, (void*)&Hook_CreateDSV, &o_CreateDSV) &&
                   PatchSlot(list, SLOT_CLEARDSV, (void*)&Hook_ClearDSV, &o_ClearDSV) &&
                   PatchSlot(list, SLOT_CLEARRTV, (void*)&Hook_ClearRTV, &o_ClearRTV) &&
                   PatchSlot(list, SLOT_RESOLVE, (void*)&Hook_Resolve, &o_Resolve) &&
                   PatchSlot(list, SLOT_BARRIER, (void*)&Hook_Barrier, &o_Barrier) &&
                   PatchSlot(list, SLOT_LIST_RESET, (void*)&Hook_ListReset, &o_ListReset);
        if (cap && !PatchSlot(list, SLOT_LIST_CLOSE, (void*)&Hook_ListClose, &o_ListClose)) o_ListClose = nullptr;
        if (cap && o_Barrier) CeInstall(dev, list);   // per-car exposure (ghcarexpo.inc)
        if (o_ListClose) {   // the game's open lists are tracked from now on (VR start hold, OpenXR Toolkit)
            HMODULE exe = GetModuleHandleW(nullptr);
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(exe) + reinterpret_cast<IMAGE_DOS_HEADER*>(exe)->e_lfanew);
            g_xrHoldHi = uintptr_t(exe) + nt->OptionalHeader.SizeOfImage;
            g_xrHoldLo = uintptr_t(exe);
            g_xrHoldTrack = true;
        }
        if (!cap) o_ClearDSV = nullptr;   // disables captures
        Log("frame capture hooks %s", cap ? "installed" : extras ? "FAILED" : "off (dx_extras=0)");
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
        if (cap) {   // HUD layer: viewport / scissor of the UI list
            bool vs = PatchSlot(list, SLOT_RSVIEWPORTS, (void*)&Hook_RSViewports, &o_RSViewports) &&
                      PatchSlot(list, SLOT_RSSCISSORS, (void*)&Hook_RSScissors, &o_RSScissors);
            Log("viewport / scissor hooks %s", vs ? "installed" : "FAILED");
        }
        if (cap) {   // Enhanced Barriers (FH6): only if this runtime's lists are ID3D12GraphicsCommandList7
            ID3D12GraphicsCommandList7* l7 = nullptr;
            bool eb = SUCCEEDED(list->QueryInterface(IID_PPV_ARGS(&l7))) && l7 &&
                      PatchSlot(l7, SLOT_BARRIER7, (void*)&Hook_Barrier7, &o_Barrier7);
            if (l7) l7->Release();
            Log("enhanced barrier hook %s", eb ? "installed" : "not available");
        }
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
long long TotalPresents() { return g_totalPresents; }

void DxCarExpoEarly() { CeEarlyInstall(); }   // camhook's worker, before the game's device
bool DxDepthClamp() { return g_dcOn; }            // camhook: the near plane can stay the game's own

void ReportDx()
{
    MipBiasReport();
    CeReport();
    {
        // other_cars / tag_layer: re-read here, so they can be changed while the game runs
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        LONG oc = GetPrivateProfileIntW(L"settings", L"other_cars", 1, ini) != 0;
        if (oc != g_ocOn) Log("other cars' motion vectors: %s (other_cars)", oc ? "on" : "off");
        g_ocOn = oc;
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
        ULONGLONG now = GetTickCount64();
        bool DxMenuOpen();
        Log("menu detector: 1/32 blur binds/frame now %ld, max %ld in 5s (menu at 6+) | HUD targets last seen %llu ms ago | "
            "menu %d", g_blurLast, InterlockedExchange(&g_blurMax, 0), g_hudSquareMs ? now - g_hudSquareMs : 0ull,
            int(DxMenuOpen()));
    }
    if (ReflFixOn()) {   // (2026-12-16: whether it runs in every view - GrayHorizon's garage floor reflections)
        Log("reflection fix (5s): pyramid built %ld, armed %ld, cleared %ld (flat %ld, an arming lost %ld)",
            InterlockedExchange(&g_rfBuilds, 0), InterlockedExchange(&g_rfArms, 0), InterlockedExchange(&g_rfRuns, 0),
            InterlockedExchange(&g_rfFlat, 0), InterlockedExchange(&g_rfLost, 0));
    }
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
    if (g_uiOn && (g_dlssOn || g_uiReady))
        Log("hud layer (5s): %s, UI lists redirected %ld (no slot %ld), composites from the layer %ld, viewport hook calls %ld (lists patched %ld), frame wipes %ld, world-UI binds left in the frame %ld", g_uiReady ? "ready" : "not ready",
            InterlockedExchange(&g_uiRedirs, 0), InterlockedExchange(&g_uiNoSlot, 0), InterlockedExchange(&g_uiComposites, 0),
            InterlockedExchange(&g_uiVpCalls, 0), g_uiVtPatched, InterlockedExchange(&g_uiTmClears, 0),
            InterlockedExchange(&g_uiWorldBinds, 0));
    {
        LONG k[10];
        for (int i = 0; i < 10; i++) k[i] = InterlockedExchange(&g_uiSkip[i], 0);
        Log("hud layer (5s): back-buffer binds kept in the frame: tone-map list %ld | xr off %ld, layer not live %ld, no eye %ld, menu %ld, no camera update %ld, changed %ld | depth %ld, no slot %ld, world fov %ld | swapchain-buffer binds %ld",
            k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9], InterlockedExchange(&g_scBinds, 0));
    }
    if (g_dlssOn)
        Log("dlss chain (5s): back-buffer lists %ld (no slot %ld) | batch splits %ld, depth snapshots %ld | pre-HUD calls %ld "
            "(no list %ld, layout skips %ld) | plain because: no pre-HUD %ld, no depth %ld, no camera %ld, NGX %ld",
            InterlockedExchange(&g_dcBind, 0), InterlockedExchange(&g_dcNoSlot, 0), InterlockedExchange(&g_dcSplit, 0),
            InterlockedExchange(&g_dcDepth, 0), InterlockedExchange(&g_dcPreCall, 0), InterlockedExchange(&g_dcPreNoList, 0),
            InterlockedExchange(&g_dl.preHudSkips, 0), InterlockedExchange(&g_dcNoPre, 0), InterlockedExchange(&g_dcNoDepth, 0),
            InterlockedExchange(&g_dcNoCam, 0), InterlockedExchange(&g_dcNoNgx, 0));
    HistDiagReport();
    DescCountReport();
    HistSwapReport();
    if (g_taaOn)
        Log("taa: %ld runs/5s (%ld skipped: no depth copy, %ld candidates not drawn alone), %ld history resets, %ld skipped, %ld relabelled (resolve-time frame was wrong), %ld other-car passes",
            InterlockedExchange(&g_taaRuns, 0), InterlockedExchange(&g_taaNoCopy, 0), InterlockedExchange(&g_taaBindReject, 0),
            InterlockedExchange(&g_taaResets, 0),
            InterlockedExchange(&g_taaSkips, 0), InterlockedExchange(&g_taaRelabel, 0), InterlockedExchange(&g_taaOcPasses, 0));
    if (g_vrsOk) {   // only while foveated rendering is binding anything
        LONG bl = InterlockedExchange(&g_vrsBinds[0], 0), br = InterlockedExchange(&g_vrsBinds[1], 0);
        LONG full = InterlockedExchange(&g_vrsFull, 0), unk = InterlockedExchange(&g_vrsUnknown, 0);
        LONG ok = InterlockedExchange(&g_vrsEyeOk, 0), wrong = InterlockedExchange(&g_vrsEyeWrong, 0);
        if (bl || br) {
            size_t n;
            AcquireSRWLockShared(&g_rtvLock);
            n = g_rtv.size();
            ReleaseSRWLockShared(&g_rtvLock);
            Log("vrs: %s; foveated binds L %ld R %ld (of %ld full-res binds), unknown RTV binds %ld, eye check %ld ok / %ld WRONG, %zu RTVs known",
                g_vrsStatus, bl, br, full, unk, ok, wrong, n);
        }
    }
}

const char* VrsStatusText() { return g_vrsStatus; }
bool TaaEnabled() { return g_taaOn && !g_taa.failed; }
void TaaSetSharpness(float v) { g_taaSharp = v < 0.f ? 0.f : (v > 2.f ? 2.f : v); }
float TaaSharpness() { return g_taaSharp; }
void TaaSet(bool on, float feedback)
{
    if (feedback > 0.5f && feedback < 0.99f) g_taaFeedback = feedback;
    g_taaOn = on;
    g_taa.latest[0] = g_taa.latest[1] = -1;   // fresh history
}
const char* TaaStatusText()
{
    if (g_taa.failed) return "FAILED (see gh6vr.log)";
    static char buf[300];
    sprintf_s(buf, "%s | 5s: scene passes %ld, no-depth %ld, dst-mismatch %ld (render %ux%u), no-eye %ld, registered %ld, "
              "found in batch %ld, taken %ld, ran %ld, jobs %ld | FH6 anchor: pairs %ld (other passes %ld), cancelled %ld",
              g_taaOn ? "ON" : "off", InterlockedExchange(&g_tcResolve, 0), InterlockedExchange(&g_tcNoDepth, 0),
              InterlockedExchange(&g_tcDst, 0), g_rtW, g_rtH, InterlockedExchange(&g_tcNoEye, 0),
              InterlockedExchange(&g_tcReg, 0), InterlockedExchange(&g_tcHere, 0), InterlockedExchange(&g_tcTake, 0),
              InterlockedExchange(&g_tcPeek, 0), g_taaJobCount, InterlockedExchange(&g_tc7Pair, 0), InterlockedExchange(&g_tc7Other, 0),
              InterlockedExchange(&g_tc7Cancel, 0));
    return buf;
}
bool VrsSupported() { return g_vrsOk;
}

void DxRequestCapture()
{
    g_capRequest = true;
    g_uiLogLeft = 160;   // and another batch of UI list events
    XrRequestHudDump();
}
bool DxMenuOpen()
{
    ULONGLONG now = GetTickCount64();
    // open: blur without the HUD. It closes only after that has been gone 250 ms (a 13 ms
    // close/reopen between menu screens was seen 2026-10-02); the HUD coming back closes it at once.
    static bool open;
    static ULONGLONG lastRaw;
    bool hudGone = now - g_hudSquareMs >= 300;
    bool raw = now - g_menuBlurMs < 300 && hudGone;
    if (raw) lastRaw = now;
    open = raw || (open && hudGone && now - lastRaw < 250);
    return open;
}

// camhook's UI projection hook: marks where the HUD starts in a frame capture.
void DxMarkUi(float aspect, float fovDeg)
{
    t_uiFov = fovDeg;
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

void DxSetHeadsetSize(unsigned ow, unsigned oh) { DxSetHeadsetSizeNs(ow, oh); }   // (live headset image size)
int DxUpscaleMode() { return g_dl.mode; }
bool DxUpscaleOutput(unsigned* w, unsigned* h)
{
    if (!g_dl.mode) return false;
    *w = g_dl.ow;
    *h = g_dl.oh;
    return true;
}

int DxGpuNow() { return int(g_gpuNow); }
bool DlssActive() { return g_dlssOn && !g_dl.failed; }
void DxSetReflFix(bool on)
{
    if (on != g_reflFix) Log("reflection fix: %s (reflection_fix)", on ? "on" : "off");
    g_reflFix = on;
}
void DxSetHistExtra(int x)
{
    if (x != g_histExtra) Log("hist swap: extras %d (hist_extra; 1 = colour pyramid, 2 = depth pyramid, 3 = both)", x);
    g_histExtra = x;
}
void DxSetHistSwap(int g)
{
    if (g != g_histSwap) Log("hist swap: %d (hist_swap; 0 = off, 1 = scene copy, 2 = colour pyramid, 3 = depth pyramid, 4 = scene copy at the next frame's start, 5 = at the frame boundary)", g);
    g_histSwap = g;
}
void DxSetHistDiag(int mode) { g_histMode = mode; HistDiagSet(mode == 1); }
void DxSetDescShot(int n)   // desc_shot in the ini: each change to a new non-zero value logs two frames (history_diag=3)
{
    static int last;
    if (n == last) return;
    last = n;
    if (!n) return;
    g_dLines = 0;
    g_hotDrawLines = 0;
    g_hotSceneLines = 0;
    AcquireSRWLockExclusive(&g_dLock);
    g_hotScenePso.clear();
    ReleaseSRWLockExclusive(&g_dLock);
    g_dStart = -1;
    g_dArmed = true;
    Log("desc: shot %d armed - two frames are logged about 30 frames from now", n);
}
// gh6vr.ini upscale_sharpness: sharpening of the upscaled image, 0..2. Below 0 = auto: none with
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
// Live render scale (FH4 port, 2026-12-04): the scale the game now renders at - the status line and DLSS's quality hint
// for the features made from now on.
void DxSetUpscaleScale(float scale)
{
    if (!g_dl.mode) return;
    g_dl.scale = scale;
    sprintf_s(g_dl.status, "%s %.0f%% -> %ux%u", UpName(), scale * 100.f, g_dl.ow, g_dl.oh);
}
// ---- live upscaler / DLSS preset (the in-headset menu, FH4 port 2026-12-04) ----
// DLSS and FSR take the same inputs and write the same output, so either can take over while VR runs: the old one's
// features / contexts go, the new one is made at its next frame (a short hitch). Asked from the menu, applied by xrhook at
// the start of a present once every list it sent has finished. A preset this nvngx_dlss.dll refuses falls back to auto.
// Off, and on from off, live too (from FH4, 2026-12-04): off keeps the headset images and scales the game's picture to
// them until Apply makes it render their size; on from off starts at the size it renders now.
static volatile LONG g_upPend;
static int g_upPendMode = -1, g_upPendPreset = -100;
static float g_upPendJit = 1.f, g_upPendMv = 1.f;
// g_upPresetTry (above): the preset was set live: a refused one falls back to auto
void DxRequestUpscaler(int mode, int preset, float jitSign, float mvSign)
{
    g_upPendMode = mode, g_upPendPreset = preset, g_upPendJit = jitSign, g_upPendMv = mvSign;
    InterlockedExchange(&g_upPend, 1);
}
bool DxUpscalerPending() { return g_upPend != 0; }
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
bool DxHudLayerLive() { return g_uiOn && g_uiReady; }
int DxHudLayerAlpha() { return g_uiAlpha; }
// xrhook, once its session is up and nothing is upscaled: the layer at the game's own size
void DxHudLayerNative(ID3D12Device* dev, unsigned w, unsigned h, int fmt)
{
    if (g_dlssOn || !dev || !w || !h) return;
    UiLayerCreate(dev, w, h, w, h, DXGI_FORMAT(fmt));
}
void DxHudLayerErase(ID3D12GraphicsCommandList* l, const struct tagRECT* rects, unsigned n)
{
    if (!g_uiReady || !g_uiLayer || !n) return;
    const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
    l->ClearRenderTargetView(g_uiRtv, zero, n, rects);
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
void DxSetHudLayer(bool on, int alphaMode)
{
    g_uiOn = on;
    g_uiAlpha = alphaMode < 0 ? 0 : alphaMode > 2 ? 2 : alphaMode;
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
// afr_warp at half rate (spike 2026-11-15): the upscaled eye picture BEFORE the name tags and the HUD go over it, kept
// for the warp - the world is moved by its depth, the tags with their cars, and the HUD is not moved at all.
volatile bool g_wlWant;
ID3D12Resource* g_wlWorld;     // headset size, COPY_SOURCE between uses
UINT g_wlW, g_wlH;
bool g_wlValid, g_wlHud;       // the last DxUpscaleRecord: world-only picture made / the flat HUD layer went over the eye picture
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
    g_wlValid = false;
    ID3D12Device* dev = nullptr;
    if (FAILED(l->GetDevice(IID_PPV_ARGS(&dev)))) return;
    D3D12_RESOURCE_DESC bd = bb->GetDesc();
    DXGI_FORMAT fmt = bd.Format;
    UINT lw = UINT(bd.Width), lh = bd.Height;
    if (d.mode == 0 && !d.ow) {
        // no upscaler (2026-11-16): xrhook sends a frame here only for its name tags (they are in the tag layer, kept
        // out of the game's frame, and were never laid back on - no tags at all without DLSS / FSR, GrayHorizon). The
        // output is the eye picture's size.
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
    // The flat HUD of this frame is in the HUD layer: the finished frame has no HUD to keep out of
    // the upscaler, so it is the input (FH5, 2026-10-06: the snapshot before the HUD was another view
    // for one frame now and then - a doubled, brighter eye image when the difference was added back).
    // OFF in FH6 (2026-10-07): other players' name tags smeared through DLSS, and FH6 never showed FH5's flicker.
    // This frame's name tags are in the tag layer: the finished frame holds no UI at all and is the upscaler's input.
    bool wuFresh = g_wuLayer && g_wuOn && g_wuExecAt == g_totalPresents - 1;
    bool finIn = wuFresh;
    ID3D12Resource* colIn = finIn ? d.finalLow : d.preHud;
    if (finIn) havePre = true;
    // (forzavista, g_outsideCam 3: FH4 went without upscaling or TAA for its white box; FH6's Forzavista has real scenes -
    // upscaled as usual, GrayHorizon 2026-12-09, with the whole picture as world motion: no car box, the car is parked)
    bool useDlss = d.mode != 0 && havePre && g_taa.depth && (e.camValid & 3) == 3 &&
                   (d.mode == 2 ? FsrInit() : DlssInitNgx(dev));   // "DLSS" below = either upscaler
    // The game's picture bigger than the headset image (the game kept its own size, GitHub issues #25 and #23): neither
    // upscaler can scale down (DLSS create fails 0xbad00005, FSR gave a black world) - plain scaling, said once.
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
    if (!useDlss && d.mode != 0) {   // which input was missing (bring-up counters)
        if (!havePre) InterlockedIncrement(&g_dcNoPre);
        else if (!g_taa.depth) InterlockedIncrement(&g_dcNoDepth);
        else if ((e.camValid & 3) != 3) InterlockedIncrement(&g_dcNoCam);
        else InterlockedIncrement(&g_dcNoNgx);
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
            int v0 = DxVramMB(), nf = 0;
            for (auto*& f : d.feat)
                if (f) NVSDK_NGX_D3D12_ReleaseFeature(f), f = nullptr, nf++;
            d.featW = lw, d.featH = lh;
            static int said;   // (12-04 diag: what is left after many headset size changes)
            if (nf && said++ < 400) Log("dlss: %d feature(s) released - VRAM %d -> %d MB", nf, v0, DxVramMB());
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
        if (valid && ViewMapChanged(e, pv)) valid = false, ViewMapReset(eye, d.mode == 2 ? "fsr" : "dlss");
        if (!valid) InterlockedIncrement(&d.resets);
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
    // hud_layer: FH6's UI was drawn into our headset-size texture this frame (see Hook_OMSetRT)
    // (3D menu screen: the HUD layer is shown on its own screen, not laid over the eye picture - FH6 showed the menu twice,
    // GrayHorizon 2026-12-09)
    bool uiFresh = g_uiReady && g_uiLayer && g_uiExecAt == g_totalPresents - 1 && !XrHudQuadOn();
    if (useDlss) TaaBarrier(l, d.outDlss, kUav, kSrv);
    if (uiFresh) {
        TaaBarrier(l, g_uiLayer, D3D12_RESOURCE_STATE_RENDER_TARGET, kSrv);
        InterlockedIncrement(&g_uiComposites);
    }
    // hud_layer: the layer holds the flat HUD as the game laid it out, the same for both eyes (so
    // the panels can cut any element from it, also those the per-eye shift pushes off one eye's
    // image). The shift that puts it at hud_depth is applied here, in whole pixels (sharp).
    float layerShift = 0.f;
    {
        float sb = e.hudDepthB;
        if (g_perEye && g_hudMode != 0) sb += e.hudB * g_hudShift;
        layerShift = floorf(sb * 0.5f * float(d.ow) + 0.5f);
    }
    // pass 1: DLSS image + whatever UI is in the game frame (with hud_layer: the world-space UI);
    // without DLSS the scaled game image, the layer laid over it in the same pass
    k = {};
    k.sz[0] = float(d.ow), k.sz[1] = float(d.oh), k.sz[2] = 1.f / float(d.ow), k.sz[3] = 1.f / float(d.oh);
    k.misc[0] = useDlss ? 0.f : 1.f;
    k.T[0] = useDlss && d.mode == 1 ? UpSharpness() : 0.f;   // FSR sharpens by itself
    // pass 1 lays the flat HUD over a plain frame only when there are no tags: with tags it goes on last (pass 3), over them
    k.misc[1] = !useDlss && uiFresh && !wuFresh ? 2.f : 0.f;
    k.misc[2] = float(g_uiAlpha);
    k.misc[3] = layerShift;
    // The warp's layers (half rate): pass 1 makes the world alone, which is kept; the tags go over it in a pass of their
    // own. With or without an upscaler (2026-11-16: without one the game's frame holds no tags either).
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
        InterlockedIncrement(&g_wuUsed);
        if (useDlss) k.misc[1] = layered ? 4.f : 3.f;   // pass 1 lays the tag layer over the upscaled image
    }
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(g_taa.rs);
    l->SetPipelineState(d.psoHUD);
    l->SetComputeRoot32BitConstants(0, 32, &k, 0);
    l->SetComputeRootDescriptorTable(
        1, DlssTable(dev, !useDlss ? (uiFresh && !wuFresh ? g_uiLayer : nullptr) : wuFresh ? g_wuLayer : colIn, fmt,
                     useDlss ? d.outDlss : nullptr, fmt, d.finalLow, fmt, d.outFinal, fmt));
    l->Dispatch((d.ow + 7) / 8, (d.oh + 7) / 8, 1);
    // outDlss carries the result so far into the next pass (its state followed here)
    D3D12_RESOURCE_STATES odState = useDlss ? kSrv : kUav;
    auto carry = [&](bool keepWorld) {
        TaaBarrier(l, d.outFinal, kUav, D3D12_RESOURCE_STATE_COPY_SOURCE);
        TaaBarrier(l, d.outDlss, odState, D3D12_RESOURCE_STATE_COPY_DEST);
        l->CopyResource(d.outDlss, d.outFinal);
        if (keepWorld) {
            TaaBarrier(l, g_wlWorld, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(g_wlWorld, d.outFinal);
            TaaBarrier(l, g_wlWorld, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
        }
        TaaBarrier(l, d.outDlss, D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
        TaaBarrier(l, d.outFinal, D3D12_RESOURCE_STATE_COPY_SOURCE, kUav);
        odState = kSrv;
    };
    if (layered || (!useDlss && wuFresh)) {
        // pass 2: the tags over the world (pass 1's result: sharpened if upscaled; kept for the warp when layered)
        carry(layered);
        float m0 = k.misc[0], m1 = k.misc[1], t0 = k.T[0];
        k.misc[0] = 0.f;
        k.misc[1] = 3.f;
        k.T[0] = 0.f;   // already sharpened
        l->SetComputeRoot32BitConstants(0, 32, &k, 0);
        l->SetComputeRootDescriptorTable(1, DlssTable(dev, g_wuLayer, fmt, d.outDlss, fmt, d.finalLow, fmt, d.outFinal, fmt));
        l->Dispatch((d.ow + 7) / 8, (d.oh + 7) / 8, 1);
        k.misc[0] = m0, k.misc[1] = m1, k.T[0] = t0;
        if (layered) {
            g_wlValid = true;
            g_wlHud = uiFresh;
        }
    }
    if (wuFresh) TaaBarrier(l, g_wuLayer, kSrv, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (uiFresh && (useDlss || wuFresh)) {
        // pass 3: the flat HUD from the layer over that
        carry(false);
        k.misc[0] = 0.f;   // (a plain frame too: the result so far, not the game's frame again)
        k.misc[1] = 2.f;
        k.T[0] = 0.f;   // already sharpened in pass 1
        l->SetComputeRoot32BitConstants(0, 32, &k, 0);
        l->SetComputeRootDescriptorTable(1, DlssTable(dev, g_uiLayer, fmt, d.outDlss, fmt, d.finalLow, fmt, d.outFinal, fmt));
        l->Dispatch((d.ow + 7) / 8, (d.oh + 7) / 8, 1);
    }
    if (uiFresh) TaaBarrier(l, g_uiLayer, kSrv, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (odState != kUav) TaaBarrier(l, d.outDlss, odState, kUav);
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
