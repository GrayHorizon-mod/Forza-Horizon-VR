// GrayHorizon frame recorder (frame_recorder=1 in the ini; GrayHorizon 2026-12-11: white strobes in the RIGHT eye - "usually a
// white dot towards the center, sometimes larger"). Included by xrhook.cpp after ghwarp.inc. Off by default.
// v3: every pixel is checked on the GPU. For each eye image - the right one as CopyBackBuffer finished it (raw R: what the
// headset gets for that eye) and the left one after the warp wrote into it (final L) - a compute shader writes per 16x16
// tile the brightest pixel and how much brighter it got than in that eye's previous image (both 0..255). The tile map
// (~60k values) is read back a few frames later, no stall. A FLASH is a tile that went near white with a big jump and
// went back down in the next image of the same eye: a one-frame dot anywhere in the picture, however small.
// Output: <game folder>\gh4vr_frames.csv, one line per image (and the flash's tile box); the 5 s log line counts them.
// (v1 grid / v2 lines missed them: 2026-12-11)
namespace fr {

enum Kind { RAW_L, RAW_R, FINAL_L, kKinds };
const char* const kKindName[kKinds] = {"raw L", "raw R", "final L"};
constexpr int kSlots = 48, kTile = 16;
constexpr UINT kMaxTiles = 300 * 300;              // up to 4800x4800 images
constexpr UINT kSlotBytes = kMaxTiles * 4;         // (a multiple of 512)

const char kCs[] = R"(
Texture2D<float4> cur : register(t0);
Texture2D<float4> prv : register(t1);
RWBuffer<uint> outb : register(u0);
cbuffer C : register(b0) { uint W, H, TX; };
groupshared uint gm[256];
groupshared uint gd[256];
[numthreads(16, 16, 1)]
void CS(uint3 g : SV_GroupID, uint3 t : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
    uint2 p = g.xy * 16 + t.xy;
    uint l = 0, d = 0;
    if (p.x < W && p.y < H) {
        float lc = dot(cur[p].rgb, float3(0.2126, 0.7152, 0.0722));
        float lq = dot(prv[p].rgb, float3(0.2126, 0.7152, 0.0722));
        l = uint(saturate(lc) * 255.0 + 0.5);
        d = uint(saturate(lc - lq) * 255.0 + 0.5);
    }
    gm[gi] = l;
    gd[gi] = d;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) {
            gm[gi] = max(gm[gi], gm[gi + s]);
            gd[gi] = max(gd[gi], gd[gi + s]);
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0) outb[g.y * TX + g.x] = gm[0] | (gd[0] << 8);
}
)";

struct Slot {
    UINT64 fence;      // 0 = free, ~0 = recorded, not yet signalled
    int kind;
    unsigned frameNo;
    LONGLONG qpc;
    int flags;         // 1 warped pair, 2 half rate, 4 plain views, 8 3D menu screen
    UINT tx, ty;       // tiles
    long dlss, taa, vrsWrong;
    UINT64 desync;
};
bool g_on, g_init;
ID3D12RootSignature* g_rs;
ID3D12PipelineState* g_pso;
ID3D12DescriptorHeap* g_heap;
UINT g_inc;
ID3D12Resource *g_rb, *g_uav, *g_prev[kKinds];
bool g_prevHave[kKinds];
uint8_t* g_map;
Slot g_slot[kSlots];
int g_next;
FILE* g_csv;
LONGLONG g_q0, g_qf;
// the previous image's tiles per kind (luma, jump), to tell a one-frame flash from something that stays
std::vector<uint16_t> g_last[kKinds];
Slot g_lastSlot[kKinds];
bool g_lastHave[kKinds];
long g_flashes[kKinds], g_samples, g_skipped;
UINT64 g_bytes;

DXGI_FORMAT Typed(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default: return f;
    }
}

