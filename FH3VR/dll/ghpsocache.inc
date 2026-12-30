// ghpsocache.inc - a shader (PSO) cache of the mod's own (FH3, 2026-12-13). Included by ghexpo_dx.inc before its PSO hooks.
//
// Why: on some PCs NVIDIA's driver keeps no shader cache for FH3 (a player since 1.5: the driver's file in the package's AC
// folder never grows, safe mode and no VR included; his driver reports shader cache support 0x73, no OS-managed caches),
// so every start compiles all ~7,400 of the game's pipelines again (2-3 minutes). The mod's pipeline library check
// (PsoLibProbe) showed a Direct3D 12 pipeline library works in FH3's sandbox on both PCs: stored, saved, read back and a
// PSO loaded from it in 0.03 ms instead of ~4-20 ms to compile.
//
// How: every graphics / compute PSO the game makes (Hook_XCreateGPS / Hook_XCreatePS / Hook_XCreateCPS, after
// depth_clamp has changed the desc) gets a 128-bit name from everything in its desc - the root signature by the hash of
// the blob it was made from (Hook_PcRootSig, early on the dummy device), the shaders by their bytes. The library is
// asked for that name first; Direct3D itself refuses a stored PSO whose desc does not match the request (E_INVALIDARG),
// so a missing or wrong entry only means a normal compile. A new PSO is stored. The library is saved to
// gh3vr_psocache.bin in the data folder (LocalState) once no new PSO has come for 8 s, through a temporary file. A file
// from another driver or GPU is refused by Direct3D: the cache starts empty again.
// gh3vr.ini [settings] pso_cache=1 turns it on (off by default since 2026-12-13).

namespace pc {
struct H128 {
    uint64_t a = 0xcbf29ce484222325ull, b = 0x84222325cbf29ce4ull;
    void add(const void* p, size_t n)
    {
        const uint8_t* s = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; i++) {
            a = (a ^ s[i]) * 0x100000001b3ull;
            b = (b ^ s[i]) * 0x100000001b3ull + 0x9e3779b97f4a7c15ull;
        }
    }
    void u(uint64_t v) { add(&v, sizeof(v)); }
    void f(float v) { add(&v, sizeof(v)); }
    void str(const char* s) { if (s) add(s, strlen(s) + 1); else u(0); }
};

SRWLOCK g_rsLock = SRWLOCK_INIT;
std::unordered_map<ID3D12RootSignature*, std::pair<uint64_t, uint64_t>> g_rs;   // root signature -> its blob's hash
using RootSigFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const void*, SIZE_T, REFIID, void**);
RootSigFn o_RootSig;

SRWLOCK g_lock = SRWLOCK_INIT;     // the library: load, store and save one at a time
int g_on = -1;                      // -1 not read yet, 0 off, 1 on
ID3D12Device* g_dev;                // the device the library belongs to (the game's)
ID3D12PipelineLibrary* g_lib;
ID3D12PipelineLibrary1* g_lib1;     // (stream descs)
std::vector<uint8_t> g_blob;        // the file it was made from: the library reads it, so it lives as long as the library
volatile LONG g_hits, g_stores, g_misses, g_skip, g_dirty;
volatile LONG64 g_lastStore;
LONG g_saves;
}   // namespace pc

HRESULT STDMETHODCALLTYPE Hook_PcRootSig(ID3D12Device* d, UINT node, const void* blob, SIZE_T size, REFIID riid, void** out)
{
    HRESULT hr = pc::o_RootSig(d, node, blob, size, riid, out);
    if (SUCCEEDED(hr) && blob && out && *out && riid == __uuidof(ID3D12RootSignature)) {
        pc::H128 h;
        h.add(blob, size);
        h.u(node);
        AcquireSRWLockExclusive(&pc::g_rsLock);
        pc::g_rs[static_cast<ID3D12RootSignature*>(*out)] = {h.a, h.b};   // (an address used again is a new root signature)
        ReleaseSRWLockExclusive(&pc::g_rsLock);
    }
    return hr;
}

