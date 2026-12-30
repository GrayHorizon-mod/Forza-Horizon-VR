// ghcarexpo.inc - per-car exposure for FH5 and FH6: the game's own exposure, times 2^(this car's stops).
// 2026-11-16 (FH5), 11-17 (FH6). Included by dxhook.cpp inside its namespace, after PatchSlot and o_Barrier.
// The same file in FH5VR/vr and FH6VR/vr. FH6 defines before the include:
//   GH_CE_ENHANCED      the game moves the texture with Enhanced Barriers (dxhook's EBarrier / o_Barrier7,
//                       HookPost_Barrier7 -> CeBarrier7); our copies then go between Enhanced Barriers, never legacy states
//   GH_CE_OWN_COPYDESC  CopyDescriptors hooked here (FH6's own hook on it is not always in)
// FH6 checked 11-17 (dxc -dumpbin): the same pass (previous brightness from its own raw buffer, texel 0 brightness,
// texel 1 exposure = exp(key - log lum - 2.474), texels 2-6 more) and the FinalCombine VS loads texel (1,0).
//
// FH5's exposure pass (ImageProcessor_CalculateLuminanceFromHistogram, a compute shader) writes a small float texture,
// txLum: texel 0 the adapted brightness, texel 1 the EXPOSURE the tone map reads (2026-11-06 port, parked in
// old-expo-1106). The pass takes last frame's brightness from a buffer of its own, not from txLum, so writing texel 1
// does not feed back into the game's adaptation. After each pass, on the same command list:
//   1. texels 0-1 are copied into a readback ring (per texture: one per eye is possible, never mixed),
//   2. texel 1 is overwritten with the game's exposure from a few passes back (CPU side, from the ring) times 2^stops.
// The game's own value keeps adapting underneath; a few frames of lag on a slow-moving value. Nothing is written while
// the car's value is 0 (the game's own picture, untouched).
//
// Finding the texture (from the old port): UAVs of tiny float textures (CreateUnorderedAccessView) are followed through
// descriptor copies into shader-visible heaps; the pass's SetComputeRootDescriptorTable names which one this list uses.
// Fallback: the only one known. The pass's end: the next transition barrier on that texture, the next PSO, or Close.

#ifndef GH_CE_MINW
#define GH_CE_MINW 6   // FH5: the pass stores texels 0-5 (its 1-texel second output is not it)
#endif
#ifndef GH_CE_TEXEL
#define GH_CE_TEXEL 1  // FH5: the tone map reads the exposure from texel 1
#endif
#ifndef GH_CE_LAG
#define GH_CE_LAG 12
#endif
#ifndef GH_CE_TOTAL
#define GH_CE_TOTAL() ::XrCarExpo()   // the stops to apply, quarter stops (FH6: global + car)
#endif
constexpr LONG kCeLag = GH_CE_LAG;   // passes back read from the ring (FH5: 2 per frame, ~6 frames; FH6 8: 1 per frame)
constexpr LONG kCeRing = 32;   // ring slots per texture

bool CeIsLumCS(const void* code, size_t size)
{
    if (!code || size < 20 || memcmp(code, "DXBC", 4)) return false;   // (DXIL containers carry the same header)
    const uint8_t* s = static_cast<const uint8_t*>(code) + 4;
    // FH5 1.688 ImageProcessor_CalculateLuminanceFromHistogram (media Shaders12.zip DXBC / ShadersDXIL.zip DXIL)
    static const uint8_t kSum5b[16] = {0x28, 0x5d, 0x0e, 0xae, 0x47, 0x66, 0xe3, 0xee,
                                       0x78, 0xec, 0x33, 0xd7, 0x1a, 0x62, 0x20, 0x8e};
    static const uint8_t kSum5i[16] = {0xeb, 0x47, 0x2d, 0xc5, 0xd9, 0x85, 0x2d, 0xc2,
                                       0xd3, 0x5b, 0x62, 0xcd, 0x97, 0x3e, 0x73, 0x8c};
    // FH6 (Steam, media ShadersDXIL.zip, 11-17; no DXBC copy ships)
    static const uint8_t kSum6i[16] = {0x79, 0x7e, 0x13, 0x41, 0x34, 0x7a, 0xff, 0x33,
                                       0x75, 0x98, 0xd5, 0x38, 0x87, 0x1b, 0xaf, 0xd6};
    return (size == 5432 && !memcmp(s, kSum5b, 16)) || (size == 5472 && !memcmp(s, kSum5i, 16)) ||
           (size == 6052 && !memcmp(s, kSum6i, 16));
}

using CeCreateCPSFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CeCreatePSFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using CeLibLoadPFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using CeLibLoadCFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CeSetPSOFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using CeCloseFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
using CeCreateUAVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*,
                                               const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CeCreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using CeSetCTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
using CeSetHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
// device: CreateComputePipelineState 11, CreateDescriptorHeap 14, CreateUnorderedAccessView 19; Device2: CreatePipelineState
// 47; PipelineLibrary1: LoadPipeline 13; list: Close 9, SetPipelineState 25, SetDescriptorHeaps 28,
// SetComputeRootDescriptorTable 31. (Chained: dxhook's own hooks on the same slots stay under or over these.)
constexpr int SLOT_CE_CREATECPS = 11, SLOT_CE_CREATEHEAP = 14, SLOT_CE_CREATEUAV = 19, SLOT_CE_CREATEPS = 47,
              SLOT_CE_LIBLOADP = 13, SLOT_CE_LIBLOADC = 10, SLOT_CE_CLOSE = 9, SLOT_CE_SETPSO = 25, SLOT_CE_SETHEAPS = 28, SLOT_CE_SETCTABLE = 31;
CeCreateCPSFn o_CeCreateCPS;
CeCreatePSFn o_CeCreatePS;
CeLibLoadPFn o_CeLibLoadP;
CeLibLoadCFn o_CeLibLoadC;   // (11-17: FH6 set the pass made by CreateComputePipelineState only in menus)
CeSetPSOFn o_CeSetPSO;
CeCloseFn o_CeClose;
CeCreateUAVFn o_CeCreateUAV;
CeCreateHeapFn o_CeCreateHeap;
CeSetCTableFn o_CeSetCTable;
CeSetHeapsFn o_CeSetHeaps;
bool g_ceEarlyCps, g_ceEarlyPs;
#ifdef GH_CE_OWN_COPYDESC
using CeCopyDescsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                               const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
CeCopyDescsFn o_CeCopyDescs;
constexpr int SLOT_CE_COPYDESCS = 23;
#endif
volatile LONG g_ceOn;   // the list hooks are in