bool Init()
{
    g_init = true;
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    if (!GetPrivateProfileIntW(L"settings", L"frame_recorder", 0, ini)) return false;
    ID3DBlob *cs = nullptr, *err = nullptr, *rsb = nullptr;
    if (FAILED(D3DCompile(kCs, sizeof(kCs) - 1, nullptr, nullptr, nullptr, "CS", "cs_5_0", 0, 0, &cs, &err))) {
        Log("frame recorder: shader compile failed: %s - off", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 2}};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 3};
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {2, ranges};
    D3D12_ROOT_SIGNATURE_DESC rsd{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    HRESULT hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err);
    if (SUCCEEDED(hr)) hr = g_dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&g_rs));
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = g_rs;
    cd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    if (SUCCEEDED(hr)) hr = g_dev->CreateComputePipelineState(&cd, IID_PPV_ARGS(&g_pso));
    D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, UINT(kSlots * 3), D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    if (SUCCEEDED(hr)) hr = g_dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_heap));
    D3D12_HEAP_PROPERTIES dp{D3D12_HEAP_TYPE_DEFAULT}, rp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Width = kSlotBytes;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (SUCCEEDED(hr)) hr = g_dev->CreateCommittedResource(&dp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&g_uav));
    bd.Width = UINT64(kSlotBytes) * kSlots;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (SUCCEEDED(hr)) hr = g_dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&g_rb));
    if (SUCCEEDED(hr)) hr = g_rb->Map(0, nullptr, reinterpret_cast<void**>(&g_map));
    if (FAILED(hr)) {
        Log("frame recorder: GPU setup failed 0x%08x - off", hr);
        return false;
    }
    g_inc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_self, path, MAX_PATH);
    if (wchar_t* s = wcsrchr(path, L'\\')) s[1] = 0;
    wcscat_s(path, L"gh4vr_frames.csv");
    g_csv = _wfsopen(path, L"w", _SH_DENYWR);
    if (!g_csv) {
        Log("frame recorder: could not open %ls - off", path);
        return false;
    }
    setvbuf(g_csv, nullptr, _IOFBF, 1 << 20);
    LARGE_INTEGER f, q;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q);
    g_qf = f.QuadPart, g_q0 = q.QuadPart;
    fprintf(g_csv, "ms,what,frame,bright_tiles,jump_tiles,flash_tiles,flash_box,flash_peak,warped,half,plain,menu,dlss_resets,taa_resets,vrs_wrong,desyncs\n");
    Log("frame recorder: ON (v3) - every pixel of the right eye (raw) and the shown left eye (after the warp), 16x16 tiles, into %ls", path);
    return true;
}

