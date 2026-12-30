// ghgputemp.inc - GPU temperature for the performance summary (2026-12-22, a player asked). Same file in all four mods,
// included by dxhook.cpp inside its namespace, after the NVML part.
// Source: the Windows display driver interface (D3DKMTQueryAdapterInfo, ADAPTERPERFDATA - what Task Manager shows), asked
// for the card the game runs on, so NVIDIA, AMD and Intel alike. A card or driver without it: NVML where that is loaded,
// otherwise no temperature line. The structs are written out here: d3dkmthk.h wants the driver kit's types.
struct GtOpen { LUID luid; UINT adapter; };                               // D3DKMT_OPENADAPTERFROMLUID
struct GtClose { UINT adapter; };                                         // D3DKMT_CLOSEADAPTER
struct GtQuery { UINT adapter; int type; void* data; UINT size; };        // D3DKMT_QUERYADAPTERINFO
struct GtPerf {                                                           // D3DKMT_ADAPTER_PERFDATA
    UINT32 physical;
    alignas(8) ULONGLONG memFreq, memFreqMax, memFreqMaxOC, memBandwidth, pcieBandwidth;
    ULONG fanRpm, power, temperature;                                     // temperature in 0.1 C
    UCHAR powerOverride;
};
static_assert(sizeof(GtPerf) == 64 && sizeof(GtQuery) == 24 && sizeof(GtOpen) == 12, "D3DKMT layout");
using GtOpenFn = LONG(APIENTRY*)(GtOpen*);
using GtQueryFn = LONG(APIENTRY*)(const GtQuery*);
using GtCloseFn = LONG(APIENTRY*)(const GtClose*);
using GtNvmlFn = int(__cdecl*)(void*, int, unsigned*);
GtQueryFn g_gtQuery;       // set = the Windows query answers for this card
GtNvmlFn g_gtNvml;         // set = NVML stands in
UINT g_gtAdapter;
bool g_gtTried;
ULONGLONG g_gtLast;
double g_gtSum;            // since the last DxPerfTempTake (Present thread only, as the GPU load)
LONG g_gtN;
float g_gtMax;

float GpuTempRead()        // C; 0 = no reading
{
    if (g_gtQuery) {
        GtPerf p{};
        GtQuery q{g_gtAdapter, 62 /* KMTQAITYPE_ADAPTERPERFDATA */, &p, sizeof p};
        if (g_gtQuery(&q) == 0) return float(p.temperature) * 0.1f;
        return 0.f;
    }
    unsigned t = 0;
    if (g_gtNvml && g_gtNvml(g_nvmlDev, 0 /* NVML_TEMPERATURE_GPU */, &t) == 0) return float(t);
    return 0.f;
}

bool GpuTempOk(float t) { return t > 1.f && t < 150.f; }

// from GpuUtilSample (Present thread), after NVML was set up; once a second
void GpuTempSample(ID3D12CommandQueue* queue)
{
    ULONGLONG now = GetTickCount64();
    if (now - g_gtLast < 1000) return;
    g_gtLast = now;
    if (!g_gtTried) {
        ID3D12Device* dev = nullptr;
        if (!queue || FAILED(queue->GetDevice(IID_PPV_ARGS(&dev)))) return;   // (not yet: next second)
        g_gtTried = true;
        GtOpen o{dev->GetAdapterLuid(), 0};
        dev->Release();
        HMODULE gdi = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto open = gdi ? reinterpret_cast<GtOpenFn>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromLuid")) : nullptr;
        auto query = gdi ? reinterpret_cast<GtQueryFn>(GetProcAddress(gdi, "D3DKMTQueryAdapterInfo")) : nullptr;
        auto close = gdi ? reinterpret_cast<GtCloseFn>(GetProcAddress(gdi, "D3DKMTCloseAdapter")) : nullptr;
        if (open && query && open(&o) == 0) {
            g_gtAdapter = o.adapter;
            g_gtQuery = query;
            if (!GpuTempOk(GpuTempRead())) {
                g_gtQuery = nullptr;
                GtClose c{o.adapter};
                if (close) close(&c);
            }
        }
        if (!g_gtQuery && g_nvmlUtil) {
            if (HMODULE m = GetModuleHandleW(L"nvml.dll"))
                g_gtNvml = reinterpret_cast<GtNvmlFn>(GetProcAddress(m, "nvmlDeviceGetTemperature"));
        }
        float t = GpuTempRead();
        if (GpuTempOk(t)) Log("perf: GPU temperature from %s (%.0f C now)", g_gtQuery ? "Windows" : "NVML", t);
        else Log("perf: no GPU temperature from this card - left out of the summary");
    }
    float t = GpuTempRead();
    if (!GpuTempOk(t)) return;
    g_gtSum += t;
    g_gtN++;
    if (t > g_gtMax) g_gtMax = t;
}