// --- depth_clamp (ghdepthclamp.inc): the classic create call and library loads, beside the stream hooks below --------
using DcCreateGPSFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using DcLibLoadGFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
constexpr int SLOT_DC_CREATEGPS = 10, SLOT_DC_LIBLOADG = 9;
DcCreateGPSFn o_DcCreateGPS;
DcLibLoadGFn o_DcLibLoadG;
bool g_ceEarlyLib;   // LoadPipeline hooked early already (CeInstall leaves it)

HRESULT STDMETHODCALLTYPE Hook_DcCreateGPS(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID riid, void** out)
{
    return DcClassicCall(d, false, [&](const D3D12_GRAPHICS_PIPELINE_STATE_DESC* x) { return o_DcCreateGPS(dev, x, riid, out); });
}

HRESULT STDMETHODCALLTYPE Hook_DcLibLoadG(ID3D12PipelineLibrary* lib, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
                                          REFIID riid, void** out)
{
    return DcClassicCall(d, true, [&](const D3D12_GRAPHICS_PIPELINE_STATE_DESC* x) { return o_DcLibLoadG(lib, name, x, riid, out); });
}

// --- the exposure pass's PSOs -------------------------------------------------------------------------------------
ID3D12PipelineState* volatile g_cePso[16];
volatile LONG g_cePsoN, g_cePsoSets;
void CeRecord(ID3D12PipelineState* pso, const D3D12_SHADER_BYTECODE& cs, const char* how)
{
    if (!pso || !CeIsLumCS(cs.pShaderBytecode, cs.BytecodeLength)) return;
    LONG n = g_cePsoN;
    for (LONG i = 0; i < n && i < 16; i++)
        if (g_cePso[i] == pso) return;
    if (n >= 16) return;
    g_cePso[n] = pso;
    InterlockedExchange(&g_cePsoN, n + 1);
    Log("car exposure: the game made its exposure pass (%s, %zu bytes)", how, cs.BytecodeLength);
}

HRESULT STDMETHODCALLTYPE Hook_CeCreateCPS(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid, void** out)
{
    HRESULT hr = o_CeCreateCPS(dev, d, riid, out);
    if (SUCCEEDED(hr) && d && out && *out && riid == __uuidof(ID3D12PipelineState))
        CeRecord(static_cast<ID3D12PipelineState*>(*out), d->CS, "CreateComputePipelineState");
    return hr;
}