// Record the check of image `img` (state RENDER_TARGET) into the open g_list - at the END of a list (sets its own heap).
void Take(ID3D12Resource* img, int kind, unsigned frameNo, int flags)
{
    if (!g_init) g_on = Init();
    if (!g_on || !img || kind == RAW_L) return;   // (raw L: the left eye before the warp - not what is shown)
    Slot& s = g_slot[g_next];
    if (s.fence) {
        g_skipped++;
        return;
    }
    D3D12_RESOURCE_DESC d = img->GetDesc();
    UINT tx = UINT((d.Width + kTile - 1) / kTile), ty = (d.Height + kTile - 1) / kTile;
    if (UINT64(tx) * ty > kMaxTiles) return;
    ID3D12Resource*& prev = g_prev[kind];
    if (prev) {
        D3D12_RESOURCE_DESC pd = prev->GetDesc();
        if (pd.Width != d.Width || pd.Height != d.Height || pd.Format != d.Format) prev->Release(), prev = nullptr;
    }
    if (!prev) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = d;
        td.MipLevels = 1, td.DepthOrArraySize = 1, td.SampleDesc = {1, 0}, td.Flags = D3D12_RESOURCE_FLAG_NONE;
        if (FAILED(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&prev)))) {
            prev = nullptr;
            return;
        }
        g_prevHave[kind] = false;
        g_lastHave[kind] = false;
    }
    // descriptors of this slot: current image, previous image, tile buffer
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_heap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(g_next) * 3 * g_inc;
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = Typed(d.Format);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    g_dev->CreateShaderResourceView(img, &sv, h);
    h.ptr += g_inc;
    g_dev->CreateShaderResourceView(g_prevHave[kind] ? prev : img, &sv, h);   // (first image: against itself, no jumps)
    h.ptr += g_inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.Format = DXGI_FORMAT_R32_UINT;
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.NumElements = kMaxTiles;
    g_dev->CreateUnorderedAccessView(g_uav, nullptr, &uv, h);
    D3D12_GPU_DESCRIPTOR_HANDLE gh = g_heap->GetGPUDescriptorHandleForHeapStart();
    gh.ptr += UINT64(g_next) * 3 * g_inc;

    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Barrier(img, D3D12_RESOURCE_STATE_RENDER_TARGET, kSrv);
    if (g_prevHave[kind]) Barrier(prev, D3D12_RESOURCE_STATE_COPY_DEST, kSrv);
    g_list->SetDescriptorHeaps(1, &g_heap);
    g_list->SetComputeRootSignature(g_rs);
    g_list->SetPipelineState(g_pso);
    UINT c[3] = {UINT(d.Width), d.Height, tx};
    g_list->SetComputeRoot32BitConstants(0, 3, c, 0);
    g_list->SetComputeRootDescriptorTable(1, gh);
    g_list->Dispatch(tx, ty, 1);
    // the tile map to this slot's readback space
    D3D12_RESOURCE_BARRIER ub{};
    ub.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    ub.UAV.pResource = g_uav;
    g_list->ResourceBarrier(1, &ub);
    Barrier(g_uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    g_list->CopyBufferRegion(g_rb, UINT64(g_next) * kSlotBytes, g_uav, 0, UINT64(tx) * ty * 4);
    Barrier(g_uav, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    // this image becomes the next one's "previous"
    if (g_prevHave[kind]) Barrier(prev, kSrv, D3D12_RESOURCE_STATE_COPY_DEST);
    Barrier(img, kSrv, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dl{prev, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, sl{img, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dl.SubresourceIndex = sl.SubresourceIndex = 0;
    g_list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    Barrier(img, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_prevHave[kind] = true;

    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    long cn[3] = {};
    DxFrCounters(cn);
    s.kind = kind, s.frameNo = frameNo, s.qpc = q.QuadPart, s.flags = flags, s.tx = tx, s.ty = ty;
    s.dlss = cn[0], s.taa = cn[1], s.vrsWrong = cn[2], s.desync = g_desync;
    s.fence = ~0ull;
    g_next = (g_next + 1) % kSlots;
}
void Signaled(UINT64 value)
{
    if (!g_on) return;
    for (Slot& s : g_slot)
        if (s.fence == ~0ull) s.fence = value;
}
void WriteLine(const Slot& s, int bright, int jumps, int flash, int x0, int y0, int x1, int y1, int peak)
{
    char box[48] = "";
    if (flash) sprintf_s(box, "%d-%d x %d-%d", x0 * kTile, (x1 + 1) * kTile, y0 * kTile, (y1 + 1) * kTile);
    int wr = fprintf(g_csv, "%.2f,%s,%u,%d,%d,%d,%s,%d,%d,%d,%d,%d,%ld,%ld,%ld,%llu\n", double(s.qpc - g_q0) * 1000.0 / double(g_qf),
                     kKindName[s.kind], s.frameNo, bright, jumps, flash, box, peak, s.flags & 1, (s.flags >> 1) & 1, (s.flags >> 2) & 1,
                     (s.flags >> 3) & 1, s.dlss, s.taa, s.vrsWrong, s.desync);
    if (wr > 0) g_bytes += UINT64(wr);
}
void Poll()
{
    if (!g_on || !g_csv) return;
    UINT64 done = g_fence->GetCompletedValue();
    for (int k = 0; k < kSlots; k++) {
        int i = (g_next + k) % kSlots;   // oldest first
        Slot& s = g_slot[i];
        if (!s.fence || s.fence == ~0ull || s.fence > done) continue;
        const uint32_t* t = reinterpret_cast<const uint32_t*>(g_map + size_t(i) * kSlotBytes);
        UINT n = s.tx * s.ty;
        std::vector<uint16_t>& last = g_last[s.kind];
        bool haveLast = g_lastHave[s.kind] && last.size() == n;
        // the previous image of this kind: its tiles that jumped to near white, and are dark again now = its flash
        int flash = 0, x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1, peak = 0;
        int bright = 0, jumps = 0;
        for (UINT j = 0; j < n; j++) {
            uint32_t v = t[j];
            int l = int(v & 255), d = int((v >> 8) & 255);
            if (l >= 235) bright++;
            if (l >= 235 && d >= 96) jumps++;
            if (haveLast) {
                int pl = last[j] & 255, pd = last[j] >> 8;
                if (pl >= 235 && pd >= 96 && l <= pl - 96) {
                    flash++;
                    int x = int(j % s.tx), y = int(j / s.tx);
                    x0 = min(x0, x), x1 = max(x1, x), y0 = min(y0, y), y1 = max(y1, y);
                    peak = max(peak, pd);
                }
            }
            last.resize(n);
            last[j] = uint16_t(l | (d << 8));
        }
        if (haveLast) {
            WriteLine(g_lastSlot[s.kind], 0, 0, flash, x0, y0, x1, y1, peak);   // the verdict on the previous image
            if (flash) g_flashes[s.kind]++;
        }
        WriteLine(s, bright, jumps, 0, 0, 0, 0, 0, 0);
        g_lastSlot[s.kind] = s;
        g_lastHave[s.kind] = true;
        g_samples++;
        s.fence = 0;
    }
}
void Report()
{
    if (!g_on) return;
    if (g_csv) fflush(g_csv);
    Log("frame recorder (5s): %ld images checked (%ld skipped), one-frame white flashes: right eye %ld, left eye (shown) %ld - %.1f MB so far",
        g_samples, g_skipped, g_flashes[RAW_R], g_flashes[FINAL_L], double(g_bytes) / 1048576.0);
    g_samples = g_skipped = 0;
    for (long& f : g_flashes) f = 0;
}

}   // namespace fr
