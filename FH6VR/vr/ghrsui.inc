// ReShade's menu in the headset (2026-12-21; players asked for it). ReShade draws its overlay only on the monitor; while
// it is open in VR, our ReShade add-on (rsui in ghreshade.inc) copies the monitor's picture - overlay included - after
// each of the monitor's frames. Here the newest copy is drawn onto a panel of its own in front of the seat, over the
// game's picture and the HUD, under the mod's menu and messages. It goes away within half a second of the overlay closing.
// One swapchain, made the first time the overlay opens and kept (ReShade's OpenXR layer has room for 16 swapchains,
// counting the other layers', so this never makes new ones); the picture is fitted into it, at most kW x kH.
// [settings] reshade_vr_menu=0 turns it off. ReShade's own mouse pointer is in the picture (a larger one of ours was tried
// 12-21 and removed: GrayHorizon didn't need it).
// Only the left part of the picture is shown: ReShade's window sits on the left and the rest is the game, which the headset
// shows anyway (GrayHorizon 2026-12-21). By default up to where ReShade's window ends (read from its layout, RsUiGet's right) plus
// a 2 % margin, else the left half; reshade_vr_crop=N (percent of the width, 10-100) fixes it instead, 100 = all of it.
// The panel keeps its left edge where the whole picture's would be, so less of the view ahead is covered.
// (RsUiGet: xrshared.h)
namespace rsuixr {
constexpr UINT kW = 2560, kH = 1600;
const char kHlsl[] = R"(
cbuffer C : register(b0) { float4 k; };   // k.x 1: gamma -> linear, k.y 1: linear -> gamma, k.z the part of the width shown
Texture2D t0 : register(t0);
SamplerState s0 : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V VS(uint id : SV_VertexID) {
    V o; o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o;
}
float3 ToLin(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 ToGam(float3 c) { c = saturate(c); return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055; }
float4 PS(V i) : SV_Target {
    float2 uv = float2(i.uv.x * k.z, i.uv.y);   // (the left part only)
    float3 c = t0.Sample(s0, uv).rgb;
    if (k.x > 0.5) c = ToLin(c);
    if (k.y > 0.5) c = ToGam(c);
    return float4(c, 1);
}
)";
ID3D12RootSignature* g_rs;
ID3D12PipelineState* g_pso;
ID3D12DescriptorHeap *g_srv, *g_rtv;
ID3D12CommandAllocator* g_alloc[kFrames];
ID3D12GraphicsCommandList* g_list;
ID3D12Fence* g_fence;
HANDLE g_evt;
UINT64 g_fenceVal[kFrames], g_fenceNext = 1;
Swap g_swap;
bool g_broken, g_inFrame, g_rtvSrgb;
float g_cropIni = -1;   // reshade_vr_crop / 100 (0: auto - ReShade's window; -1: not read yet)
float g_crop = 0.5f;   // this frame's
UINT g_rw, g_rh;   // the part of the swapchain image the picture fills this frame
int g_frame;

bool Init()
{
    ID3DBlob *vs = nullptr, *ps = nullptr, *err = nullptr, *rsb = nullptr;
    if (FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, &err)) ||
        FAILED(D3DCompile(kHlsl, sizeof(kHlsl) - 1, nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, &err))) {
        Log("reshade menu panel: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        return false;
    }
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0, 0, 4};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{2, params, 1, &samp, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rsb, &err)) ||
        FAILED(g_dev->CreateRootSignature(0, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&g_rs)))) {
        Log("reshade menu panel: root signature failed");
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_rs;
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = g_toastFmt;
    pd.SampleDesc.Count = 1;
    if (FAILED(g_dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&g_pso)))) {
        Log("reshade menu panel: pipeline state failed");
        return false;
    }
    g_rtvSrgb = g_toastFmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || g_toastFmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (!MakeSwap(g_swap, kW, kH, g_toastFmt)) {
        Log("reshade menu panel: the swapchain could not be made");
        return false;
    }
    D3D12_DESCRIPTOR_HEAP_DESC sh{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kFrames, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC rh{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, UINT(g_swap.images.size()), D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    if (FAILED(g_dev->CreateDescriptorHeap(&sh, IID_PPV_ARGS(&g_srv))) || FAILED(g_dev->CreateDescriptorHeap(&rh, IID_PPV_ARGS(&g_rtv))))
        return false;
    UINT rinc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (size_t i = 0; i < g_swap.images.size(); i++) {
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = g_toastFmt;
        rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        D3D12_CPU_DESCRIPTOR_HANDLE hnd = g_rtv->GetCPUDescriptorHandleForHeapStart();
        hnd.ptr += i * rinc;
        g_dev->CreateRenderTargetView(g_swap.images[i].texture, &rv, hnd);
    }
    for (auto& a : g_alloc)
        if (FAILED(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a)))) return false;
    if (FAILED(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc[0], nullptr, IID_PPV_ARGS(&g_list))))
        return false;
    g_list->Close();
    if (FAILED(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)))) return false;
    g_evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Log("reshade menu panel: ready (%ux%u, format %d, %zu images)", kW, kH, (int)g_toastFmt, g_swap.images.size());
    return true;
}