// a pipeline state stream's compute shader (false: none / not understood). Each subobject: its type, then the inner
// struct at its own alignment, padded to a pointer's size (d3dx12's layout).
bool CeStreamCS(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, D3D12_SHADER_BYTECODE& cs)
{
    cs = {};
    if (!sd || !sd->pPipelineStateSubobjectStream) return false;
    const uint8_t* p = static_cast<const uint8_t*>(sd->pPipelineStateSubobjectStream);
    size_t n = sd->SizeInBytes, o = 0;
    auto al = [](size_t x, size_t a) { return (x + a - 1) & ~(a - 1); };
    while (o + 4 <= n) {
        o = al(o, sizeof(void*));
        if (o + 4 > n) break;
        UINT type;
        memcpy(&type, p + o, 4);
        size_t sz, alg;
        switch (type) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: sz = sizeof(void*), alg = alignof(void*); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            sz = sizeof(D3D12_SHADER_BYTECODE), alg = alignof(D3D12_SHADER_BYTECODE); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: sz = sizeof(D3D12_STREAM_OUTPUT_DESC), alg = alignof(D3D12_STREAM_OUTPUT_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: sz = sizeof(D3D12_BLEND_DESC), alg = alignof(D3D12_BLEND_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS:
            sz = 4, alg = 4; break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: sz = sizeof(D3D12_RASTERIZER_DESC), alg = alignof(D3D12_RASTERIZER_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: sz = sizeof(D3D12_DEPTH_STENCIL_DESC), alg = alignof(D3D12_DEPTH_STENCIL_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: sz = sizeof(D3D12_INPUT_LAYOUT_DESC), alg = alignof(D3D12_INPUT_LAYOUT_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: sz = sizeof(D3D12_RT_FORMAT_ARRAY), alg = alignof(D3D12_RT_FORMAT_ARRAY); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: sz = sizeof(DXGI_SAMPLE_DESC), alg = alignof(DXGI_SAMPLE_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: sz = sizeof(D3D12_CACHED_PIPELINE_STATE), alg = alignof(D3D12_CACHED_PIPELINE_STATE); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: sz = sizeof(D3D12_DEPTH_STENCIL_DESC1), alg = alignof(D3D12_DEPTH_STENCIL_DESC1); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: sz = sizeof(D3D12_VIEW_INSTANCING_DESC), alg = alignof(D3D12_VIEW_INSTANCING_DESC); break;
        default: return false;
        }
        size_t in = al(o + 4, alg);
        if (in + sz > n) return false;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS) memcpy(&cs, p + in, sizeof(cs));
        o = al(in + sz, sizeof(void*));
    }
    return cs.pShaderBytecode != nullptr;
}

HRESULT STDMETHODCALLTYPE Hook_CeCreatePS(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* sd, REFIID riid, void** out)
{
    HRESULT hr = DcStreamCall(sd, false, [&](const D3D12_PIPELINE_STATE_STREAM_DESC* s) { return o_CeCreatePS(dev, s, riid, out); });
    D3D12_SHADER_BYTECODE cs;
    if (SUCCEEDED(hr) && out && *out && riid == __uuidof(ID3D12PipelineState) && CeStreamCS(sd, cs))
        CeRecord(static_cast<ID3D12PipelineState*>(*out), cs, "CreatePipelineState");
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_CeLibLoadP(ID3D12PipelineLibrary1* lib, LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC* sd,
                                          REFIID riid, void** out)
{
    HRESULT hr = DcStreamCall(sd, true, [&](const D3D12_PIPELINE_STATE_STREAM_DESC* s) { return o_CeLibLoadP(lib, name, s, riid, out); });
    D3D12_SHADER_BYTECODE cs;
    if (SUCCEEDED(hr) && out && *out && riid == __uuidof(ID3D12PipelineState) && CeStreamCS(sd, cs))
        CeRecord(static_cast<ID3D12PipelineState*>(*out), cs, "the pipeline library");
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_CeLibLoadC(ID3D12PipelineLibrary* lib, LPCWSTR name, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d,
                                          REFIID riid, void** out)
{
    HRESULT hr = o_CeLibLoadC(lib, name, d, riid, out);
    if (SUCCEEDED(hr) && d && out && *out && riid == __uuidof(ID3D12PipelineState))
        CeRecord(static_cast<ID3D12PipelineState*>(*out), d->CS, "the pipeline library (compute)");
    return hr;
}

// --- the pass's output texture, through its descriptors -----------------------------------------------------------
ID3D12Resource* volatile g_ceTex[8];   // tiny float textures the game makes UAVs of
volatile LONG g_ceTexN;
struct CeDesc { SIZE_T cpu; ID3D12Resource* res; };
CeDesc g_ceOrig[64];                   // where the game made those UAVs
volatile LONG g_ceOrigN;
CeDesc g_ceCopy[512];                  // their copies (ring)
volatile LONG g_ceCopyN;
struct CeGpu { UINT64 gpu; ID3D12Resource* res; };
CeGpu g_ceGpu[512];                    // copies that landed in shader-visible heaps (ring)
volatile LONG g_ceGpuN;
struct CeHeap { SIZE_T cpu; UINT64 gpu; UINT n; };
CeHeap g_ceHeap[64];
volatile LONG g_ceHeapN;
volatile LONG g_ceDescN;               // descriptors followed (0: nothing to follow yet)
UINT g_ceInc;
SRWLOCK g_ceLock = SRWLOCK_INIT;
struct CeBind { ID3D12GraphicsCommandList* volatile cl; ID3D12Resource* volatile res; };
CeBind g_ceBind[512];                  // per list (hashed): the tiny texture in its latest compute table
thread_local ID3D12GraphicsCommandList* t_ceCl;   // the list this thread set the exposure pass on, until its end
thread_local bool t_ceArmed;

int CeTexIndex(ID3D12Resource* r)
{
    LONG n = g_ceTexN;
    for (LONG i = 0; i < n && i < 8; i++)
        if (g_ceTex[i] == r) return int(i);
    return -1;
}

UINT CeTexelBytes(UINT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R16_FLOAT: return 2;
    case DXGI_FORMAT_R32_FLOAT: return 4;
    default: return 0;
    }
}

void CeAddGpu(SIZE_T cpu, ID3D12Resource* res)   // (g_ceLock held)
{
    LONG hn = g_ceHeapN;
    for (LONG i = 0; i < hn; i++) {
        const CeHeap& h = g_ceHeap[i];
        if (cpu >= h.cpu && cpu < h.cpu + SIZE_T(h.n) * g_ceInc) {
            LONG k = g_ceGpuN;
            g_ceGpu[k & 511] = {h.gpu + (cpu - h.cpu), res};
            InterlockedExchange(&g_ceGpuN, k + 1);
            return;
        }
    }
}

int CeTexRecycle();   // below
void CeAddDesc(SIZE_T cpu, ID3D12Resource* res, bool orig)
{
    AcquireSRWLockExclusive(&g_ceLock);
    if (orig) {
        LONG k = g_ceOrigN;
        if (k < 64) g_ceOrig[k] = {cpu, res}, InterlockedExchange(&g_ceOrigN, k + 1);
    } else {
        LONG k = g_ceCopyN;
        g_ceCopy[k & 511] = {cpu, res};
        InterlockedExchange(&g_ceCopyN, k + 1);
    }
    InterlockedIncrement(&g_ceDescN);
    CeAddGpu(cpu, res);
    ReleaseSRWLockExclusive(&g_ceLock);
}

// dxhook's CopyDescriptorsSimple / CopyDescriptors hooks, for CBV_SRV_UAV copies once something is followed
void CeNoteCopy(UINT n, SIZE_T dst, SIZE_T src)
{
    if (!g_ceInc || !n || !g_ceDescN) return;
    SIZE_T end = src + SIZE_T(n) * g_ceInc;
    CeDesc hit[8];
    int nh = 0;
    AcquireSRWLockShared(&g_ceLock);
    LONG no = g_ceOrigN, nc = g_ceCopyN;
    for (LONG i = 0; i < no && nh < 8; i++)
        if (g_ceOrig[i].cpu >= src && g_ceOrig[i].cpu < end) hit[nh++] = {dst + (g_ceOrig[i].cpu - src), g_ceOrig[i].res};
    for (LONG i = 0; i < 512 && i < nc && nh < 8; i++) {
        const CeDesc& c = g_ceCopy[i];
        if (c.res && c.cpu >= src && c.cpu < end) hit[nh++] = {dst + (c.cpu - src), c.res};
    }
    ReleaseSRWLockShared(&g_ceLock);
    for (int i = 0; i < nh; i++) CeAddDesc(hit[i].cpu, hit[i].res, false);
}

void STDMETHODCALLTYPE Hook_CeCreateUAV(ID3D12Device* d, ID3D12Resource* res, ID3D12Resource* cnt,
                                        const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_CeCreateUAV(d, res, cnt, desc, h);
    if (!res) return;
    D3D12_RESOURCE_DESC rd = res->GetDesc();
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.Width < GH_CE_MINW || rd.Width > 8 || rd.Height > 2 ||
        rd.DepthOrArraySize != 1 || !CeTexelBytes(UINT(rd.Format)))
        return;
    if (!g_ceInc) g_ceInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (CeTexIndex(res) >= 0) {
        CeAddDesc(h.ptr, res, true);   // another UAV of a known one
        return;
    }
    LONG n = g_ceTexN;
    // full (live render size, 2026-12-04: the game makes a new one at every resize, and from the 9th on none was
    // followed): the oldest slot takes the new texture - FH4's exposure-texture table had the same fault
    int slot = n < 8 ? int(n) : CeTexRecycle();
    res->AddRef();   // (kept: used from command lists later)
    g_ceTex[slot] = res;
    if (n < 8) InterlockedExchange(&g_ceTexN, n + 1);
    CeAddDesc(h.ptr, res, true);
    Log("car exposure: small float texture #%d %llux%u format %u%s", slot + 1, rd.Width, rd.Height, UINT(rd.Format),
        n < 8 ? "" : " (the oldest one's slot)");
}

#ifdef GH_CE_OWN_COPYDESC
void STDMETHODCALLTYPE Hook_CeCopyDescs(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dn, UINT ns,
                                        const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* sn, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_CeCopyDescs(d, nd, ds, dn, ns, ss, sn, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !g_ceDescN || !ds || !ss || !g_ceInc) return;
    static GhStackSlot slot = {"CopyDescriptors (car exposure)", kGhStackNeedSmall};
    if (GhStackLow(slot)) return;
    UINT di = 0, dk = 0, si = 0, sk = 0;   // range by range, both lists together
    while (di < nd && si < ns) {
        UINT dlen = dn ? dn[di] : 1, slen = sn ? sn[si] : 1;
        if (dk >= dlen) { di++, dk = 0; continue; }
        if (sk >= slen) { si++, sk = 0; continue; }
        UINT run = dlen - dk < slen - sk ? dlen - dk : slen - sk;
        CeNoteCopy(run, ds[di].ptr + SIZE_T(dk) * g_ceInc, ss[si].ptr + SIZE_T(sk) * g_ceInc);
        dk += run, sk += run;
    }
}
#endif

HRESULT STDMETHODCALLTYPE Hook_CeCreateHeap(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* hd, REFIID riid, void** out)
{
    HRESULT hr = o_CeCreateHeap(d, hd, riid, out);
    if (SUCCEEDED(hr) && hd && out && *out && riid == __uuidof(ID3D12DescriptorHeap) &&
        hd->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (hd->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        if (!g_ceInc) g_ceInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto* h = static_cast<ID3D12DescriptorHeap*>(*out);
        AcquireSRWLockExclusive(&g_ceLock);
        LONG k = g_ceHeapN;
        if (k < 64) g_ceHeap[k] = {h->GetCPUDescriptorHandleForHeapStart().ptr, h->GetGPUDescriptorHandleForHeapStart().ptr,
                                   hd->NumDescriptors}, InterlockedExchange(&g_ceHeapN, k + 1);
        ReleaseSRWLockExclusive(&g_ceLock);
    }
    return hr;
}

// heaps made before the mod's hooks are learnt when the game binds them
void STDMETHODCALLTYPE Hook_CeSetHeaps(ID3D12GraphicsCommandList* cl, UINT n, ID3D12DescriptorHeap* const* hs)
{
    o_CeSetHeaps(cl, n, hs);
    if (!hs || !g_ceTexN) return;
    for (UINT i = 0; i < n; i++) {
        ID3D12DescriptorHeap* h = hs[i];
        if (!h) continue;
        D3D12_DESCRIPTOR_HEAP_DESC hd = h->GetDesc();
        if (hd.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) continue;
        UINT64 gpu = h->GetGPUDescriptorHandleForHeapStart().ptr;
        LONG k = g_ceHeapN;
        bool known = false;
        for (LONG j = 0; j < k && !known; j++) known = g_ceHeap[j].gpu == gpu;
        if (known) continue;
        if (!g_ceInc) {
            ID3D12Device* d = nullptr;
            if (SUCCEEDED(h->GetDevice(IID_PPV_ARGS(&d))))
                g_ceInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), d->Release();
        }
        AcquireSRWLockExclusive(&g_ceLock);
        k = g_ceHeapN;
        known = false;
        for (LONG j = 0; j < k && !known; j++) known = g_ceHeap[j].gpu == gpu;
        bool added = !known;
        if (added) {
            // full: the oldest entry goes (live headset size makes new upscaler heaps at every change - 12-04 the
            // table was full after ~32 changes and every later heap was logged instead of followed)
            static LONG next;
            LONG at = k < 64 ? k : (next++ & 63);
            g_ceHeap[at] = {h->GetCPUDescriptorHandleForHeapStart().ptr, gpu, hd.NumDescriptors};
            if (k < 64) InterlockedExchange(&g_ceHeapN, k + 1);
            LONG no = g_ceOrigN, nc = g_ceCopyN;   // descriptors already followed that sit in this heap
            for (LONG j = 0; j < no; j++) CeAddGpu(g_ceOrig[j].cpu, g_ceOrig[j].res);
            for (LONG j = 0; j < 512 && j < nc; j++)
                if (g_ceCopy[j].res) CeAddGpu(g_ceCopy[j].cpu, g_ceCopy[j].res);
        }
        ReleaseSRWLockExclusive(&g_ceLock);
        static LONG logged;
        if (added && logged++ < 40) Log("car exposure: shader-visible heap learnt from SetDescriptorHeaps (%u descriptors)", hd.NumDescriptors);
    }
}

void STDMETHODCALLTYPE Hook_CeSetCTable(ID3D12GraphicsCommandList* cl, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE g)
{
    o_CeSetCTable(cl, param, g);
    if (!t_ceArmed || t_ceCl != cl) return;   // (only the exposure pass's tables matter)
    LONG n = g_ceGpuN;
    if (!n || !g_ceInc) return;
    UINT64 lo = g.ptr, hi = g.ptr + 64ull * g_ceInc;
    for (LONG k = n - 1; k >= 0 && k >= n - 512; k--) {   // newest first
        const CeGpu& e = g_ceGpu[k & 511];
        if (e.gpu >= lo && e.gpu < hi) {
            CeBind& b = g_ceBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
            b.cl = cl, b.res = e.res;
            return;
        }
    }
}

// --- readback + write ---------------------------------------------------------------------------------------------
ID3D12Resource* g_ceRb;     // readback: 8 textures x kCeRing slots x 512 bytes
uint8_t* g_ceRbMem;
ID3D12Resource* g_ceUp;     // upload: 64 slots x 512 bytes
uint8_t* g_ceUpMem;
volatile LONG g_ceBufState; // 0 not made, 1 making, 2 ready, 3 failed
volatile LONG g_ceSeq[8];   // passes seen per texture
volatile LONG g_ceUpSlot;
volatile LONG g_cePasses, g_ceWrites, g_ceNoTex, g_ceStale, g_ceByBarrier, g_ceByGuess;   // (5s)
volatile LONG g_ceTexPasses[8];   // (5s) passes per texture
volatile bool g_ceEnh[8];          // the game moves this texture with Enhanced Barriers (seen once: always)
volatile LONG g_ceEnhSkip;         // (5s) passes that ended without the game's Enhanced Barrier: layout unknown, not written
// (11-17 diag, FH6: no pass in game) each small texture's Enhanced Barriers by layout pair, and now and then all of its
// texels read back where the game moves it into SHADER_RESOURCE - to see what writes the exposure while driving
struct CeLayPair { volatile LONG lb, la, n; };
CeLayPair g_ceLay[8][8];
volatile LONG g_ceDiagN[8];
constexpr size_t kCeDiagOff = 8ull * 32 * 512;   // diag slots after the ring (kCeRing 32): 8 textures x 512 bytes
volatile float g_ceGameE[8];   // the game's latest exposure read, per texture (log)
volatile float g_ceWritten;    // the latest value written (log)

// The oldest followed texture is forgotten (its descriptors too) and its slot handed out again; our reference is
// released some frames later (a list in flight may still name it).
int CeTexRecycle()
{
    static LONG next;
    int s = int(InterlockedIncrement(&next) - 1) & 7;
    AcquireSRWLockExclusive(&g_ceLock);
    ID3D12Resource* old = g_ceTex[s];
    LONG k = 0, no = g_ceOrigN;
    for (LONG i = 0; i < no; i++)
        if (g_ceOrig[i].res != old) g_ceOrig[k++] = g_ceOrig[i];
    InterlockedExchange(&g_ceOrigN, k);
    for (auto& c : g_ceCopy) if (c.res == old) c.res = nullptr;
    for (auto& g : g_ceGpu) if (g.res == old) g.res = nullptr;
    for (auto& b : g_ceBind) if (b.res == old) b.res = nullptr;
    g_ceTex[s] = nullptr;
    g_ceSeq[s] = 0, g_ceTexPasses[s] = 0, g_ceEnh[s] = false, g_ceDiagN[s] = 0, g_ceGameE[s] = 0.f;
    for (auto& e : g_ceLay[s]) e.n = 0;
    ReleaseSRWLockExclusive(&g_ceLock);
    DxRetire(old);
    return s;
}

void CeMakeBuffers(ID3D12GraphicsCommandList* cl)
{
    if (InterlockedCompareExchange(&g_ceBufState, 1, 0) != 0) return;
    ID3D12Device* dev = nullptr;
    HRESULT hr = cl->GetDevice(IID_PPV_ARGS(&dev));
    auto mk = [&](D3D12_HEAP_TYPE t, UINT64 w, D3D12_RESOURCE_STATES st, ID3D12Resource** r, uint8_t** mem) {
        if (FAILED(hr)) return;
        D3D12_HEAP_PROPERTIES hp{t};
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = w;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, st, nullptr, IID_PPV_ARGS(r));
        if (SUCCEEDED(hr)) hr = (*r)->Map(0, nullptr, reinterpret_cast<void**>(mem));
        if (SUCCEEDED(hr)) memset(*mem, 0, size_t(w));
    };
    mk(D3D12_HEAP_TYPE_READBACK, 8ull * kCeRing * 512 + 8 * 512, D3D12_RESOURCE_STATE_COPY_DEST, &g_ceRb, &g_ceRbMem);   // (+ diag)
    mk(D3D12_HEAP_TYPE_UPLOAD, 64ull * 512, D3D12_RESOURCE_STATE_GENERIC_READ, &g_ceUp, &g_ceUpMem);
    if (dev) dev->Release();
    if (FAILED(hr)) Log("car exposure: buffers FAILED (0x%08lx) - the game's own exposure stays", hr);
    InterlockedExchange(&g_ceBufState, SUCCEEDED(hr) ? 2 : 3);
}

float CeHalfToFloat(uint16_t h)
{
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 0x3ff;
    uint32_t f = !e ? s : e == 31 ? s | 0x7f800000u | (m << 13) : s | ((e + 112) << 23) | (m << 13);
    float v;
    memcpy(&v, &f, 4);
    return v;
}
uint16_t CeFloatToHalf(float v)   // (round to nearest; values well inside its range)
{
    uint32_t f;
    memcpy(&f, &v, 4);
    uint32_t sgn = (f >> 16) & 0x8000u, ex = (f >> 23) & 0xff, m = f & 0x7fffffu;
    return ex < 103 ? uint16_t(sgn) : ex > 142 ? uint16_t(sgn | 0x7bffu)
         : ex < 113 ? uint16_t(sgn | ((m | 0x800000u) >> (126 - ex)))
                    : uint16_t(sgn | ((ex - 112) << 10) | ((m + 0x1000u) >> 13));
}

// the pass is done on this list. state: the texture's state now (only: the texture a barrier named, else any).
// enh: an Enhanced Barrier of the game's just put it in layout lay (state unused).
// trustOnly: the barrier named the texture and no armed pass says otherwise (FH6 in game, see CeBarrier7).
void CePassEnd(ID3D12GraphicsCommandList* cl, D3D12_RESOURCE_STATES state, ID3D12Resource* only, bool enh = false,
               D3D12_BARRIER_LAYOUT lay = D3D12_BARRIER_LAYOUT_COMMON, bool trustOnly = false)
{
    if (t_ceCl == cl) t_ceArmed = false;
    CeBind& b = g_ceBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
    ID3D12Resource* bound = trustOnly ? nullptr : b.cl == cl ? b.res : g_ceTexN == 1 ? g_ceTex[0] : nullptr;
    ID3D12Resource* rt = bound ? bound : only;   // (11-17: else the texture the barrier after the pass named)
    if (!rt) {
        InterlockedIncrement(&g_ceNoTex);   // (no write: that frame shows the game's own exposure - GrayHorizon's flash)
        return;
    }
    if (only && only != rt) return;
    int ti = CeTexIndex(rt);
    if (ti < 0) return;
    InterlockedIncrement(&g_cePasses);
    InterlockedIncrement(&g_ceTexPasses[ti]);
    if (g_ceEnh[ti] && !enh) {   // (its layout is the game's business: only right after the game's own barrier)
        InterlockedIncrement(&g_ceEnhSkip);
        return;
    }
    if (g_ceBufState == 0) CeMakeBuffers(cl);
    if (g_ceBufState != 2) return;
    D3D12_RESOURCE_DESC rd = rt->GetDesc();
    UINT tb = CeTexelBytes(UINT(rd.Format));
    bool half = tb == 2;
    LONG seq = InterlockedIncrement(&g_ceSeq[ti]);   // (this pass: slot seq % ring)
    // the game's exposure kCeLag passes back (long done on the GPU by now)
    float ge = 0.f;
    bool geOk = false;
    if (seq > kCeLag + 1) {
        const uint8_t* p = g_ceRbMem + (size_t(ti) * kCeRing + size_t((seq - kCeLag) % kCeRing)) * 512 + size_t(GH_CE_TEXEL) * tb;
        if (half) {
            uint16_t h;
            memcpy(&h, p, 2);
            ge = CeHalfToFloat(h);
        } else memcpy(&ge, p, 4);
        geOk = ge > 1e-8f && ge < 1e8f;   // (NaN fails too)
        if (geOk) g_ceGameE[ti] = ge;
    }
    LONG q = LONG(GH_CE_TOTAL());
    bool doWrite = q != 0;
    if (doWrite && !geOk) InterlockedIncrement(&g_ceStale), doWrite = false;
#ifdef GH_CE_ENHANCED
    // Enhanced: the game's layout -> COPY_SOURCE (-> COPY_DEST) -> back. Access COMMON = whatever that layout allows.
    // (the game's barrier, just recorded, already ordered the pass's writes before anything after it)
    if (enh) {
        auto* l7 = static_cast<ID3D12GraphicsCommandList7*>(cl);   // (the game's Barrier call came through this list)
        D3D12_BARRIER_LAYOUT curL = lay;
        D3D12_BARRIER_SYNC curS = D3D12_BARRIER_SYNC_ALL;
        D3D12_BARRIER_ACCESS curA = D3D12_BARRIER_ACCESS_COMMON;
        auto eb = [&](D3D12_BARRIER_LAYOUT la, D3D12_BARRIER_ACCESS aa) {
            EBarrier(l7, rt, curL, la, curS, D3D12_BARRIER_SYNC_COPY, curA, aa);
            curL = la, curS = D3D12_BARRIER_SYNC_COPY, curA = aa;
        };
        eb(D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_ACCESS_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = g_ceRb;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = (UINT64(ti) * kCeRing + UINT64(seq % kCeRing)) * 512;
        dst.PlacedFootprint.Footprint = {rd.Format, 2, 1, 1, 256};
        src.pResource = rt;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX box = {0, 0, 0, 2, 1, 1};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        if (doWrite) {
            float v = ge * exp2f(0.25f * float(q));
            LONG ws = InterlockedIncrement(&g_ceUpSlot) & 63;
            if (half) {
                uint16_t h = CeFloatToHalf(v);
                memcpy(g_ceUpMem + size_t(ws) * 512, &h, 2);
            } else memcpy(g_ceUpMem + size_t(ws) * 512, &v, 4);
            eb(D3D12_BARRIER_LAYOUT_COPY_DEST, D3D12_BARRIER_ACCESS_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION d2{}, s2{};
            d2.pResource = rt;
            d2.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            d2.SubresourceIndex = 0;
            s2.pResource = g_ceUp;
            s2.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            s2.PlacedFootprint.Offset = UINT64(ws) * 512;
            s2.PlacedFootprint.Footprint = {rd.Format, 1, 1, 1, 256};
            D3D12_BOX b1 = {0, 0, 0, 1, 1, 1};
            cl->CopyTextureRegion(&d2, GH_CE_TEXEL, 0, 0, &s2, &b1);
            g_ceWritten = v;
            InterlockedIncrement(&g_ceWrites);
        }
        EBarrier(l7, rt, curL, lay, curS, D3D12_BARRIER_SYNC_ALL, curA, D3D12_BARRIER_ACCESS_COMMON);   // back to the game's
        return;
    }
#endif
    auto bar = [&](D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b2) {
        if (a == b2) return;
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = rt;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b2;
        o_Barrier(cl, 1, &t);   // (the driver's: none of dxhook's barrier logic for our own)
    };
    if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {   // the pass's writes done
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = rt;
        o_Barrier(cl, 1, &u);
    }
    D3D12_RESOURCE_STATES cur = state;
    {   // 1. readback: texels 0-1 into this pass's slot
        bar(cur, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cur = D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = g_ceRb;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = (UINT64(ti) * kCeRing + UINT64(seq % kCeRing)) * 512;
        dst.PlacedFootprint.Footprint = {rd.Format, 2, 1, 1, 256};
        src.pResource = rt;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX box = {0, 0, 0, 2, 1, 1};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    if (doWrite) {   // 2. the game's exposure times 2^stops into texel 1
        float v = ge * exp2f(0.25f * float(q));
        LONG ws = InterlockedIncrement(&g_ceUpSlot) & 63;
        if (half) {
            uint16_t h = CeFloatToHalf(v);
            memcpy(g_ceUpMem + size_t(ws) * 512, &h, 2);
        } else memcpy(g_ceUpMem + size_t(ws) * 512, &v, 4);
        bar(cur, D3D12_RESOURCE_STATE_COPY_DEST);
        cur = D3D12_RESOURCE_STATE_COPY_DEST;
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = rt;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        src.pResource = g_ceUp;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = UINT64(ws) * 512;
        src.PlacedFootprint.Footprint = {rd.Format, 1, 1, 1, 256};
        D3D12_BOX box = {0, 0, 0, 1, 1, 1};
        cl->CopyTextureRegion(&dst, GH_CE_TEXEL, 0, 0, &src, &box);
        g_ceWritten = v;
        InterlockedIncrement(&g_ceWrites);
    }
    bar(cur, state);
}

// dxhook's HookPost_Barrier (after the game's barriers are recorded): the pass's texture moved on
void CeBarrier(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    if (!t_ceArmed || t_ceCl != cl || !b) return;
    CeBind& bd = g_ceBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
    ID3D12Resource* rt = bd.cl == cl ? bd.res : g_ceTexN == 1 ? g_ceTex[0] : nullptr;
    for (UINT i = 0; i < n; i++) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION || b[i].Flags != D3D12_RESOURCE_BARRIER_FLAG_NONE) continue;
        ID3D12Resource* r = b[i].Transition.pResource;
        // the bound texture; else (11-17, the table lookup missed: ~5-20 passes in 5 s, one frame of the game's own
        // exposure each) any of the small textures, moved on right after the pass on this list
        if (rt ? r != rt : CeTexIndex(r) < 0) continue;
        InterlockedIncrement(rt ? &g_ceByBarrier : &g_ceByGuess);
        CePassEnd(cl, b[i].Transition.StateAfter, r);
        return;
    }
}

#ifdef GH_CE_ENHANCED
// dxhook's HookPost_Barrier7 (after the game's Enhanced Barriers are recorded): the same, in layouts
void CeBarrier7(ID3D12GraphicsCommandList7* cl7, UINT32 n, const D3D12_BARRIER_GROUP* g)
{
    if (!g || !g_ceTexN) return;
    ID3D12GraphicsCommandList* cl = cl7;
    bool armed = t_ceArmed && t_ceCl == cl;   // (the pass's PSO seen set on this list: its table names the texture)
    CeBind& bd = g_ceBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
    ID3D12Resource* rt = !armed ? nullptr : bd.cl == cl ? bd.res : g_ceTexN == 1 ? g_ceTex[0] : nullptr;
    for (UINT32 i = 0; i < n; i++) {
        if (g[i].Type != D3D12_BARRIER_TYPE_TEXTURE || !g[i].pTextureBarriers) continue;
        for (UINT32 k = 0; k < g[i].NumBarriers; k++) {
            const D3D12_TEXTURE_BARRIER& t = g[i].pTextureBarriers[k];
            int ti = CeTexIndex(t.pResource);
            if (ti < 0) continue;
#ifdef GH_CE_DIAG   // (11-17 diag, off: found FH6's in-game pass)
            {   // diag: this layout pair
                int lb = int(t.LayoutBefore), la = int(t.LayoutAfter);
                for (int j = 0; j < 8; j++) {
                    CeLayPair& e = g_ceLay[ti][j];
                    if (e.n && (e.lb != lb || e.la != la)) continue;
                    if (!e.n) e.lb = lb, e.la = la;
                    InterlockedIncrement(&e.n);
                    break;
                }
            }
            if (t.LayoutAfter == D3D12_BARRIER_LAYOUT_SHADER_RESOURCE && t.LayoutBefore != D3D12_BARRIER_LAYOUT_SHADER_RESOURCE &&
                (InterlockedIncrement(&g_ceDiagN[ti]) % 32) == 1) {   // diag: all its texels, as the game will read them
                if (g_ceBufState == 0) CeMakeBuffers(cl);
                if (g_ceBufState == 2) {
                    D3D12_RESOURCE_DESC rd = t.pResource->GetDesc();
                    EBarrier(cl7, t.pResource, t.LayoutAfter, D3D12_BARRIER_LAYOUT_COPY_SOURCE, D3D12_BARRIER_SYNC_ALL,
                             D3D12_BARRIER_SYNC_COPY, D3D12_BARRIER_ACCESS_COMMON, D3D12_BARRIER_ACCESS_COPY_SOURCE);
                    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
                    dst.pResource = g_ceRb;
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    dst.PlacedFootprint.Offset = kCeDiagOff + UINT64(ti) * 512;
                    dst.PlacedFootprint.Footprint = {rd.Format, UINT(rd.Width), 1, 1, 256};
                    src.pResource = t.pResource;
                    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    src.SubresourceIndex = 0;
                    D3D12_BOX box = {0, 0, 0, UINT(rd.Width), 1, 1};
                    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                    EBarrier(cl7, t.pResource, D3D12_BARRIER_LAYOUT_COPY_SOURCE, t.LayoutAfter, D3D12_BARRIER_SYNC_COPY,
                             D3D12_BARRIER_SYNC_ALL, D3D12_BARRIER_ACCESS_COPY_SOURCE, D3D12_BARRIER_ACCESS_COMMON);
                }
            }
#endif
            if (!g_ceEnh[ti]) {
                g_ceEnh[ti] = true;
                Log("car exposure: small texture #%d moves with Enhanced Barriers (layout %d -> %d)", ti + 1,
                    int(t.LayoutBefore), int(t.LayoutAfter));
            }
            if ((rt && t.pResource != rt) || t.LayoutAfter == D3D12_BARRIER_LAYOUT_UNDEFINED) continue;
            // only the barrier after the pass: from its writes (a barrier before it, into UAV, is not the end)
            bool fromWrites = t.LayoutBefore == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS ||
                              (t.AccessBefore & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
            if (!fromWrites || t.LayoutAfter == D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS) continue;
            // (11-17) not armed too: in game FH6 runs the pass every frame (texture #3: UAV -> SHADER_RESOURCE ~65 times a
            // second, texel 0 brightness, texel 1 exposure) with a PSO never seen made or set - only the menus' one is.
            // Only the exposure pass writes these little textures as UAVs, so its barrier out of the writes is its end.
            InterlockedIncrement(armed && rt ? &g_ceByBarrier : &g_ceByGuess);
            CePassEnd(cl, D3D12_RESOURCE_STATE_COMMON, t.pResource, true, t.LayoutAfter, !armed || !rt);
            return;
        }
    }
}
#endif

// the pass's texture (if known) moves with Enhanced Barriers: wait for the game's barrier rather than end at a PSO
bool CeWaitEnhanced(ID3D12GraphicsCommandList* cl)
{
    CeBind& bd = g_ceBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
    ID3D12Resource* rt = bd.cl == cl ? bd.res : g_ceTexN == 1 ? g_ceTex[0] : nullptr;
    int ti = rt ? CeTexIndex(rt) : -1;
    if (ti >= 0) return g_ceEnh[ti];
    LONG n = g_ceTexN;   // not known which: wait if they all do
    for (LONG i = 0; i < n && i < 8; i++)
        if (!g_ceEnh[i]) return false;
    return n > 0;
}

void STDMETHODCALLTYPE Hook_CeSetPSO(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso)
{
    static GhStackSlot slot = {"SetPipelineState (car exposure)", kGhStackNeed};
    if (!GhStackLow(slot)) {
        if (t_ceArmed && t_ceCl == cl && !CeWaitEnhanced(cl)) CePassEnd(cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
        LONG n = g_cePsoN;
        for (LONG i = 0; i < n && i < 16; i++)
            if (g_cePso[i] == pso) {
                t_ceCl = cl, t_ceArmed = true;
                {   // (11-17) last frame's binding of this (reused) list is not this pass's: its table names it again
                    CeBind& bd = g_ceBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
                    if (bd.cl == cl) bd.res = nullptr;
                }
                InterlockedIncrement(&g_cePsoSets);
                break;
            }
    }
    o_CeSetPSO(cl, pso);
}

HRESULT STDMETHODCALLTYPE Hook_CeClose(ID3D12GraphicsCommandList* cl)
{
    static GhStackSlot slot = {"Close (car exposure)", kGhStackNeed};
    if (t_ceArmed && t_ceCl == cl && !GhStackLow(slot)) CePassEnd(cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    return o_CeClose(cl);
}

// camhook's worker, before the game makes its device: the PSO creation hooks on a dummy device (shared vtables)
void CeEarlyInstall()
{
    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        Log("car exposure: early dummy device FAILED - the PSO hooks wait for the others");
        return;
    }
    g_ceEarlyCps = PatchSlot(dev, SLOT_CE_CREATECPS, (void*)&Hook_CeCreateCPS, &o_CeCreateCPS);
    ID3D12Device2* d2 = nullptr;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d2))))
        g_ceEarlyPs = PatchSlot(d2, SLOT_CE_CREATEPS, (void*)&Hook_CeCreatePS, &o_CeCreatePS), d2->Release();
    Log("car exposure: early PSO hooks %s / %s", g_ceEarlyCps ? "in" : "FAILED", g_ceEarlyPs ? "in" : "FAILED");
    if (DcWanted()) {   // depth_clamp: every way of making a graphics PSO, before the game builds one
        bool cg = PatchSlot(dev, SLOT_DC_CREATEGPS, (void*)&Hook_DcCreateGPS, &o_DcCreateGPS);
        ID3D12Device1* d1 = nullptr;
        ID3D12PipelineLibrary* lib = nullptr;
        ID3D12PipelineLibrary1* lib1 = nullptr;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))) && SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib)))) {
            PatchSlot(lib, SLOT_DC_LIBLOADG, (void*)&Hook_DcLibLoadG, &o_DcLibLoadG);
            if (SUCCEEDED(lib->QueryInterface(IID_PPV_ARGS(&lib1))))
                g_ceEarlyLib = PatchSlot(lib1, SLOT_CE_LIBLOADP, (void*)&Hook_CeLibLoadP, &o_CeLibLoadP);
        }
        if (lib1) lib1->Release();
        if (lib) lib->Release();
        if (d1) d1->Release();
        g_dcOn = g_ceEarlyPs && cg;   // the stream path is the exposure hook above
    }
    Log("depth clamp %s", g_dcOn ? "ON (graphics PSOs without depth clip; near plane the game's own unless near_clip is set)" : "off");
    dev->Release();
}

