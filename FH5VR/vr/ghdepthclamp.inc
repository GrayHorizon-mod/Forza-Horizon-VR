// ghdepthclamp.inc - depth_clamp, shared by the GrayHorizon mods (FH3 / FH4 / FH5 / FH6). Included into dxhook.cpp after
// PatchSlot; needs Log() and XrSettingsPath().
//
// 2026-11-17 (found in FH5, GrayHorizon: "it's perfect"): the VR near plane had been lowered to 1 cm (near_clip, 11-07) so the
// car body was not sliced when the head came close to a pillar or the door. That starved FAR depth precision: thin stripes
// on distant shadowed rock, slanted opposite per eye and sliding with the head (FH5 renders reversed-Z D32_FLOAT, so the
// loss is downstream - a half-precision depth copy or shader math). depth_clamp=1 makes every graphics PSO with
// DepthClipEnable = FALSE: geometry nearer than the near plane is drawn with its depth clamped to the near value instead of
// being cut off. The near plane then stays the game's own (near_clip default 0 with the clamp) and every pass that reads
// depth sees what it sees on the flat screen.
//
// PSOs are built while the game loads, so this is decided once, before the game makes its device: [settings] depth_clamp
// (default 1). A pipeline library holds what the game stored; a changed desc is refused there (E_INVALIDARG) and the
// game builds that PSO afresh through the create calls, where it is changed too.

bool g_dcOn;
volatile LONG g_dcMade, g_dcLib, g_dcLibFail, g_dcOdd, g_dcRefused;

bool DcWanted()
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    return GetPrivateProfileIntW(L"settings", L"depth_clamp", 1, ini) != 0;
}

void DcCount(volatile LONG& c, const char* what)
{
    LONG n = InterlockedIncrement(&c);
    if (n == 1 || n == 1000 || n == 10000) Log("depth clamp: %ld %s", n, what);
}