namespace pc {
bool RootSig(H128& h, ID3D12RootSignature* rs)
{
    if (!rs) return h.u(0), true;
    AcquireSRWLockShared(&g_rsLock);
    auto it = g_rs.find(rs);
    bool ok = it != g_rs.end();
    if (ok) h.u(it->second.first), h.u(it->second.second);
    ReleaseSRWLockShared(&g_rsLock);
    return ok;
}
void Shader(H128& h, const D3D12_SHADER_BYTECODE& s)
{
    h.u(s.BytecodeLength);
    if (s.pShaderBytecode && s.BytecodeLength) h.add(s.pShaderBytecode, s.BytecodeLength);
}
void Blend(H128& h, const D3D12_BLEND_DESC& b)
{
    h.u(b.AlphaToCoverageEnable), h.u(b.IndependentBlendEnable);
    for (const auto& r : b.RenderTarget)
        h.u(r.BlendEnable), h.u(r.LogicOpEnable), h.u(r.SrcBlend), h.u(r.DestBlend), h.u(r.BlendOp), h.u(r.SrcBlendAlpha),
            h.u(r.DestBlendAlpha), h.u(r.BlendOpAlpha), h.u(r.LogicOp), h.u(r.RenderTargetWriteMask);
}
void Raster(H128& h, const D3D12_RASTERIZER_DESC& r)
{
    h.u(r.FillMode), h.u(r.CullMode), h.u(r.FrontCounterClockwise), h.u(uint32_t(r.DepthBias)), h.f(r.DepthBiasClamp),
        h.f(r.SlopeScaledDepthBias), h.u(r.DepthClipEnable), h.u(r.MultisampleEnable), h.u(r.AntialiasedLineEnable),
        h.u(r.ForcedSampleCount), h.u(r.ConservativeRaster);
}
void StencilOp(H128& h, const D3D12_DEPTH_STENCILOP_DESC& o)
{
    h.u(o.StencilFailOp), h.u(o.StencilDepthFailOp), h.u(o.StencilPassOp), h.u(o.StencilFunc);
}
void Depth(H128& h, const D3D12_DEPTH_STENCIL_DESC& d)
{
    h.u(d.DepthEnable), h.u(d.DepthWriteMask), h.u(d.DepthFunc), h.u(d.StencilEnable), h.u(d.StencilReadMask),
        h.u(d.StencilWriteMask);
    StencilOp(h, d.FrontFace), StencilOp(h, d.BackFace);
}
void Depth1(H128& h, const D3D12_DEPTH_STENCIL_DESC1& d)
{
    h.u(d.DepthEnable), h.u(d.DepthWriteMask), h.u(d.DepthFunc), h.u(d.StencilEnable), h.u(d.StencilReadMask),
        h.u(d.StencilWriteMask), h.u(d.DepthBoundsTestEnable);
    StencilOp(h, d.FrontFace), StencilOp(h, d.BackFace);
}
void Layout(H128& h, const D3D12_INPUT_LAYOUT_DESC& l)
{
    h.u(l.NumElements);
    for (UINT i = 0; l.pInputElementDescs && i < l.NumElements; i++) {
        const auto& e = l.pInputElementDescs[i];
        h.str(e.SemanticName), h.u(e.SemanticIndex), h.u(e.Format), h.u(e.InputSlot), h.u(e.AlignedByteOffset),
            h.u(e.InputSlotClass), h.u(e.InstanceDataStepRate);
    }
}
void StreamOut(H128& h, const D3D12_STREAM_OUTPUT_DESC& s)
{
    h.u(s.NumEntries), h.u(s.NumStrides), h.u(s.RasterizedStream);
    for (UINT i = 0; s.pSODeclaration && i < s.NumEntries; i++) {
        const auto& e = s.pSODeclaration[i];
        h.u(e.Stream), h.str(e.SemanticName), h.u(e.SemanticIndex), h.u(e.StartComponent), h.u(e.ComponentCount), h.u(e.OutputSlot);
    }
    for (UINT i = 0; s.pBufferStrides && i < s.NumStrides; i++) h.u(s.pBufferStrides[i]);
}
void Rtv(H128& h, UINT n, const DXGI_FORMAT* f)
{
    h.u(n);
    for (UINT i = 0; i < 8; i++) h.u(i < n ? f[i] : 0);
}
void Name(const H128& h, char kind, wchar_t (&name)[40])
{
    swprintf_s(name, L"%c%016llx%016llx", kind, (unsigned long long)h.a, (unsigned long long)h.b);
}

bool KeyGfx(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, wchar_t (&name)[40])
{
    if (d->CachedPSO.pCachedBlob && d->CachedPSO.CachedBlobSizeInBytes) return false;   // (the game's own cache: leave it)
    H128 h;
    if (!RootSig(h, d->pRootSignature)) return false;
    Shader(h, d->VS), Shader(h, d->PS), Shader(h, d->DS), Shader(h, d->HS), Shader(h, d->GS);
    StreamOut(h, d->StreamOutput), Blend(h, d->BlendState), h.u(d->SampleMask), Raster(h, d->RasterizerState), Depth(h, d->DepthStencilState);
    Layout(h, d->InputLayout), h.u(d->IBStripCutValue), h.u(d->PrimitiveTopologyType), Rtv(h, d->NumRenderTargets, d->RTVFormats);
    h.u(d->DSVFormat), h.u(d->SampleDesc.Count), h.u(d->SampleDesc.Quality), h.u(d->NodeMask), h.u(d->Flags);
    Name(h, L'g', name);
    return true;
}
bool KeyCompute(const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, wchar_t (&name)[40])
{
    if (d->CachedPSO.pCachedBlob && d->CachedPSO.CachedBlobSizeInBytes) return false;
    H128 h;
    if (!RootSig(h, d->pRootSignature)) return false;
    Shader(h, d->CS), h.u(d->NodeMask), h.u(d->Flags);
    Name(h, L'c', name);
    return true;
}
bool KeyStream(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, wchar_t (&name)[40])
{
    size_t at[64];
    if (!StreamWalk(sd, at)) return false;
    const uint8_t* p = static_cast<const uint8_t*>(sd->pPipelineStateSubobjectStream);
    H128 h;
    for (UINT t = 0; t < 64; t++) {
        if (!at[t]) continue;
        const uint8_t* s = p + at[t] - 1;
        h.u(t + 1000);   // (which subobjects are there counts too)
        switch (t) {
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: {
            ID3D12RootSignature* rs;
            memcpy(&rs, s, sizeof(rs));
            if (!RootSig(h, rs)) return false;
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
            Shader(h, *reinterpret_cast<const D3D12_SHADER_BYTECODE*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_STREAM_OUTPUT: StreamOut(h, *reinterpret_cast<const D3D12_STREAM_OUTPUT_DESC*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: Blend(h, *reinterpret_cast<const D3D12_BLEND_DESC*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY:
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: {
            uint32_t v;
            memcpy(&v, s, 4);
            h.u(v);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: Raster(h, *reinterpret_cast<const D3D12_RASTERIZER_DESC*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: Depth(h, *reinterpret_cast<const D3D12_DEPTH_STENCIL_DESC*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: Depth1(h, *reinterpret_cast<const D3D12_DEPTH_STENCIL_DESC1*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: Layout(h, *reinterpret_cast<const D3D12_INPUT_LAYOUT_DESC*>(s)); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: {
            const auto& r = *reinterpret_cast<const D3D12_RT_FORMAT_ARRAY*>(s);
            Rtv(h, r.NumRenderTargets, r.RTFormats);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: {
            const auto& q = *reinterpret_cast<const DXGI_SAMPLE_DESC*>(s);
            h.u(q.Count), h.u(q.Quality);
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: {
            const auto& c = *reinterpret_cast<const D3D12_CACHED_PIPELINE_STATE*>(s);
            if (c.pCachedBlob && c.CachedBlobSizeInBytes) return false;
            break;
        }
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
            const auto& v = *reinterpret_cast<const D3D12_VIEW_INSTANCING_DESC*>(s);
            h.u(v.ViewInstanceCount), h.u(v.Flags);
            for (UINT i = 0; v.pViewInstanceLocations && i < v.ViewInstanceCount; i++)
                h.u(v.pViewInstanceLocations[i].ViewportArrayIndex), h.u(v.pViewInstanceLocations[i].RenderTargetArrayIndex);
            break;
        }
        default: return false;
        }
    }
    Name(h, L's', name);
    return true;
}

void SaveNow(bool force)
{
    if (!g_lib) return;
    if (!force && (!g_dirty || GetTickCount64() - ULONGLONG(g_lastStore) < 8000)) return;
    AcquireSRWLockExclusive(&g_lock);
    InterlockedExchange(&g_dirty, 0);
    SIZE_T n = g_lib->GetSerializedSize();
    std::vector<uint8_t> buf(n);
    HRESULT hr = n ? g_lib->Serialize(buf.data(), n) : E_FAIL;
    ReleaseSRWLockExclusive(&g_lock);
    if (FAILED(hr)) {
        Log("pso cache: could not save the library (0x%08lx)", hr);
        return;
    }
    wchar_t path[MAX_PATH], tmp[MAX_PATH];
    XrDataFile(path, L"gh3vr_psocache.bin");
    swprintf_s(tmp, L"%s.tmp", path);
    HANDLE h = CreateFileW(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    bool ok = false;
    if (h != INVALID_HANDLE_VALUE) {
        DWORD w = 0;
        ok = WriteFile(h, buf.data(), DWORD(n), &w, nullptr) && w == n;
        CloseHandle(h);
    }
    ok = ok && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(tmp);
    if (++g_saves <= 20 || !ok)
        Log("pso cache: %s %.1f MB (%ld pipelines stored this session, %ld loaded from it)", ok ? "saved" : "COULD NOT save",
            double(n) / 1048576.0, long(g_stores), long(g_hits));
}
DWORD WINAPI SaveThread(void*)
{
    for (;;) {
        Sleep(2000);
        SaveNow(false);
    }
}

// the library, made on the first PSO of the game's device (false: no cache for this call)
bool Ready(ID3D12Device* dev)
{
    if (g_on == 0) return false;
    if (g_on == 1) return dev == g_dev;
    AcquireSRWLockExclusive(&g_lock);
    if (g_on < 0) {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        g_on = GetPrivateProfileIntW(L"settings", L"pso_cache", 0, ini) ? 1 : 0;   // (off by default 2026-12-13: a player's slow starts were the game's own - a graphics preset change fixed them)
        ID3D12Device1* d1 = nullptr;
        if (g_on && FAILED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) g_on = 0;
        if (g_on) {
            wchar_t path[MAX_PATH];
            XrDataFile(path, L"gh3vr_psocache.bin");
            HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                LARGE_INTEGER sz{};
                if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (2ll << 30)) {
                    g_blob.resize(size_t(sz.QuadPart));
                    DWORD r = 0;
                    if (!ReadFile(h, g_blob.data(), DWORD(g_blob.size()), &r, nullptr) || r != g_blob.size()) g_blob.clear();
                }
                CloseHandle(h);
            }
            HRESULT hr = E_FAIL;
            if (!g_blob.empty()) {
                hr = d1->CreatePipelineLibrary(g_blob.data(), g_blob.size(), IID_PPV_ARGS(&g_lib));
                Log("pso cache: %s (%.1f MB, 0x%08lx)%s", SUCCEEDED(hr) ? "loaded the mod's shader cache" : "the saved shader cache does not fit "
                    "this driver / GPU - starting a new one", double(g_blob.size()) / 1048576.0, hr,
                    hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH ? " (driver changed)" : hr == D3D12_ERROR_ADAPTER_NOT_FOUND ? " (GPU changed)" : "");
            }
            if (FAILED(hr)) {
                g_blob.clear();
                g_blob.shrink_to_fit();
                hr = d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&g_lib));
                if (FAILED(hr)) Log("pso cache: OFF - could not make a pipeline library (0x%08lx)", hr), g_on = 0, g_lib = nullptr;
                else Log("pso cache: a new shader cache (gh3vr_psocache.bin) - this start compiles and stores, the next loads");
            }
            if (g_lib) {
                g_lib->QueryInterface(IID_PPV_ARGS(&g_lib1));   // (only for stream descs; may be missing)
                g_dev = dev;
                CloseHandle(CreateThread(nullptr, 0, SaveThread, nullptr, 0, nullptr));
            }
        } else Log("pso cache: off (pso_cache=0)");
        if (d1) d1->Release();
    }
    bool ok = g_on == 1 && dev == g_dev;
    ReleaseSRWLockExclusive(&g_lock);
    return ok;
}

void Stored(HRESULT hs)
{
    if (SUCCEEDED(hs)) {
        InterlockedIncrement(&g_stores);
        InterlockedExchange(&g_dirty, 1);
        InterlockedExchange64(&g_lastStore, LONG64(GetTickCount64()));
    }
}

template <typename Make>
HRESULT Gfx(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID riid, void** out, Make make)
{
    wchar_t name[40];
    if (!d || !out || riid != __uuidof(ID3D12PipelineState) || !Ready(dev) || !KeyGfx(d, name)) {
        if (g_on == 1) InterlockedIncrement(&g_skip);
        return make();
    }
    AcquireSRWLockExclusive(&g_lock);
    HRESULT hr = g_lib->LoadGraphicsPipeline(name, d, riid, out);
    ReleaseSRWLockExclusive(&g_lock);
    if (SUCCEEDED(hr)) return InterlockedIncrement(&g_hits), hr;
    InterlockedIncrement(&g_misses);
    hr = make();
    if (SUCCEEDED(hr) && *out) {
        AcquireSRWLockExclusive(&g_lock);
        HRESULT hs = g_lib->StorePipeline(name, static_cast<ID3D12PipelineState*>(*out));
        ReleaseSRWLockExclusive(&g_lock);
        Stored(hs);
    }
    return hr;
}
template <typename Make>
HRESULT Compute(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid, void** out, Make make)
{
    wchar_t name[40];
    if (!d || !out || riid != __uuidof(ID3D12PipelineState) || !Ready(dev) || !KeyCompute(d, name)) {
        if (g_on == 1) InterlockedIncrement(&g_skip);
        return make();
    }
    AcquireSRWLockExclusive(&g_lock);
    HRESULT hr = g_lib->LoadComputePipeline(name, d, riid, out);
    ReleaseSRWLockExclusive(&g_lock);
    if (SUCCEEDED(hr)) return InterlockedIncrement(&g_hits), hr;
    InterlockedIncrement(&g_misses);
    hr = make();
    if (SUCCEEDED(hr) && *out) {
        AcquireSRWLockExclusive(&g_lock);
        HRESULT hs = g_lib->StorePipeline(name, static_cast<ID3D12PipelineState*>(*out));
        ReleaseSRWLockExclusive(&g_lock);
        Stored(hs);
    }
    return hr;
}
template <typename Make>
HRESULT Stream(ID3D12Device* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* sd, REFIID riid, void** out, Make make)
{
    wchar_t name[40];
    if (!sd || !out || riid != __uuidof(ID3D12PipelineState) || !Ready(dev) || !g_lib1 || !KeyStream(sd, name)) {
        if (g_on == 1) InterlockedIncrement(&g_skip);
        return make();
    }
    AcquireSRWLockExclusive(&g_lock);
    HRESULT hr = g_lib1->LoadPipeline(name, sd, riid, out);
    ReleaseSRWLockExclusive(&g_lock);
    if (SUCCEEDED(hr)) return InterlockedIncrement(&g_hits), hr;
    InterlockedIncrement(&g_misses);
    hr = make();
    if (SUCCEEDED(hr) && *out) {
        AcquireSRWLockExclusive(&g_lock);
        HRESULT hs = g_lib->StorePipeline(name, static_cast<ID3D12PipelineState*>(*out));
        ReleaseSRWLockExclusive(&g_lock);
        Stored(hs);
    }
    return hr;
}
}   // namespace pc

// DxLoadReport: the cache's part of the load line
void PsoCacheReport()
{
    if (pc::g_on != 1) return;
    Log("pso cache: %ld loaded from the mod's cache, %ld compiled (%ld stored), %ld not cacheable", long(pc::g_hits),
        long(pc::g_misses), long(pc::g_stores), long(pc::g_skip));
}