// InstallDxHooks, with the dummy device and command list
void CeInstall(ID3D12Device* dev, ID3D12GraphicsCommandList* list)
{
    bool ok = (g_ceEarlyCps || PatchSlot(dev, SLOT_CE_CREATECPS, (void*)&Hook_CeCreateCPS, &o_CeCreateCPS)) &&
              PatchSlot(dev, SLOT_CE_CREATEUAV, (void*)&Hook_CeCreateUAV, &o_CeCreateUAV) &&
              PatchSlot(dev, SLOT_CE_CREATEHEAP, (void*)&Hook_CeCreateHeap, &o_CeCreateHeap) &&
              PatchSlot(list, SLOT_CE_SETPSO, (void*)&Hook_CeSetPSO, &o_CeSetPSO) &&
              PatchSlot(list, SLOT_CE_CLOSE, (void*)&Hook_CeClose, &o_CeClose) &&
              PatchSlot(list, SLOT_CE_SETCTABLE, (void*)&Hook_CeSetCTable, &o_CeSetCTable) &&
              PatchSlot(list, SLOT_CE_SETHEAPS, (void*)&Hook_CeSetHeaps, &o_CeSetHeaps);
#ifdef GH_CE_OWN_COPYDESC
    ok = ok && PatchSlot(dev, SLOT_CE_COPYDESCS, (void*)&Hook_CeCopyDescs, &o_CeCopyDescs);
#endif
    ID3D12Device2* d2 = nullptr;
    ID3D12Device1* d1 = nullptr;
    ID3D12PipelineLibrary* lib = nullptr;
    ID3D12PipelineLibrary1* lib1 = nullptr;
    bool s2 = g_ceEarlyPs || (ok && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d2))) &&
                              PatchSlot(d2, SLOT_CE_CREATEPS, (void*)&Hook_CeCreatePS, &o_CeCreatePS));
    bool sl = ok && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))) &&
              SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib))) &&
              SUCCEEDED(lib->QueryInterface(IID_PPV_ARGS(&lib1))) &&
              (g_ceEarlyLib || PatchSlot(lib1, SLOT_CE_LIBLOADP, (void*)&Hook_CeLibLoadP, &o_CeLibLoadP));
    bool slc = lib && PatchSlot(lib, SLOT_CE_LIBLOADC, (void*)&Hook_CeLibLoadC, &o_CeLibLoadC);
    if (lib1) lib1->Release();
    if (lib) lib->Release();
    if (d1) d1->Release();
    if (d2) d2->Release();
    if (ok) InterlockedExchange(&g_ceOn, 1);
    Log("car exposure hooks %s (stream %s, library %s, library compute %s; %ld exposure pass PSOs already seen)",
        ok ? "installed" : "FAILED", s2 ? "yes" : "no", sl ? "yes" : "no", slc ? "yes" : "no", g_cePsoN);
}