// a graphics stream with depth clip off, in buf (false: no change needed, compute, or a layout not understood - then the
// game's own stream is used). Each subobject: type, then the inner struct at its own alignment, padded to a pointer's size
// (d3dx12's layout).
// See-through draws keep their depth clip (2026-12-17, GrayHorizon's FH5: route chevrons on the road under the car showed through
// the floor and his legs when he looked down, and flashed over the dash ahead): blended, depth-tested, no depth write. The
// chevron strips reach under the car to the camera; clamped, their nearest triangles were drawn at the near depth, in
// front of the whole cockpit. The clamp is for what writes depth (the car body, its pillars and doors).
bool DcSeeThrough(BOOL depthOn, D3D12_DEPTH_WRITE_MASK write, BOOL blend0)
{
    return depthOn && write == D3D12_DEPTH_WRITE_MASK_ZERO && blend0;
}
volatile LONG g_dcSeeThrough;
bool DcStream(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, std::vector<uint8_t>& buf, D3D12_PIPELINE_STATE_STREAM_DESC& out)
{
    if (!sd || !sd->pPipelineStateSubobjectStream || !sd->SizeInBytes) return false;
    const uint8_t* p = static_cast<const uint8_t*>(sd->pPipelineStateSubobjectStream);
    size_t n = sd->SizeInBytes, o = 0;
    auto al = [](size_t x, size_t a) { return (x + a - 1) & ~(a - 1); };
    bool graphics = false;
    size_t rast = 0, cache = 0;
    UINT rastType = 0;
    BOOL depthOn = TRUE, blend0 = FALSE;   // (the defaults when the stream has no such subobject)
    D3D12_DEPTH_WRITE_MASK depthWrite = D3D12_DEPTH_WRITE_MASK_ALL;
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
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: sz = sizeof(D3D12_RASTERIZER_DESC1), alg = alignof(D3D12_RASTERIZER_DESC1); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: sz = sizeof(D3D12_RASTERIZER_DESC2), alg = alignof(D3D12_RASTERIZER_DESC2); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: sz = sizeof(D3D12_DEPTH_STENCIL_DESC), alg = alignof(D3D12_DEPTH_STENCIL_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: sz = sizeof(D3D12_DEPTH_STENCIL_DESC1), alg = alignof(D3D12_DEPTH_STENCIL_DESC1); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: sz = sizeof(D3D12_DEPTH_STENCIL_DESC2), alg = alignof(D3D12_DEPTH_STENCIL_DESC2); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: sz = sizeof(D3D12_INPUT_LAYOUT_DESC), alg = alignof(D3D12_INPUT_LAYOUT_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: sz = sizeof(D3D12_RT_FORMAT_ARRAY), alg = alignof(D3D12_RT_FORMAT_ARRAY); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: sz = sizeof(DXGI_SAMPLE_DESC), alg = alignof(DXGI_SAMPLE_DESC); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO: sz = sizeof(D3D12_CACHED_PIPELINE_STATE), alg = alignof(D3D12_CACHED_PIPELINE_STATE); break;
        case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: sz = sizeof(D3D12_VIEW_INSTANCING_DESC), alg = alignof(D3D12_VIEW_INSTANCING_DESC); break;
        default: DcCount(g_dcOdd, "PSO stream(s) with a subobject not understood - left with depth clip"); return false;
        }
        size_t in = al(o + 4, alg);
        if (in + sz > n) return false;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS) {
            D3D12_SHADER_BYTECODE bc;
            memcpy(&bc, p + in, sizeof(bc));
            if (bc.pShaderBytecode) graphics = true;
        }
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1 ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2)
            rast = in, rastType = type;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO) cache = in;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL || type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1 ||
            type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2) {   // (all three start DepthEnable, DepthWriteMask)
            memcpy(&depthOn, p + in, sizeof(BOOL));
            memcpy(&depthWrite, p + in + sizeof(BOOL), sizeof(depthWrite));
        }
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND) blend0 = reinterpret_cast<const D3D12_BLEND_DESC*>(p + in)->RenderTarget[0].BlendEnable;
        o = al(in + sz, sizeof(void*));
    }
    if (!graphics) return false;
    if (DcSeeThrough(depthOn, depthWrite, blend0)) {
        DcCount(g_dcSeeThrough, "see-through graphics PSO(s) (blended, no depth write) left with depth clip");
        return false;
    }
    if (rast) {   // read through the right struct (DESC1 / DESC2 have a float DepthBias)
        BOOL clip;
        if (rastType == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) clip = reinterpret_cast<const D3D12_RASTERIZER_DESC*>(p + rast)->DepthClipEnable;
        else if (rastType == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) clip = reinterpret_cast<const D3D12_RASTERIZER_DESC1*>(p + rast)->DepthClipEnable;
        else clip = reinterpret_cast<const D3D12_RASTERIZER_DESC2*>(p + rast)->DepthClipEnable;
        if (!clip) return false;
    }
    size_t total = al(n, sizeof(void*));
    size_t extra = rast ? 0 : al(al(4, alignof(D3D12_RASTERIZER_DESC)) + sizeof(D3D12_RASTERIZER_DESC), sizeof(void*));
    buf.assign(total + extra, 0);
    memcpy(buf.data(), p, n);
    uint8_t* q = buf.data();
    if (rast) {
        if (rastType == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER) reinterpret_cast<D3D12_RASTERIZER_DESC*>(q + rast)->DepthClipEnable = FALSE;
        else if (rastType == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1) reinterpret_cast<D3D12_RASTERIZER_DESC1*>(q + rast)->DepthClipEnable = FALSE;
        else reinterpret_cast<D3D12_RASTERIZER_DESC2*>(q + rast)->DepthClipEnable = FALSE;
    } else {   // no rasterizer subobject = the default one (depth clip on): add ours
        UINT t = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
        memcpy(q + total, &t, 4);
        D3D12_RASTERIZER_DESC r = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, D3D12_DEFAULT_DEPTH_BIAS,
                                   D3D12_DEFAULT_DEPTH_BIAS_CLAMP, D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS, FALSE, FALSE, FALSE, 0,
                                   D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
        memcpy(q + total + al(4, alignof(D3D12_RASTERIZER_DESC)), &r, sizeof(r));
    }
    if (cache) {   // a driver blob made for the old desc would not match any more
        auto* c = reinterpret_cast<D3D12_CACHED_PIPELINE_STATE*>(q + cache);
        c->pCachedBlob = nullptr;
        c->CachedBlobSizeInBytes = 0;
    }
    out.pPipelineStateSubobjectStream = q;
    out.SizeInBytes = buf.size();
    return true;
}