// Each headset frame (EndXrFrame, before xrEndFrame): the newest picture onto the panel, if the overlay is open.
void Record()
{
    g_inFrame = false;
    void* tex;
    unsigned w, h, fmt;
    float right;
    long ver;
    if (g_broken || !g_toastFmt || !RsUiGet(&tex, &w, &h, &fmt, &ver, &right, 500) || !tex) return;
    if (!g_pso && !Init()) {
        g_broken = true;
        Log("reshade menu panel: off for this session");
        return;
    }
    if (g_cropIni < 0) {
        wchar_t ini[MAX_PATH], v[32] = {};
        XrSettingsPath(ini);
        GetPrivateProfileStringW(L"settings", L"reshade_vr_crop", L"auto", v, 32, ini);
        int pc = _wtoi(v);
        g_cropIni = pc > 0 ? (std::max)(10, (std::min)(100, pc)) / 100.f : 0.f;
        if (g_cropIni > 0) Log("reshade menu panel: showing the left %d%% of the monitor's picture (reshade_vr_crop)", int(g_cropIni * 100.f + 0.5f));
        else Log("reshade menu panel: showing the monitor's picture up to the end of ReShade's window (reshade_vr_crop=auto)");
    }
    g_crop = g_cropIni > 0 ? g_cropIni : right > 0 ? (std::min)(1.f, right + 0.02f) : 0.5f;
    // the left part, fitted into the swapchain image, its shape kept
    float cw = w * g_crop;
    float s = (std::min)(1.f, (std::min)(float(kW) / cw, float(kH) / h));
    g_rw = (std::max)(UINT(64), UINT(cw * s)), g_rh = (std::max)(UINT(64), UINT(h * s));
    int slot = g_frame++ % kFrames;
    if (g_fence->GetCompletedValue() < g_fenceVal[slot]) {
        g_fence->SetEventOnCompletion(g_fenceVal[slot], g_evt);
        WaitForSingleObject(g_evt, 1000);
    }
    uint32_t idx;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (!Check(p_xrAcquireSwapchainImage(g_swap.h, nullptr, &idx), "acquire reshade menu")) return;
    if (!Check(p_xrWaitSwapchainImage(g_swap.h, &wi), "wait reshade menu")) {
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        p_xrReleaseSwapchainImage(g_swap.h, &ri);
        return;
    }
    auto* src = static_cast<ID3D12Resource*>(tex);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = DXGI_FORMAT(fmt);
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    UINT sinc = g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE scpu = g_srv->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE sgpu = g_srv->GetGPUDescriptorHandleForHeapStart();
    scpu.ptr += slot * sinc, sgpu.ptr += UINT64(slot) * sinc;
    g_dev->CreateShaderResourceView(src, &sv, scpu);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_rtv->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += idx * g_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    // the source: gamma-encoded 8/10-bit (decode when the panel's view is sRGB) or linear 16-bit float (encode when not)
    bool linear = fmt == DXGI_FORMAT_R16G16B16A16_FLOAT;
    float k[4] = {(!linear && g_rtvSrgb) ? 1.f : 0.f, (linear && !g_rtvSrgb) ? 1.f : 0.f, g_crop, 0};
    g_alloc[slot]->Reset();
    g_list->Reset(g_alloc[slot], g_pso);
    g_list->SetGraphicsRootSignature(g_rs);
    g_list->SetDescriptorHeaps(1, &g_srv);
    g_list->SetGraphicsRoot32BitConstants(0, 4, k, 0);
    g_list->SetGraphicsRootDescriptorTable(1, sgpu);
    D3D12_VIEWPORT vp{0, 0, float(g_rw), float(g_rh), 0, 1};
    D3D12_RECT sc{0, 0, LONG(g_rw), LONG(g_rh)};
    g_list->RSSetViewports(1, &vp);
    g_list->RSSetScissorRects(1, &sc);
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_list->DrawInstanced(3, 1, 0, 0);
    const char* what = "the mod's ReShade menu panel list";
    if (GhCloseList(g_list, what)) {
        ID3D12CommandList* lists[] = {g_list};
        g_queue->ExecuteCommandLists(1, lists);
        GhDevCheck(what);
    }
    g_fenceVal[slot] = g_fenceNext++;
    g_queue->Signal(g_fence, g_fenceVal[slot]);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    g_inFrame = XR_SUCCEEDED(p_xrReleaseSwapchainImage(g_swap.h, &ri));
    static bool said;
    if (!said && g_inFrame) said = true, Log("reshade menu panel: shown in the headset (picture %ux%u -> %ux%u)", w, h, g_rw, g_rh);
}

// The panel: in front of the seat (the recentered head), 1.1 m ahead and a little below the eyes, facing them; the whole
// picture would be 1.3 m wide at the menu's "Menu size" 0, centred - the part shown keeps that left edge. Opaque.
bool Layer(XrCompositionLayerQuad* q)
{
    if (!g_inFrame) return false;
    AcquireSRWLockExclusive(&g_lock);
    float yaw = g_refYaw;
    XrVector3f c = g_refPos;
    ReleaseSRWLockExclusive(&g_lock);
    *q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    q->space = g_space;
    q->eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    q->subImage.swapchain = g_swap.h;
    q->subImage.imageRect.extent = {int32_t(g_rw), int32_t(g_rh)};
    const float dist = 1.1f, down = 0.12f, tilt = atanf(down / dist);
    float full = 1.3f * powf(1.1f, float(XrMenuZoom())), width = full * g_crop;
    float side = -full * 0.5f + width * 0.5f;   // (to the right of straight ahead: +)
    // turned to the seat's direction (yaw about y), then tilted up to face the eyes (about its own x)
    float cy = cosf(yaw * 0.5f), sy = sinf(yaw * 0.5f), cx = cosf(-tilt * 0.5f), sx = sinf(-tilt * 0.5f);
    q->pose.orientation = {cy * sx, sy * cx, -sy * sx, cy * cx};
    q->pose.position = {c.x - dist * sinf(yaw) + side * cosf(yaw), c.y - down, c.z - dist * cosf(yaw) - side * sinf(yaw)};
    q->size = {width, width * float(g_rh) / float(g_rw)};
    return true;
}
}   // namespace rsuixr