void CeReport()
{
    if (!g_ceOn) return;
    LONG sets = InterlockedExchange(&g_cePsoSets, 0), passes = InterlockedExchange(&g_cePasses, 0);
    LONG writes = InterlockedExchange(&g_ceWrites, 0), notex = InterlockedExchange(&g_ceNoTex, 0);
    LONG stale = InterlockedExchange(&g_ceStale, 0), bybar = InterlockedExchange(&g_ceByBarrier, 0);
    LONG guess = InterlockedExchange(&g_ceByGuess, 0), eskip = InterlockedExchange(&g_ceEnhSkip, 0);
    // the textures the pass used these 5 s (2026-12-04: the game makes a new one at every live resize - only slots 1-3 were
    // shown, which looked as if the pass had been lost)
    char used[200] = "";
    int uo = 0;
    for (int i = 0; i < 8 && uo < 160; i++) {
        LONG n = InterlockedExchange(&g_ceTexPasses[i], 0);
        if (n) uo += sprintf_s(used + uo, sizeof(used) - uo, "%s#%d %ld passes, game's exposure %.6f", uo ? "; " : "", i + 1, n,
                               float(g_ceGameE[i]));
    }
    int q = GH_CE_TOTAL();
#if defined(GH_CE_ENHANCED) && defined(GH_CE_DIAG)
    for (LONG ti = 0; ti < g_ceTexN && ti < 8; ti++) {   // diag (11-17)
        char b[400];
        int o = sprintf_s(b, "car exposure diag (5s): texture #%ld barriers", ti + 1);
        LONG total = 0;
        for (int j = 0; j < 8; j++) {
            CeLayPair& e = g_ceLay[ti][j];
            LONG n = InterlockedExchange(&e.n, 0);
            if (n && o < 300) o += sprintf_s(b + o, sizeof(b) - o, " %ld->%ld x%ld", e.lb, e.la, n), total += n;
        }
        if (!total) continue;
        if (g_ceBufState == 2 && g_ceDiagN[ti]) {
            D3D12_RESOURCE_DESC rd = g_ceTex[ti]->GetDesc();
            UINT tb = CeTexelBytes(UINT(rd.Format));
            o += sprintf_s(b + o, sizeof(b) - o, " | texels at its last read:");
            for (UINT x = 0; x < rd.Width && x < 8 && o < 380; x++) {
                const uint8_t* p = g_ceRbMem + kCeDiagOff + size_t(ti) * 512 + size_t(x) * tb;
                float v;
                if (tb == 2) {
                    uint16_t h;
                    memcpy(&h, p, 2);
                    v = CeHalfToFloat(h);
                } else memcpy(&v, p, 4);
                o += sprintf_s(b + o, sizeof(b) - o, " %.6g", v);
            }
        }
        Log("%s", b);
    }
#endif
    if (!sets && !passes && !q) return;   // (nothing to say: no 3D view and nothing set)
    Log("car exposure (5s): %+.2f stops applied | exposure pass set %ld, read %ld (%ld ended at a barrier, %ld found by "
        "the barrier alone - FH6: without the PSO), no texture %ld, %ld skipped (layout unknown), %ld writes, %ld waited for a reading | %ld textures known, %ld PSOs "
        "| in use: %s | written %.6f",
        0.25f * float(q), sets, passes, bybar, guess, notex, eskip, writes, stale, g_ceTexN, g_cePsoN, used[0] ? used : "none",
        float(g_ceWritten));
}