bool DcClassic(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, D3D12_GRAPHICS_PIPELINE_STATE_DESC& out)
{
    if (!d || !d->VS.pShaderBytecode || !d->RasterizerState.DepthClipEnable) return false;
    if (DcSeeThrough(d->DepthStencilState.DepthEnable, d->DepthStencilState.DepthWriteMask, d->BlendState.RenderTarget[0].BlendEnable)) {
        DcCount(g_dcSeeThrough, "see-through graphics PSO(s) (blended, no depth write) left with depth clip");
        return false;
    }
    out = *d;
    out.RasterizerState.DepthClipEnable = FALSE;
    out.CachedPSO = {};
    return true;
}

// The game's call, made with the changed stream / desc when there is one. lib: a pipeline library load - its refusal is
// passed on (the game then builds the PSO afresh); a refused create falls back to the game's own desc.
template <typename Call>
HRESULT DcStreamCall(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, bool lib, Call call)
{
    if (g_dcOn) {
        std::vector<uint8_t> buf;
        D3D12_PIPELINE_STATE_STREAM_DESC m;
        if (DcStream(sd, buf, m)) {
            HRESULT hr = call(&m);
            if (SUCCEEDED(hr)) {
                DcCount(lib ? g_dcLib : g_dcMade, lib ? "graphics PSO(s) loaded from the game's library without depth clip"
                                                      : "graphics PSO(s) made without depth clip");
                return hr;
            }
            if (lib) {
                DcCount(g_dcLibFail, "library load(s) refused for the changed desc (the game builds those afresh)");
                return hr;
            }
            Log("depth clamp: a changed PSO stream was refused (0x%08lx) - the game's own used", hr);
        }
    }
    return call(sd);
}

template <typename Call>
HRESULT DcClassicCall(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, bool lib, Call call)
{
    if (g_dcOn) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC m;
        if (DcClassic(d, m)) {
            HRESULT hr = call(&m);
            if (SUCCEEDED(hr)) {
                DcCount(lib ? g_dcLib : g_dcMade, lib ? "graphics PSO(s) loaded from the game's library without depth clip"
                                                      : "graphics PSO(s) made without depth clip");
                return hr;
            }
            if (lib) {
                DcCount(g_dcLibFail, "library load(s) refused for the changed desc (the game builds those afresh)");
                return hr;
            }
            // refused (FH4 11-17: ~525 at load, then one every 5 s): the game's own desc, and what it was - the first 6 in full
            HRESULT own = call(d);
            LONG n = InterlockedIncrement(&g_dcRefused);
            if (n <= 6) {
                void* fr[12] = {};
                USHORT nf = CaptureStackBackTrace(1, 12, fr, nullptr);
                char who[200] = "?";
                HMODULE self = nullptr, m = nullptr;
                GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCWSTR>(&DcClassic), &self);
                for (USHORT i = 0; i < nf; i++) {   // the first caller outside this DLL and d3d12
                    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                            static_cast<LPCWSTR>(fr[i]), &m) || m == self) continue;
                    char path[MAX_PATH];
                    GetModuleFileNameA(m, path, MAX_PATH);
                    const char* b = strrchr(path, '\\');
                    b = b ? b + 1 : path;
                    if (!_strnicmp(b, "d3d12", 5)) continue;
                    sprintf_s(who, "%s+0x%llx", b, (unsigned long long)(reinterpret_cast<uintptr_t>(fr[i]) - reinterpret_cast<uintptr_t>(m)));
                    break;
                }
                const auto& r = d->RasterizerState;
                Log("depth clamp: refused #%ld (0x%08lx), the game's own desc 0x%08lx | from %s | VS %zu PS %zu GS %zu HS %zu DS %zu bytes, "
                    "RTs %u (fmt0 %d) DSV fmt %d, depth %d, fill %d cull %d, cons %d, forced %u, samples %u, cache %zu, flags 0x%x, node 0x%x",
                    n, hr, own, who, d->VS.BytecodeLength, d->PS.BytecodeLength, d->GS.BytecodeLength, d->HS.BytecodeLength,
                    d->DS.BytecodeLength, d->NumRenderTargets, d->RTVFormats[0], d->DSVFormat, d->DepthStencilState.DepthEnable,
                    r.FillMode, r.CullMode, r.ConservativeRaster, r.ForcedSampleCount, d->SampleDesc.Count, d->CachedPSO.CachedBlobSizeInBytes,
                    d->Flags, d->NodeMask);
            } else if (n == 100 || n == 1000) Log("depth clamp: %ld refused descs so far", n);
            return own;
        }
    }
    return call(d);
}

// (dxhook.cpp, outside its anonymous namespace: bool DxDepthClamp() { return g_dcOn; } - camhook's near plane default)
