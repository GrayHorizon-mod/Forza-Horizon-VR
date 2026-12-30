// ghexpo_dx.inc - max exposure (GitHub issue #11): the D3D12 side. Included inside dxhook.cpp's anonymous namespace,
// after PatchSlot. Needs from the host: Log, PatchSlot, o_Barrier (the real ResourceBarrier, or null), XrSettingsPath,
// and two calls: ExpoNoteCopy from its CopyDescriptorsSimple hook, ExpoBarrierCheck at the top of its ResourceBarrier
// hook (both forward-declared there, with g_lumDescN).
//
// The game's exposure pass (ghexpo.inc IsLumCS) measures the eye picture's brightness, blends it into last frame's and
// writes the exposure from it. Its PSO is swapped at SetPipelineState for a copy whose brightness has a floor: a ceiling
// on the exposure. gh*vr.ini [settings] max_exposure 1-100, 100 = off; the in-headset menu's Video page changes it live.
// The pass's 2x1 output (brightness, exposure) is followed to its descriptor tables and read back for the log.
// Ported from the FH3 test build (2026-11-04), without the test's extras.
// 2026-11-05 follow: a fixed floor tuned in daylight was ~7 stops too dark at night (tester log, FH4). Day to night
// takes minutes, the head-position swing seconds (~2.5 stops), so the floor now follows a slow average of the
// brightness the pass writes. exposure_follow=0: the fixed floor.
// A cut (back to the 3D view after 1+ s without it - menus, loading, cinematics - or the camera 50+ m from last frame)
// resets it: 3 s of the game's own exposure to settle on the new scene, then the average starts from there and catches
// up fast for 10 s.
// v2 (same day, GrayHorizon's drive): the floor now limits only the exposure's input (ghexpo PatchLumExpo), so the brightness
// read back is the game's real one - with the old patch it never went below our floor, and the average just drifted to
// the game's own level whatever the slider said. Slider: the floor is (50 - s) * 0.1 stops above the average (1 = 4.9
// above, darker than the game; 50 = at it; 99 = 4.9 below, barely any effect).

#include "ghexpo.inc"

int g_maxExpo = 100;               // 1-100, 100 = off
volatile LONG g_xpOn;            // hooks in
float g_expoFloor;                 // 0 = the game's own
// 99 .. 1 = a floor from 2^-12 (barely any effect) to 6.4 (barely visible, FH3 2026-11-04), about 0.15 stop a step
inline float MaxExpoFloor(int s) { return s >= 100 ? 0.f : 6.4f * exp2f(-float(s - 1) * (14.68f / 98.f)); }
bool g_xpFollow = true;            // gh*vr.ini exposure_follow (0: the fixed floor above)
int g_xpOffQ = 0;                  // offset in quarter stops
inline float ExpoOffStops() { return 0.25f * float(g_xpOffQ + ::XrExpoTotal()); }   // the offset written: settings + this car (menu "Car exposure", 2026-11-16)
volatile float g_meterK, g_meterOut, g_meterLastAll, g_meterLastOut, g_meterLastFrac;   // outside meter (below)
volatile LONG g_meterKN;
volatile bool g_meterKLearnt;      // K changed since it was last written to gh4vr.ini meter_k
// v2 (11-05, GrayHorizon: menus at the game's own exposure, no 3 s wait after a scene switch): the outside meter no longer
// patches the exposure pass. Our brightness is COPIED into txLum[0,0] after the game's pass (ExpoRead, an upload ring),
// only while the 3D view runs - menus, loading and cinematics get the game's own value, which kept adapting underneath.
// The readback copy is taken first, so the game's own value is always known and K learns continuously (no window).
// After a cut / coming back, the last value is written at once and snaps to the first fresh measurement.
volatile float g_mwTarget;         // log2 of the brightness to write (outside mean + K), before the offset
volatile bool g_mwValid, g_mwSnap;
float g_mwCur;                     // what is written now (render side, eased toward the target ~1 s)
LARGE_INTEGER g_mwLastQpc;
ID3D12Resource* g_mwUp;
uint8_t* g_mwUpMem;
volatile LONG g_mwSlot, g_mwWrites;
volatile float g_meterW = 1.f;     // 1 = ours, 0 = the game's own (no outside in view for a while)
// GH_EXPO_TEXEL1 (FH5, 2026-11-06): its tone map reads the EXPOSURE (txLum[1,0]), not the brightness - the exposure pass
// works it out from the brightness l and a key curve, exposure ~ 2^(key - l). So FH5 writes texel 1: the game's own
// exposure times 2^(game's l - ours), i.e. 2^(KE - ours) with KE = log2 exposure + log2 brightness as the game wrote
// them (the readback, before our write; it moves only with the key curve). The pass itself is never patched (FH5
// runs DXIL): "game's" + an offset is written the same way, at the game's own l.
volatile float g_mwKE;             // log2 exposure + log2 brightness, as the game wrote them (FH5)
// Per-game defaults for the always-on outside meter (the host may define them before the include):
// GH_EXPO_OFFQ = offset in quarter stops (FH4 8 = +2 stops; FH3 0, 11-13: its +2 blew out the snow on 11-06),
// GH_EXPO_METER_K / _KW = K before one is learnt (FH4 2.45; FH3's scene image is ~9 stops brighter in its units).
#ifndef GH_EXPO_OFFQ
#define GH_EXPO_OFFQ 8
#endif
// GH_EXPO_STRENGTH = how far from the game's brightness toward ours, percent (ini meter_strength, re-read every 5 s):
// FH4 100; FH3 50 (11-13, GrayHorizon: 100 made the roofed R8 0.6-1.2 stops darker than the game, "somewhat too dark").
#ifndef GH_EXPO_STRENGTH
#define GH_EXPO_STRENGTH 100
#endif
volatile float g_meterS = GH_EXPO_STRENGTH / 100.f;
// Past the game's limit (FH3 11-13): in bright scenes FH3's brightness sits PINNED at a limit (min clamp in its
// exposure pass; log2 -4.60 overcast snow, -4.00 sunny, -6.50 on 11-06 middays) - the same value to 5 digits for
// minutes, whatever is in view (GrayHorizon's black vs white BAC Mono 11-13), so the picture stops darkening: Hot Wheels
// and snow too bright. A real measurement moves every frame. Pinned (unchanged 1 s while readings arrive) = the
// meter carries on from where the game left off: D = game - our outside mean, learned while the game measures for
// real (K until then), and the target is never brighter than the game's. K is no longer learned while pinned.
// Host define GH_EXPO_UNPIN turns it on (ini expo_unpin, default 1, menu row); FH4 never had a pinned limit seen.
// v2 (11-13 drive): FH3 has TWO limits - the darkest (-4.0..-4.6 bright scenes) and the brightest (-6.50, the
// roofed R8's cabin). v1 learnt D from the outside mean and took the R8's brightest limit for the darkest one (2 stops
// too dark for 10 s). Now D = game - our WHOLE-picture mean (what the game itself meters), so all + D is the game's
// own choice without its limits. g_unpin: 0 off, 1 bright scenes only (never brighter than the game), 2 both limits.
volatile bool g_pinOn, g_pinDOk;
volatile int g_unpin;
volatile float g_pinAll;     // our whole-picture mean, eased (log2)
// The car's exposure bias (GH_EXPO_BIAS, FH3 11-13): FH3's tone map does exposure = 2^(AeExposureBias - log2 lum - 2.474),
// and AeExposureBias is per car - the BAC Mono +0.1, the roofed R8 -2.00, its limits shifted by the same 2 stops (read
// live with scratchpad fh3tm.py). Everything the mod did in raw brightness therefore came out 2 stops darker in a
// roofed car. The bias needs no memory search: the game's own exposure texel and brightness are read back each frame,
// bias = log2 exposure + log2 brightness + 2.474. The meter's K and D are kept bias-free (the open-car scale) and the
// car's bias is added when written; the limits and the readout use the picture's exposure E = bias - log2 brightness.
// Without GH_EXPO_BIAS (FH4) the bias stays 0 and nothing changes.
constexpr float kExpoBiasC = 2.473931f;
// Night fade (GH_EXPO_NIGHT = % of the meter kept at night, FH4 11-13): FH4 at night - the meter ran ~1.4 stops darker
// than the game's own (11-11 drive: headlight-lit road beyond the cut vs a black cabin), by day they match. The
// written value goes from the full meter (game's brightness log2 >= -5, day) to night% of the way from the game's
// own (<= -8, night) - the fixed offset fades with it, so at 0% night is the game's own. ini meter_night (menu test row).
volatile int g_xpNightQ = 100;
volatile float g_xpNightF = 1.f;   // the fade now (1 = full meter)
volatile float g_xpBias;      // log2, the game's current car (0 until read)
volatile bool g_xpBiasOk;
// Brightness limits (FH3 TEST 11-13, menu rows; ini expo_max_b / expo_min_b): on what the mod writes, in quarter stops
// of picture exposure E = bias - log2 of the written value (higher = brighter picture). 999 / -999 = off. Off for FH4.
volatile int g_xpMaxQ = 999, g_xpMinQ = -999;
inline float ExpoLimitL(float l)   // the written log2 brightness, within the limits
{
    float e = g_xpBias - l;
    if (g_xpMaxQ < 999 && e > 0.25f * g_xpMaxQ) e = 0.25f * g_xpMaxQ;
    if (g_xpMinQ > -999 && e < 0.25f * g_xpMinQ) e = 0.25f * g_xpMinQ;
    return g_xpBias - e;
}
volatile float g_pinD;
constexpr float kPinDayL = -8.f;        // D is learnt only while the game's brightness is at least this (day)
constexpr float kPinMaxStops = 1.5f;    // past-the-limit target kept within this of the game's own
// MSAA on / off (2026-11-14): the meter reads the MSAA resolve's scene image with MSAA on, the scene copy with it off, and
// the two read ~9 stops apart (FH3 log: D -8.5 with MSAA off, +0.9 on). D and K learnt in one mode drove the picture
// 8-9 stops wrong after the game's MSAA was switched, until the game measured again. So D and K are kept per mode and
// swapped when it changes; one not learnt yet in this mode = the game's own exposure until it is.
// gh?vr.ini meter_k = K without MSAA (as before), meter_k_msaa = K with MSAA.
volatile int g_meterMode = -1;   // set by MeterRun: 0 MSAA (resolve image), 1 no MSAA (scene copy)
int g_modeCur = -1;              // the mode the K / D below are for
float g_kSlot[2], g_dSlot[2];
bool g_kSlotOk[2], g_dSlotOk[2];
volatile bool g_meterKOk = true; // K known in this mode
volatile LONG g_pinWrites, g_pinBright;   // (5s: targets made darker / brighter than the game's)
#ifndef GH_EXPO_METER_K
#define GH_EXPO_METER_K 2.45f
#define GH_EXPO_METER_KW L"2.45"
#endif
// GH_EXPO_ENTRYHOLD (FH3, 2026-11-06): FH3's brightness is not a measurement while driving - it sits pinned at a limit
// the game sets (log2 -6.50 on GrayHorizon's drives, the same to five digits for minutes). For the first 15-40 s after the
// world loads it uses a higher one (-3.10: the picture 3.4 stops darker, "very dark, takes a few seconds to come in").
// So with the game's metering: for 60 s after entering the 3D view (a load, a menu, a cut) the brightness is capped
// at the last driving value + 1 stop - the value of the last drive is written while the game's is darker than that.
// The driving value is learnt outside that window and kept in gh3vr.ini expo_hold.
volatile float g_holdL;            // log2 of the last driving brightness (the game's own, before the offset)
volatile bool g_holdOk, g_holdOn;  // known / being written now
volatile LONG g_holdWrites;        // (5s)
// Roofed-car boost (FH3, 11-06, GrayHorizon: "still too dark in the roofed car"): FH3's pinned brightness is the same in every
// car, so a dark cabin behind tinted glass gets an open car's exposure. Our meter's outside share, averaged ~10 s (a
// glance at the dash doesn't count), tells them apart (GrayHorizon's 11-06 drive: Huracan 10-19%, the open BAC Mono 34-37% - its tub fills the view). Below 30% the
// picture is brightened, fully at 15% and less: gh3vr.ini expo_roof in quarter stops (default 6 = +1.5), menu row.
int g_xpRoofQ = 6;
volatile float g_roofFrac = 1.f, g_roofBoost;   // the share (averaged) / the brightening now, stops
volatile bool g_holdTgtOk;                      // g_mwTarget is set for the game's metering (hold / boost)
volatile bool g_mwKEOk;
bool MeterLatest(float& all, float& out, float& frac);
// Meter diagnostics (2026-11-14, FH4 + OpenXR Toolkit: the outside mean now and then read 4+ stops BELOW the whole
// picture's, impossible for a real view out): what each run read, kept per readback slot; a run whose result is like
// that is logged next to the last good one (at most once every 2 s).
int g_xpMeter = 1;                 // expo_meter: 0 the game's metering, 1 outside the car (ours)
float g_meterNearM = 3.f;          // meter_near_m
volatile float g_xpAvg;            // log2 of the slow average of the pass's brightness (it includes our floor)
volatile bool g_xpAvgOk;
volatile LONG g_xpMoves;           // floor moves by the follower (5s)
volatile ULONGLONG g_xpCutT;       // the latest camera cut (0: none)
volatile LONG g_xpCuts;            // (5s)
volatile ULONGLONG g_xpFeedT;      // the latest 3D frame (xrhook): the follower learns only from those
void ExpoCut();
void ExpoFrame(bool cut)   // xrhook, each 3D frame
{
    g_xpFeedT = GetTickCount64();
    if (cut) ExpoCut();
}
void ExpoCut()
{
    g_xpCutT = GetTickCount64();
    InterlockedIncrement(&g_xpCuts);
}
inline float FollowMargin(int s) { return float(s - 50) * 0.1f; }   // stops below the average: 1 = -4.9, 99 = +4.9
float ExpoFloorNow()   // the floor for the setting now (0: off). v4: the fixed 11-04 floor (the follow floor is gone)
{
    return g_maxExpo >= 100 ? 0.f : MaxExpoFloor(g_maxExpo);
}
// what the pass's patch does to log2 of the brightness it stores (the follower undoes it: l = (stored - c) / s)
volatile float g_xpActS = 1.f, g_xpActC = 0.f;
volatile LONG g_xpActSeq = -1000;   // g_xpSeq when that patch went in (readings before it settled are skipped)
// PASS PATCH (ported from FH4, 2026-11-24 strobe fix). FH4: frames in one eye, ~1 in 1000, were tone-mapped with the
// GAME'S value although the texture held ours at all of the game's barriers on it - a race on the one exposure texture
// both eyes share. So the pass itself stores (about) ours: its value shifted by C = ours - the game's (PatchLumV, s = 1,
// c = C). The patched copies are BUILT ONCE, in advance: 64 per exposure pass, C from -4 to +4 stops in 1/8 steps, on
// the follower thread when the pass first shows up; while driving the follower picks the nearest C and
// SetPipelineState swaps in that copy (nothing is built). Our exact copy after the pass stays. The C each pass ran with
// is kept per readback slot and taken off again in ExpoLatestSlot, so everything that reads the game's own value still
// gets the game's own. Only while our write is wanted (3D view): menus run the game's own pass. FH3 writes the game's
// own value carried past its limits with the car's bias (strength 0), so C is mostly 0 here - it matters past the
// limits and on cars with a bias. ini [settings] expo_pass_patch=0 turns it off (read at start).
constexpr int kMpN = 65, kMpMid = 32;   // index i: C = (i - 32) / 8
volatile LONG g_mpIdx = kMpMid;    // the copy in use (kMpMid: the game's own pass)
volatile LONG g_mpOn = -1;         // -1 not read yet
volatile LONG g_mpPatched, g_mpPlain, g_mpPicks;   // (5s)
volatile float g_mpLastV;          // log2 of our last write
volatile ULONGLONG g_mpLastT;
float g_xpSlotC[64];               // per readback slot: the C its pass ran with
thread_local float t_xpPassC;      // the C of the pass armed on this thread's list
bool MpOn()
{
    if (g_mpOn < 0) {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        g_mpOn = GetPrivateProfileIntW(L"settings", L"expo_pass_patch", 1, ini) != 0;
        Log("exposure: pass patch %s (expo_pass_patch)", g_mpOn ? "ON - the pass stores about our value itself" : "off");
    }
    return g_mpOn > 0;
}

using CreateCPSFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
using CreatePSFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device2*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using LibLoadPFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary1*, LPCWSTR, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
using SetPSOFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, ID3D12PipelineState*);
using CloseFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*);
using CreateUAVFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, ID3D12Resource*, ID3D12Resource*,
                                             const D3D12_UNORDERED_ACCESS_VIEW_DESC*, D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
                                             const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE);
using CreateHeapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
using SetCTableFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
// device: CreateComputePipelineState 11, CreateDescriptorHeap 14, CreateUnorderedAccessView 19, CopyDescriptors 23,
// (Device2) CreatePipelineState 47; PipelineLibrary1::LoadPipeline 13; list: Close 9, SetPipelineState 25,
// SetComputeRootDescriptorTable 31
constexpr int SLOT_X_CREATECPS = 11, SLOT_X_CREATEHEAP = 14, SLOT_X_CREATEUAV = 19, SLOT_X_COPYDESCS = 23,
              SLOT_X_CREATEPS = 47, SLOT_X_LIBLOADP = 13, SLOT_X_CLOSE = 9, SLOT_X_SETPSO = 25, SLOT_X_SETCTABLE = 31;
CreateCPSFn o_XCreateCPS;
CreatePSFn o_XCreatePS;
LibLoadPFn o_XLibLoadP;
SetPSOFn o_XSetPSO;
CloseFn o_XClose;
CreateUAVFn o_XCreateUAV;
CopyDescsFn o_XCopyDescs;
CreateHeapFn o_XCreateHeap;
SetCTableFn o_XSetCTable;

// --- the exposure pass's PSOs and ours ---------------------------------------------------------------------------
struct ExpoPass {
    ID3D12PipelineState* game;
    std::vector<uint8_t> cs;
    ID3D12RootSignature* rs;   // (AddRef'd)
    UINT node;
    ID3D12PipelineState* volatile mine;   // null: the game's own
    ID3D12PipelineState* mp[kMpN];        // pass patch: the prebuilt copies (index kMpMid empty: the game's own)
    volatile LONG mpReady;                // 1: mp[] built
};
ExpoPass g_xp[16];
volatile LONG g_xpN;
SRWLOCK g_xpLock = SRWLOCK_INIT;
ID3D12Device* g_xpDev;
volatile LONG g_xpSets, g_xpSwaps;

LONG ExpoSeqNow();   // (the readback's pass count, below)
ID3D12PipelineState* ExpoMakePass(ExpoPass& e, float floor)
{
#ifdef GH_EXPO_TEXEL1
    (void)e, (void)floor;
    g_xpActS = 1.f, g_xpActC = 0.f, g_xpActSeq = ExpoSeqNow();
    return nullptr;   // (never patched: everything is written into texel 1 after the pass)
#endif
    float sw = 1.f, c = 0.25f * float(g_xpOffQ);   // (+ brighter: the brightness the tone map sees goes down)
    c = -c;
    bool fl = false;
    if (g_xpMeter) {   // outside meter (v2): written into txLum after the pass (ExpoRead) - the shader stays the game's
        sw = 1.f, c = 0.f;
    } else if (floor > 0.f) fl = true;   // (max exposure)
    g_xpActS = sw, g_xpActC = fl ? 0.f : c, g_xpActSeq = ExpoSeqNow();
    if (!fl && sw == 1.f && c == 0.f) return nullptr;
    std::vector<uint8_t> code;
    if (!ghexpo::PatchLumV(e.cs.data(), e.cs.size(), sw, c, fl, fl ? log2f(floor) : 0.f, code)) {   // (v4: txLum[0,0])
        Log("max exposure: the exposure pass could not be patched");
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
    cd.pRootSignature = e.rs;
    cd.CS = {code.data(), code.size()};
    cd.NodeMask = e.node;
    ID3D12PipelineState* p = nullptr;
    HRESULT hr = o_XCreateCPS(g_xpDev, &cd, IID_PPV_ARGS(&p));
    if (FAILED(hr)) Log("max exposure: our copy of the exposure pass FAILED to build: 0x%08lx", hr);
    return SUCCEEDED(hr) ? p : nullptr;
}

ID3D12PipelineState* g_xpRetired[32];   // replaced PSOs, released 32 replacements later (the GPU is long done by then)
LONG g_xpRetN;
void ExpoRebuild(bool log = true)
{
    float f = g_expoFloor;
    AcquireSRWLockExclusive(&g_xpLock);
    LONG n = g_xpN, made = 0;
    for (LONG i = 0; i < n; i++) {
        ID3D12PipelineState* p = ExpoMakePass(g_xp[i], f);
        if (p) made++;
        auto* old = static_cast<ID3D12PipelineState*>(
            InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&g_xp[i].mine), p));
        if (old) {
            ID3D12PipelineState*& r = g_xpRetired[g_xpRetN++ & 31];
            if (r) r->Release();
            r = old;
        }
    }
    ReleaseSRWLockExclusive(&g_xpLock);
    if (log) Log("max exposure: %d (floor %.5f): %ld of %ld exposure pass PSOs replaced", g_maxExpo, f, made, n);
}

// pass patch: the 64 copies of each exposure pass not built yet (follower thread; the pass is recorded first)
void MpBuildSets()
{
    if (!g_xpMeter || !MpOn() || !g_xpDev) return;
    LONG n = g_xpN;
    for (LONG i = 0; i < n; i++) {
        ExpoPass& e = g_xp[i];
        if (e.mpReady) continue;
        LARGE_INTEGER t0, t1, fq;
        QueryPerformanceCounter(&t0);
        int made = 0;
        for (int k = 0; k < kMpN; k++) {
            if (k == kMpMid) continue;
            std::vector<uint8_t> code;
            if (!ghexpo::PatchLumV(e.cs.data(), e.cs.size(), 1.f, float(k - kMpMid) / 8.f, false, 0.f, code)) break;
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = e.rs;
            cd.CS = {code.data(), code.size()};
            cd.NodeMask = e.node;
            ID3D12PipelineState* p = nullptr;
            if (SUCCEEDED(o_XCreateCPS(g_xpDev, &cd, IID_PPV_ARGS(&p)))) e.mp[k] = p, made++;
        }
        QueryPerformanceCounter(&t1);
        QueryPerformanceFrequency(&fq);
        InterlockedExchange(&e.mpReady, 1);
        Log("exposure: pass patch - %d of %d copies of exposure pass #%ld built in %.0f ms%s", made, kMpN - 1, i + 1,
            1000.0 * double(t1.QuadPart - t0.QuadPart) / double(fq.QuadPart), made ? "" : " - it could NOT be patched: the game's own pass");
    }
}

void ExpoRecord(ID3D12Device* dev, ID3D12PipelineState* game, ID3D12RootSignature* rs, UINT node,
                const D3D12_SHADER_BYTECODE& cs, const char* how)
{
    if (!game || !ghexpo::IsLumCS(cs.pShaderBytecode, cs.BytecodeLength)) return;
    AcquireSRWLockExclusive(&g_xpLock);
    LONG i = g_xpN;
    bool full = i >= LONG(sizeof(g_xp) / sizeof(*g_xp));
    if (!full) {
        ExpoPass& e = g_xp[i];
        e.game = game;
        e.rs = rs;
        if (rs) rs->AddRef();
        e.node = node;
        const uint8_t* b = static_cast<const uint8_t*>(cs.pShaderBytecode);
        e.cs.assign(b, b + cs.BytecodeLength);
        g_xpDev = dev;
        e.mine = ExpoMakePass(e, g_expoFloor);
        InterlockedExchange(&g_xpN, i + 1);
    }
    ReleaseSRWLockExclusive(&g_xpLock);
    Log("max exposure: the game made its exposure pass (PSO #%ld %p, by %s)%s", i + 1, game, how, full ? " - table FULL" : "");
}

// metering diagnostics (11-05): FH4's exposure chain is a downsample (exe 59f9cd0 plain, or 59fcd00 which skips blocks
// whose stencil is CockpitStencilValue) -> txLumImage -> histogram (5a62800) -> the exposure pass. Which one runs in VR?
struct MeterPso { ID3D12PipelineState* volatile pso; int kind; };
MeterPso g_meter[16];
volatile LONG g_meterN, g_meterSets[3], g_meterMade[3];
int MeterKind(const D3D12_SHADER_BYTECODE& cs)
{
    static const uint8_t kPlain[16] = {0x03, 0xdd, 0xcf, 0xcc, 0xe6, 0x6c, 0xa8, 0x9a, 0x6c, 0x7a, 0xa9, 0x98, 0x5c, 0xc8, 0xb0, 0xce};
    static const uint8_t kCock[16] = {0xd2, 0x68, 0x75, 0xb6, 0x04, 0x49, 0x34, 0x02, 0x01, 0x6c, 0x9b, 0x97, 0x5d, 0x25, 0xca, 0xd6};
    static const uint8_t kHist[16] = {0xc3, 0x76, 0x79, 0x93, 0x85, 0x14, 0xa5, 0xf0, 0x52, 0xef, 0x92, 0x8a, 0x01, 0xde, 0x91, 0x44};
    const uint8_t* b = static_cast<const uint8_t*>(cs.pShaderBytecode);
    if (!b || cs.BytecodeLength < 20 || memcmp(b, "DXBC", 4)) return -1;
    if (cs.BytecodeLength == 12328 && !memcmp(b + 4, kPlain, 16)) return 0;
    if (cs.BytecodeLength == 13768 && !memcmp(b + 4, kCock, 16)) return 1;
    if (cs.BytecodeLength == 2108 && !memcmp(b + 4, kHist, 16)) return 2;
    return -1;
}
void MeterNote(ID3D12PipelineState* pso, const D3D12_SHADER_BYTECODE& cs)
{
    int k = MeterKind(cs);
    if (k < 0 || !pso) return;
    LONG i = InterlockedIncrement(&g_meterN) - 1;
    if (i < 16) g_meter[i].kind = k, g_meter[i].pso = pso;
    InterlockedIncrement(&g_meterMade[k]);
    static const char* const nm[3] = {"downsample (plain)", "downsample (skips the cockpit stencil)", "luminance histogram"};
    Log("metering: the game made its %s PSO %p", nm[k], pso);
}

// --- load timing (2026-12-03, FH3 slow-load reports) ---------------------------------------------------------------
// Every PSO the game makes passes through the hooks below: count them and add up the time spent in each call (the
// driver's compile, plus depth_clamp's desc copy). DxLoadReport (each UI scene change) logs the totals, so a player's
// log shows how much of a slow load is pipeline building - and, with depth_clamp on and off, what the clamp adds.
volatile LONG64 g_ldTicks;            // QPC ticks inside the PSO calls, summed over the game's threads
volatile LONG g_ldGfx, g_ldCs, g_ldLib;   // graphics made, compute made, loaded from a pipeline library
volatile LONG64 g_ldFirst, g_ldLast;  // QPC of the first / last PSO call
struct LdTimer {
    volatile LONG& n;
    LARGE_INTEGER t0;
    explicit LdTimer(volatile LONG& c) : n(c) { QueryPerformanceCounter(&t0); InterlockedCompareExchange64(&g_ldFirst, t0.QuadPart, 0); }
    ~LdTimer()
    {
        LARGE_INTEGER t1;
        QueryPerformanceCounter(&t1);
        InterlockedAdd64(&g_ldTicks, t1.QuadPart - t0.QuadPart);
        InterlockedExchange64(&g_ldLast, t1.QuadPart);
        InterlockedIncrement(&n);
    }
};

bool StreamWalk(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, size_t (&at)[64]);   // (below)
#include "ghpsocache.inc"   // the mod's own shader cache (2026-12-13)

// Pipeline library check (2026-12-13, for a shader cache of the mod's own: a player's driver keeps no cache for FH3). Once,
// on the game's first compute PSO: does the driver offer pipeline libraries, and can one be stored, saved into the data
// folder, read back and loaded from in here? Log only; the test file is deleted again.
static volatile LONG g_plProbed;
static void PsoLibProbe(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, ID3D12PipelineState* pso)
{
    if (InterlockedExchange(&g_plProbed, 1)) return;
    D3D12_FEATURE_DATA_SHADER_CACHE sc{};
    HRESULT hf = dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_CACHE, &sc, sizeof(sc));
    UINT f = SUCCEEDED(hf) ? UINT(sc.SupportFlags) : 0;
    Log("pipeline library check: driver shader cache support 0x%x (hr 0x%08lx)%s%s%s%s%s", f, hf,
        f & D3D12_SHADER_CACHE_SUPPORT_SINGLE_PSO ? " single-PSO" : "", f & D3D12_SHADER_CACHE_SUPPORT_LIBRARY ? " LIBRARY" : "",
        f & D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_INPROC_CACHE ? " in-process" : "",
        f & D3D12_SHADER_CACHE_SUPPORT_AUTOMATIC_DISK_CACHE ? " disk" : "",
        f & D3D12_SHADER_CACHE_SUPPORT_DRIVER_MANAGED_CACHE ? " DRIVER-MANAGED" : "");
    ID3D12Device1* d1 = nullptr;
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&d1)))) { Log("pipeline library check: no ID3D12Device1"); return; }
    ID3D12PipelineLibrary* lib = nullptr;
    HRESULT hr = d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib));
    if (FAILED(hr)) { Log("pipeline library check: CreatePipelineLibrary FAILED 0x%08lx", hr); d1->Release(); return; }
    HRESULT hs = lib->StorePipeline(L"gh_probe", pso);
    SIZE_T n = lib->GetSerializedSize();
    std::vector<uint8_t> blob(n);
    HRESULT hz = n ? lib->Serialize(blob.data(), n) : E_FAIL;
    lib->Release();
    wchar_t path[MAX_PATH];
    XrDataFile(path, L"gh3vr_psolib_check.bin");
    bool wrote = false, read = false;
    std::vector<uint8_t> back;
    if (SUCCEEDED(hz)) {
        HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
        DWORD w = 0;
        if (h != INVALID_HANDLE_VALUE) wrote = WriteFile(h, blob.data(), DWORD(n), &w, nullptr) && w == n, CloseHandle(h);
        h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            back.resize(n);
            read = ReadFile(h, back.data(), DWORD(n), &w, nullptr) && w == n;
            CloseHandle(h);
        }
        DeleteFileW(path);
    }
    HRESULT hl = E_FAIL, hp = E_FAIL;
    double ms = -1.0;
    if (read) {
        ID3D12PipelineLibrary* lib2 = nullptr;
        hl = d1->CreatePipelineLibrary(back.data(), back.size(), IID_PPV_ARGS(&lib2));   // (the blob must outlive the library)
        if (SUCCEEDED(hl)) {
            LARGE_INTEGER t0, t1, fq;
            QueryPerformanceCounter(&t0);
            ID3D12PipelineState* p2 = nullptr;
            hp = lib2->LoadComputePipeline(L"gh_probe", d, IID_PPV_ARGS(&p2));
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&fq);
            ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(fq.QuadPart);
            if (p2) p2->Release();
            lib2->Release();
        }
    }
    d1->Release();
    Log("pipeline library check: store 0x%08lx, saved %llu bytes 0x%08lx, file written %d / read back %d (%ls), "
        "library from the file 0x%08lx, PSO loaded from it 0x%08lx in %.2f ms -> %s", hs, (unsigned long long)n, hz, int(wrote),
        int(read), path, hl, hp, ms, SUCCEEDED(hp) ? "a shader cache of the mod's own would work here" : "NOT usable here");
}

HRESULT STDMETHODCALLTYPE Hook_XCreateCPS(ID3D12Device* dev, const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID riid, void** out)
{
    HRESULT hr;
    {
        LdTimer lt(g_ldCs);
        hr = pc::Compute(dev, d, riid, out, [&] { return o_XCreateCPS(dev, d, riid, out); });   // (the mod's shader cache)
    }
    if (SUCCEEDED(hr) && d && out && *out && riid == __uuidof(ID3D12PipelineState))
        MeterNote(static_cast<ID3D12PipelineState*>(*out), d->CS);
    if (SUCCEEDED(hr) && d && out && *out && riid == __uuidof(ID3D12PipelineState))
        PsoLibProbe(dev, d, static_cast<ID3D12PipelineState*>(*out));
    if (SUCCEEDED(hr) && d && out && *out && riid == __uuidof(ID3D12PipelineState))
        ExpoRecord(dev, static_cast<ID3D12PipelineState*>(*out), d->pRootSignature, d->NodeMask, d->CS, "CreateComputePipelineState");
    return hr;
}

// a pipeline state stream's root signature, compute shader and node mask (false: no compute shader / not understood).
// Each subobject: its type, then the inner struct at its own alignment, padded to a pointer's size (d3dx12's layout).
// at[type] = 1 + the byte offset of that subobject's inner struct (0: not in the stream). False: not understood.
bool StreamWalk(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, size_t (&at)[64])
{
    memset(at, 0, sizeof(at));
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
        if (in + sz > n || type >= 64) return false;
        at[type] = in + 1;
        o = al(in + sz, sizeof(void*));
    }
    return true;
}

bool ExpoStreamCS(const D3D12_PIPELINE_STATE_STREAM_DESC* sd, ID3D12RootSignature*& rs, D3D12_SHADER_BYTECODE& cs, UINT& node)
{
    rs = nullptr, cs = {}, node = 0;
    size_t at[64];
    if (!StreamWalk(sd, at)) return false;
    const uint8_t* p = static_cast<const uint8_t*>(sd->pPipelineStateSubobjectStream);
    if (size_t a = at[D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE]) memcpy(&rs, p + a - 1, sizeof(rs));
    if (size_t a = at[D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS]) memcpy(&cs, p + a - 1, sizeof(cs));
    if (size_t a = at[D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK]) memcpy(&node, p + a - 1, 4);
    return cs.pShaderBytecode != nullptr;
}

HRESULT STDMETHODCALLTYPE Hook_XCreatePS(ID3D12Device2* dev, const D3D12_PIPELINE_STATE_STREAM_DESC* sd, REFIID riid, void** out)
{
    LdTimer lt(g_ldGfx);   // (compute PSOs made this way count here too)
    HRESULT hr = DcStreamCall(sd, false, [&](const D3D12_PIPELINE_STATE_STREAM_DESC* s) { return pc::Stream(dev, s, riid, out, [&] { return o_XCreatePS(dev, s, riid, out); }); });
    ID3D12RootSignature* rs;
    D3D12_SHADER_BYTECODE cs;
    UINT node;
    if (SUCCEEDED(hr) && out && *out && riid == __uuidof(ID3D12PipelineState) && ExpoStreamCS(sd, rs, cs, node))
        ExpoRecord(dev, static_cast<ID3D12PipelineState*>(*out), rs, node, cs, "CreatePipelineState");
    return hr;
}

HRESULT STDMETHODCALLTYPE Hook_XLibLoadP(ID3D12PipelineLibrary1* lib, LPCWSTR name, const D3D12_PIPELINE_STATE_STREAM_DESC* sd,
                                         REFIID riid, void** out)
{
    if ((pc::g_lib1 && lib == pc::g_lib1) || (pc::g_lib && static_cast<ID3D12PipelineLibrary*>(lib) == pc::g_lib)) return o_XLibLoadP(lib, name, sd, riid, out);   // (the mod's own cache)
    LdTimer lt(g_ldLib);
    HRESULT hr = DcStreamCall(sd, true, [&](const D3D12_PIPELINE_STATE_STREAM_DESC* s) { return o_XLibLoadP(lib, name, s, riid, out); });
    ID3D12RootSignature* rs;
    D3D12_SHADER_BYTECODE cs;
    UINT node;
    if (SUCCEEDED(hr) && out && *out && riid == __uuidof(ID3D12PipelineState) && ExpoStreamCS(sd, rs, cs, node)) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(lib->GetDevice(IID_PPV_ARGS(&dev)))) {
            ExpoRecord(dev, static_cast<ID3D12PipelineState*>(*out), rs, node, cs, "the pipeline library");
            dev->Release();
        }
    }
    return hr;
}

// --- the graphics PSO hooks (depth_clamp, ghdepthclamp.inc) ---------------------------------------------------------
// The game makes its post-process PSOs while it sets up its device - before InstallDxHooks - so these are hooked at once
// from camhook's worker (DxSkyEarly), on a dummy device of our own (the same vtable as the game's); ExpoInstall then
// leaves them alone. (They came with the 11-05 sky colour test, removed 11-17.)
using CreateGPSFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
using LibLoadGFn = HRESULT(STDMETHODCALLTYPE*)(ID3D12PipelineLibrary*, LPCWSTR, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**);
constexpr int SLOT_X_CREATEGPS = 10, SLOT_X_LIBLOADG = 9;
CreateGPSFn o_XCreateGPS;
LibLoadGFn o_XLibLoadG;

HRESULT STDMETHODCALLTYPE Hook_XCreateGPS(ID3D12Device* dev, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID riid, void** out)
{
    LdTimer lt(g_ldGfx);
    return DcClassicCall(d, false, [&](const D3D12_GRAPHICS_PIPELINE_STATE_DESC* x) {
        return pc::Gfx(dev, x, riid, out, [&] { return o_XCreateGPS(dev, x, riid, out); });   // (the mod's shader cache)
    });
}

HRESULT STDMETHODCALLTYPE Hook_XLibLoadG(ID3D12PipelineLibrary* lib, LPCWSTR name, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
                                         REFIID riid, void** out)
{
    if (pc::g_lib && lib == pc::g_lib) return o_XLibLoadG(lib, name, d, riid, out);   // (the mod's own cache: its desc is final already)
    LdTimer lt(g_ldLib);
    return DcClassicCall(d, true, [&](const D3D12_GRAPHICS_PIPELINE_STATE_DESC* x) { return o_XLibLoadG(lib, name, x, riid, out); });
}

bool g_gpsEarly, g_cpsEarly;
bool g_dcEarlyPs, g_dcEarlyLibG, g_dcEarlyLibP;   // depth_clamp's early hooks (ExpoInstall leaves those slots)
void SkyEarlyInstall()
{
    ID3D12Device* dev = nullptr;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        Log("early PSO hooks: dummy device FAILED - the hooks wait for the others");
        return;
    }
    g_gpsEarly = PatchSlot(dev, SLOT_X_CREATEGPS, (void*)&Hook_XCreateGPS, &o_XCreateGPS);
    g_cpsEarly = PatchSlot(dev, SLOT_X_CREATECPS, (void*)&Hook_XCreateCPS, &o_XCreateCPS);   // (the metering passes too)
    bool pcRs = PatchSlot(dev, 16, (void*)&Hook_PcRootSig, &pc::o_RootSig);   // CreateRootSignature: the shader cache's names
    if (!pcRs) Log("pso cache: root signature hook FAILED - no cache");
    if (g_gpsEarly) {   // every way of making a graphics PSO, before the game builds one: depth_clamp (ghdepthclamp.inc) when
                        // wanted, and the load timing either way (2026-12-03: so depth_clamp=0 logs are comparable)
        ID3D12Device2* d2 = nullptr;
        ID3D12Device1* d1 = nullptr;
        ID3D12PipelineLibrary* lib = nullptr;
        ID3D12PipelineLibrary1* lib1 = nullptr;
        g_dcEarlyPs = SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d2))) &&
                      PatchSlot(d2, SLOT_X_CREATEPS, (void*)&Hook_XCreatePS, &o_XCreatePS);
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))) && SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib)))) {
            g_dcEarlyLibG = PatchSlot(lib, SLOT_X_LIBLOADG, (void*)&Hook_XLibLoadG, &o_XLibLoadG);
            if (SUCCEEDED(lib->QueryInterface(IID_PPV_ARGS(&lib1))))
                g_dcEarlyLibP = PatchSlot(lib1, SLOT_X_LIBLOADP, (void*)&Hook_XLibLoadP, &o_XLibLoadP);
        }
        if (lib1) lib1->Release();
        if (lib) lib->Release();
        if (d1) d1->Release();
        if (d2) d2->Release();
        g_dcOn = g_dcEarlyPs && DcWanted();
    }
    Log("depth clamp %s", g_dcOn ? "ON (graphics PSOs without depth clip; near plane the game's own unless near_clip is set)" : "off");
    dev->Release();
    Log("early PSO hooks: CreateGraphicsPipelineState %s, CreateComputePipelineState %s", g_gpsEarly ? "in" : "FAILED",
        g_cpsEarly ? "in" : "FAILED");
}

// --- readback (for the log): the pass's 2x1 output, found through its descriptors ----------------------------------
ID3D12Resource* volatile g_lumTex[8];   // tiny float textures the game makes UAVs of (2x1: one per eye + spares)
volatile LONG g_lumTexN;
struct LumDesc { SIZE_T cpu; ID3D12Resource* res; };
LumDesc g_lumOrig[64];                   // where the game made those UAVs
volatile LONG g_lumOrigN;
LumDesc g_lumCopy[512];                  // their copies (ring)
volatile LONG g_lumCopyN;
struct LumGpu { UINT64 gpu; ID3D12Resource* res; };
LumGpu g_lumGpu[512];                    // copies that landed in shader-visible heaps (ring)
volatile LONG g_lumGpuN;
struct GpuHeap { SIZE_T cpu; UINT64 gpu; UINT n; };
// A ring (2026-12-05): FH3 has more than 64 shader-visible heaps - with a fixed 64 the later ones were never followed, the
// exposure pass's output landed in one of them, and max exposure lost track (chase view bright / dark). g_gHeapN counts
// every heap added; the newest kGHeaps are kept, and an address the game gives a new heap replaces its old entry.
constexpr LONG kGHeaps = 256;
GpuHeap g_gHeap[kGHeaps];
volatile LONG g_gHeapN;
inline LONG ExpoHeapCount() { LONG n = g_gHeapN; return n < kGHeaps ? n : kGHeaps; }
bool ExpoHeapAdd(SIZE_T cpu, UINT64 gpu, UINT n)   // (g_lumLock held) true: an entry new or changed
{
    LONG hn = ExpoHeapCount();
    for (LONG i = 0; i < hn; i++)
        if (g_gHeap[i].gpu == gpu) {
            if (g_gHeap[i].cpu == cpu && g_gHeap[i].n == n) return false;
            g_gHeap[i] = {cpu, gpu, n};
            return true;
        }
    LONG k = g_gHeapN;
    g_gHeap[k % kGHeaps] = {cpu, gpu, n};
    InterlockedExchange(&g_gHeapN, k + 1);
    return true;
}
UINT g_srvInc;
SRWLOCK g_lumLock = SRWLOCK_INIT;
struct LumBind { ID3D12GraphicsCommandList* volatile cl; ID3D12Resource* volatile res; };
LumBind g_lumBind[512];                  // per list (hashed): the tiny texture in its latest compute table
thread_local ID3D12GraphicsCommandList* t_xpCl;   // the list this thread set the exposure pass on, until it is read
thread_local bool t_xpArmed;
ID3D12Resource* g_xpRb;                  // readback ring: 64 slots of 512 bytes
uint8_t* g_xpRbMem;
volatile LONG g_xpRbState, g_xpSeq, g_xpFmt, g_xpReads, g_xpNoBind;
LONG ExpoSeqNow() { return g_xpSeq; }

// bytes per texel of the float formats read (0: not one of them); the first channel is read
UINT ExpoTexelBytes(UINT fmt)
{
    switch (fmt) {
    case DXGI_FORMAT_R16_FLOAT: case DXGI_FORMAT_R16_TYPELESS: return 2;
    case DXGI_FORMAT_R32_FLOAT: case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_TYPELESS: return 4;
    case DXGI_FORMAT_R32G32_FLOAT: case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R32G32B32A32_TYPELESS: return 16;
    default: return 0;
    }
}

bool ExpoTexel(const uint8_t* p, UINT fmt, float& v)
{
    if (!ExpoTexelBytes(fmt)) return false;
    bool half = fmt == DXGI_FORMAT_R16_FLOAT || fmt == DXGI_FORMAT_R16_TYPELESS || fmt == DXGI_FORMAT_R16G16_FLOAT ||
                fmt == DXGI_FORMAT_R16G16_TYPELESS || fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS;
    if (!half) {
        memcpy(&v, p, 4);
        return true;
    }
    uint16_t h;
    memcpy(&h, p, 2);
    uint32_t s = (h & 0x8000u) << 16, e = (h >> 10) & 31, m = h & 0x3ff;
    uint32_t f = !e ? s : e == 31 ? s | 0x7f800000u | (m << 13) : s | ((e + 112) << 23) | (m << 13);
    memcpy(&v, &f, 4);
    return true;
}

void ExpoAddGpu(SIZE_T cpu, ID3D12Resource* res)   // (g_lumLock held)
{
    LONG hn = ExpoHeapCount();
    for (LONG i = 0; i < hn; i++) {
        const GpuHeap& h = g_gHeap[i];
        if (cpu >= h.cpu && cpu < h.cpu + SIZE_T(h.n) * g_srvInc) {
            LONG k = g_lumGpuN;
            g_lumGpu[k & 511] = {h.gpu + (cpu - h.cpu), res};
            InterlockedExchange(&g_lumGpuN, k + 1);
            return;
        }
    }
}

void ExpoAddDesc(SIZE_T cpu, ID3D12Resource* res, bool orig)
{
    AcquireSRWLockExclusive(&g_lumLock);
    if (orig) {
        // a slot the game writes again (its new texture after a resize) replaces the old entry; full: the oldest goes
        static LONG ring;
        LONG k = g_lumOrigN, at = -1;
        for (LONG i = 0; i < k && at < 0; i++)
            if (g_lumOrig[i].cpu == cpu) at = i;
        if (at < 0 && k >= 64) at = ring++ & 63;
        if (at >= 0) g_lumOrig[at] = {cpu, res};
        else g_lumOrig[k] = {cpu, res}, InterlockedExchange(&g_lumOrigN, k + 1);
    } else {
        LONG k = g_lumCopyN;
        g_lumCopy[k & 511] = {cpu, res};
        InterlockedExchange(&g_lumCopyN, k + 1);
    }
    InterlockedIncrement(&g_lumDescN);
    ExpoAddGpu(cpu, res);
    ReleaseSRWLockExclusive(&g_lumLock);
}

void ExpoNoteCopy(UINT n, SIZE_T dst, SIZE_T src)
{
    if (!g_srvInc || !n) return;
    SIZE_T end = src + SIZE_T(n) * g_srvInc;
    LumDesc hit[8];
    int nh = 0;
    AcquireSRWLockShared(&g_lumLock);
    LONG no = g_lumOrigN, nc = g_lumCopyN;
    for (LONG i = 0; i < no && nh < 8; i++)
        if (g_lumOrig[i].cpu >= src && g_lumOrig[i].cpu < end) hit[nh++] = {dst + (g_lumOrig[i].cpu - src), g_lumOrig[i].res};
    // copies of copies: only the newest 32 (the game copies the brightness texture's view from its own slots; scanning all
    // 512 on every descriptor copy was a CPU cost on the render thread, 2026-11-14)
    for (LONG j = 0; j < 32 && j < nc && nh < 8; j++) {
        const LumDesc& c = g_lumCopy[((nc - 1 - j) % 512 + 512) % 512];
        if (c.res && c.cpu >= src && c.cpu < end) hit[nh++] = {dst + (c.cpu - src), c.res};
    }
    ReleaseSRWLockShared(&g_lumLock);
    for (int i = 0; i < nh; i++) ExpoAddDesc(hit[i].cpu, hit[i].res, false);
}

void STDMETHODCALLTYPE Hook_XCreateUAV(ID3D12Device* d, ID3D12Resource* res, ID3D12Resource* cnt,
                                       const D3D12_UNORDERED_ACCESS_VIEW_DESC* desc, D3D12_CPU_DESCRIPTOR_HANDLE h)
{
    o_XCreateUAV(d, res, cnt, desc, h);
    if (!res) return;
    D3D12_RESOURCE_DESC rd = res->GetDesc();
#ifdef GH_EXPO_TEXEL1
    const UINT64 kMinW = 6;   // (FH5: the pass stores texels 0-5; its 1-texel second output is not it)
#else
    const UINT64 kMinW = 2;
#endif
    if (rd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || rd.Width < kMinW || rd.Width > 8 || rd.Height > 2 ||
        rd.DepthOrArraySize != 1)
        return;
    float probe;
    uint8_t zero[4] = {};
    if (!ExpoTexel(zero, UINT(rd.Format), probe)) return;
    if (!g_srvInc) g_srvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    LONG n = g_lumTexN;
    for (LONG i = 0; i < n && i < 8; i++)
        if (g_lumTex[i] == res) {
            ExpoAddDesc(h.ptr, res, true);   // another UAV of a known one
            return;
        }
    // Full: the oldest goes (FH4 since 2026-12-04, missed in FH3). The game makes a new one at every live size change; the
    // 9th was not taken, and the first command list after that resize failed its Close (2026-12-22, the 6th change of a
    // session: exe+0x1F28D82, E_FAIL). The old one keeps our reference (a list in flight may still name it): a few bytes each.
    static LONG ring;
    res->AddRef();   // (kept: read from command lists later)
    if (n >= 8) {
        LONG k = ring++ & 7;
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&g_lumTex[k]), res);
    } else {
        g_lumTex[n] = res;
        InterlockedExchange(&g_lumTexN, n + 1);
    }
    ExpoAddDesc(h.ptr, res, true);
    Log("max exposure: small float texture #%ld %llux%u format %u (UAV %s)", n < 8 ? n + 1 : 8 + ring, rd.Width, rd.Height, UINT(rd.Format),
        desc ? "with a view description" : "of the whole texture");
}

void STDMETHODCALLTYPE Hook_XCopyDescs(ID3D12Device* d, UINT nd, const D3D12_CPU_DESCRIPTOR_HANDLE* ds, const UINT* dn, UINT ns,
                                       const D3D12_CPU_DESCRIPTOR_HANDLE* ss, const UINT* sn, D3D12_DESCRIPTOR_HEAP_TYPE type)
{
    o_XCopyDescs(d, nd, ds, dn, ns, ss, sn, type);
    if (type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !g_lumDescN || !ds || !ss) return;
    UINT di = 0, dk = 0, si = 0, sk = 0;   // range by range, both lists together
    while (di < nd && si < ns) {
        UINT dlen = dn ? dn[di] : 1, slen = sn ? sn[si] : 1;
        if (dk >= dlen) { di++, dk = 0; continue; }
        if (sk >= slen) { si++, sk = 0; continue; }
        UINT run = dlen - dk < slen - sk ? dlen - dk : slen - sk;
        ExpoNoteCopy(run, ds[di].ptr + SIZE_T(dk) * g_srvInc, ss[si].ptr + SIZE_T(sk) * g_srvInc);
        dk += run, sk += run;
    }
}

HRESULT STDMETHODCALLTYPE Hook_XCreateHeap(ID3D12Device* d, const D3D12_DESCRIPTOR_HEAP_DESC* hd, REFIID riid, void** out)
{
    HRESULT hr = o_XCreateHeap(d, hd, riid, out);
    if (SUCCEEDED(hr) && hd && out && *out && riid == __uuidof(ID3D12DescriptorHeap) &&
        hd->Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV && (hd->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) {
        if (!g_srvInc) g_srvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        auto* h = static_cast<ID3D12DescriptorHeap*>(*out);
        AcquireSRWLockExclusive(&g_lumLock);
        ExpoHeapAdd(h->GetCPUDescriptorHandleForHeapStart().ptr, h->GetGPUDescriptorHandleForHeapStart().ptr, hd->NumDescriptors);
        ReleaseSRWLockExclusive(&g_lumLock);
    }
    return hr;
}

volatile LONG g_xpTblLogs;
// SetDescriptorHeaps: heaps made before the mod loaded (FH4: its main shader-visible heap, 2026-11-04 - its tables
// pointed into a heap CreateDescriptorHeap never showed us) are learnt when the game binds them
using SetHeapsFn = void(STDMETHODCALLTYPE*)(ID3D12GraphicsCommandList*, UINT, ID3D12DescriptorHeap* const*);
constexpr int SLOT_X_SETHEAPS = 28;
SetHeapsFn o_XSetHeaps;
void STDMETHODCALLTYPE Hook_XSetHeaps(ID3D12GraphicsCommandList* cl, UINT n, ID3D12DescriptorHeap* const* hs)
{
    o_XSetHeaps(cl, n, hs);
    if (!hs || !g_lumTexN) return;
    for (UINT i = 0; i < n; i++) {
        ID3D12DescriptorHeap* h = hs[i];
        if (!h) continue;
        D3D12_DESCRIPTOR_HEAP_DESC hd = h->GetDesc();
        if (hd.Type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !(hd.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)) continue;
        UINT64 gpu = h->GetGPUDescriptorHandleForHeapStart().ptr;
        LONG k = ExpoHeapCount();
        bool known = false;
        for (LONG j = 0; j < k && !known; j++) known = g_gHeap[j].gpu == gpu;
        if (known) continue;
        if (!g_srvInc) {
            ID3D12Device* d = nullptr;
            if (SUCCEEDED(h->GetDevice(IID_PPV_ARGS(&d)))) g_srvInc = d->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV), d->Release();
        }
        AcquireSRWLockExclusive(&g_lumLock);
        known = false;
        bool added = false;
        if (ExpoHeapAdd(h->GetCPUDescriptorHandleForHeapStart().ptr, gpu, hd.NumDescriptors)) {
            added = true;
            // descriptors already followed that sit in this heap (written before we knew it)
            LONG no = g_lumOrigN, nc = g_lumCopyN;
            for (LONG j = 0; j < no; j++) ExpoAddGpu(g_lumOrig[j].cpu, g_lumOrig[j].res);
            for (LONG j = 0; j < 512 && j < nc; j++)
                if (g_lumCopy[j].res) ExpoAddGpu(g_lumCopy[j].cpu, g_lumCopy[j].res);
        }
        ReleaseSRWLockExclusive(&g_lumLock);
        static LONG nLearnt;   // (the first 40)
        if (added && InterlockedIncrement(&nLearnt) <= 40) Log("max exposure: shader-visible heap learnt from SetDescriptorHeaps (%u descriptors)", hd.NumDescriptors);
    }
}

void STDMETHODCALLTYPE Hook_XSetCTable(ID3D12GraphicsCommandList* cl, UINT param, D3D12_GPU_DESCRIPTOR_HANDLE g)
{
    o_XSetCTable(cl, param, g);
    LONG n = g_lumGpuN;
    if (t_xpArmed && t_xpCl == cl && n && g_xpTblLogs < 8) {   // (once copies are known)   // (the first few: where the pass's tables point)
        long long best = LLONG_MAX, bestBelow = LLONG_MAX;
        for (LONG k = n - 1; k >= 0 && k >= n - 512; k--) {
            long long dd = (long long)(g_lumGpu[k & 511].gpu - g.ptr) / (long long)(g_srvInc ? g_srvInc : 1);
            if (dd >= 0 && dd < best) best = dd;
            if (dd < 0 && -dd < bestBelow) bestBelow = -dd;
        }
        LONG hn = ExpoHeapCount(), inHeap = -1;
        for (LONG i = 0; i < hn; i++)
            if (g.ptr >= g_gHeap[i].gpu && g.ptr < g_gHeap[i].gpu + UINT64(g_gHeap[i].n) * g_srvInc) inHeap = i + 1;
        InterlockedIncrement(&g_xpTblLogs);
        Log("max exposure: the pass's table, param %u, in heap %ld: nearest small texture %lld descriptors after its start, "
            "%lld before (%ld GPU copies known)", param, inHeap, best == LLONG_MAX ? -1 : best,
            bestBelow == LLONG_MAX ? -1 : bestBelow, n);
    }
    if (!n || !g_srvInc) return;
    // Only where it is used: ExpoBarrierCheck reads this bind only on the list the exposure pass is armed on. Scanning up to
    // 512 copies on EVERY compute table bind (thousands a frame) cost FH3 ~10% of its frame rate on the render thread
    // (2026-11-14: 62-70 pairs/s at 74-85% GPU vs 72 with 1.3.0, which had none of this).
    if (!(t_xpArmed && t_xpCl == cl)) return;
    UINT64 lo = g.ptr, hi = g.ptr + 64ull * g_srvInc;
    for (LONG k = n - 1; k >= 0 && k >= n - 512; k--) {   // newest first
        const LumGpu& e = g_lumGpu[k & 511];
        if (e.gpu >= lo && e.gpu < hi) {
            LumBind& lb = g_lumBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
            lb.cl = cl, lb.res = e.res;
            return;
        }
    }
}

void ExpoRbMake(ID3D12GraphicsCommandList* cl)
{
    if (InterlockedCompareExchange(&g_xpRbState, 1, 0) != 0) return;
    ID3D12Device* dev = nullptr;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 64 * 512;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = cl->GetDevice(IID_PPV_ARGS(&dev));
    if (SUCCEEDED(hr)) hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                         nullptr, IID_PPV_ARGS(&g_xpRb));
    if (SUCCEEDED(hr)) hr = g_xpRb->Map(0, nullptr, reinterpret_cast<void**>(&g_xpRbMem));
    if (dev) dev->Release();
    if (SUCCEEDED(hr)) memset(g_xpRbMem, 0, 64 * 512);
    else Log("max exposure: readback buffer FAILED (0x%08lx) - no brightness in the log", hr);
    InterlockedExchange(&g_xpRbState, SUCCEEDED(hr) ? 2 : 3);
}

// the pass is done on this list: its texture into the ring (state: the texture's state now)
// Chase view (2026-12-06, from FH4 - GrayHorizon: chase cam far too bright with a car's own exposure on): the outside meter
// and its offsets (the menu's exposure, the car's own) are for the cockpit's dark interior. Behind the car there is no
// interior and the game's own metering is right (FH4: +3 stops on a car made the chase view 4-6 stops too bright), so
// the chase view keeps the game's exposure. [settings] chase_exposure=1: ours there too (the old way). Read every 5 s.
bool ExpoChaseGame()
{
    static ULONGLONG at;
    static bool game = true;
    ULONGLONG now = GetTickCount64();
    if (!at || now - at > 5000) {
        at = now;
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        bool g = GetPrivateProfileIntW(L"settings", L"chase_exposure", 0, ini) == 0;
        static int said = -1;
        if (said != int(g)) Log("exposure: chase view %s (chase_exposure)", g ? "keeps the game's own exposure" : "gets ours too"), said = int(g);
        game = g;
    }
    return game;
}
bool ExpoMwWanted()
{
    if (g_chaseOwn && ExpoChaseGame()) return false;   // chase view: the game's own exposure (above)
    // hood / bumper (FH4 2026-12-09): the cockpit's motion model, but no cockpit to light - as the chase view
    if (g_outsideCam != 0 && ExpoChaseGame()) return false;
#ifdef GH_EXPO_ENTRYHOLD
    if (g_xpOn && !g_xpMeter && g_holdTgtOk && (g_holdOn || g_roofBoost > 0.02f) && GetTickCount64() - g_xpFeedT < 300)
        return true;
#endif
#ifdef GH_EXPO_TEXEL1
    return g_xpOn && (g_xpMeter || g_xpOffQ) && g_mwValid && g_mwKEOk && GetTickCount64() - g_xpFeedT < 300;
#else
    return g_xpOn && g_xpMeter && g_mwValid && GetTickCount64() - g_xpFeedT < 300;   // (the 3D view runs)
#endif
}

bool ExpoMwMake(ID3D12GraphicsCommandList* cl)
{
    if (g_mwUp) return true;
    static volatile LONG failed;
    if (failed) return false;
    ID3D12Device* dev = nullptr;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 512 * 64;   // (512 per slot: copy offsets must be 512-aligned unless the runtime relaxes it - Windows 10 does not)
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ID3D12Resource* up = nullptr;
    HRESULT hr = cl->GetDevice(IID_PPV_ARGS(&dev));
    if (SUCCEEDED(hr)) hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                         IID_PPV_ARGS(&up));
    if (SUCCEEDED(hr)) hr = up->Map(0, nullptr, reinterpret_cast<void**>(&g_mwUpMem));
    if (dev) dev->Release();
    if (FAILED(hr)) {
        if (up) up->Release();
        InterlockedExchange(&failed, 1);
        Log("outside meter: upload buffer FAILED (0x%08lx) - the game's own exposure stays", hr);
        return false;
    }
    g_mwUp = up;
    return true;
}

// the pass is done on this list: its texture into the readback ring (every 8th) and our brightness into texel 0
// (every pass, outside meter on and the 3D view running). state: the texture's state now.
void ExpoRead(ID3D12GraphicsCommandList* cl, D3D12_RESOURCE_STATES state, ID3D12Resource* only)
{
    t_xpArmed = false;
    LumBind& lb = g_lumBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
    ID3D12Resource* rt = lb.cl == cl ? lb.res : g_lumTexN == 1 ? g_lumTex[0] : nullptr;
    if (!rt) {
        InterlockedIncrement(&g_xpNoBind);
        return;
    }
    if (only && only != rt) return;
    bool doRead = !((g_xpSeq & 7) && g_xpRbState == 2 && g_xpSeq > 24);   // (every 8th is plenty for a log)
    D3D12_RESOURCE_DESC rd = rt->GetDesc();
    bool half = rd.Format == DXGI_FORMAT_R16_FLOAT || rd.Format == DXGI_FORMAT_R16_TYPELESS;
    bool doWrite = ExpoMwWanted() && (rd.Format == DXGI_FORMAT_R32_FLOAT || rd.Format == DXGI_FORMAT_R32_TYPELESS || half) &&
                   ExpoMwMake(cl);
    if (doRead) {
        if (g_xpRbState == 0) ExpoRbMake(cl);
        doRead = g_xpRbState == 2;
    }
    LONG slot = 0;
    if (doRead) {
        InterlockedIncrement(&g_xpReads);
        InterlockedExchange(&g_xpFmt, LONG(rd.Format));
        slot = (InterlockedIncrement(&g_xpSeq) & ~7) / 8 & 63;   // (the 8th's own slot)
        g_xpSlotC[slot] = t_xpPassC;   // (pass patch: taken off again in ExpoLatestSlot)
    } else InterlockedIncrement(&g_xpSeq);
    if (!doRead && !doWrite) return;
    auto bar = [&](D3D12_RESOURCE_STATES a, D3D12_RESOURCE_STATES b2) {
        if (a == b2) return;
        D3D12_RESOURCE_BARRIER t{};
        t.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        t.Transition.pResource = rt;
        t.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        t.Transition.StateBefore = a;
        t.Transition.StateAfter = b2;
        if (o_Barrier) o_Barrier(cl, 1, &t);
        else cl->ResourceBarrier(1, &t);
    };
    if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {   // the pass's writes done
        D3D12_RESOURCE_BARRIER u{};
        u.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        u.UAV.pResource = rt;
        if (o_Barrier) o_Barrier(cl, 1, &u);
        else cl->ResourceBarrier(1, &u);
    }
    D3D12_RESOURCE_STATES cur = state;
    if (doRead) {
        bar(cur, D3D12_RESOURCE_STATE_COPY_SOURCE);
        cur = D3D12_RESOURCE_STATE_COPY_SOURCE;
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = g_xpRb;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = UINT64(slot) * 512;
#ifdef GH_EXPO_TEXEL1
        const UINT rbW = 6;   // (texel 5: the raw brightness)
#else
        const UINT rbW = 2;
#endif
        dst.PlacedFootprint.Footprint = {rd.Format, rbW, 1, 1, 256};
        src.pResource = rt;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_BOX box = {0, 0, 0, rbW, 1, 1};
        cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    }
    if (doWrite) {
        LARGE_INTEGER q, fq;
        QueryPerformanceCounter(&q);
        QueryPerformanceFrequency(&fq);
        float dt = g_mwLastQpc.QuadPart ? float(double(q.QuadPart - g_mwLastQpc.QuadPart) / double(fq.QuadPart)) : 1.f;
        g_mwLastQpc = q;
        float tgt = g_mwTarget;
#ifdef GH_EXPO_SMOOTH
        {   // the meter's target averaged first (FH4's "bright / dim pulsing", 2026-12-13): the meter moved the target by a stop
            // or two from one moment to the next (how much outside is in view), and the ~1 s ease below followed each move -
            // an averaged target, then the ease, gives smooth changes. Snaps (cuts, back from a menu) take it at once.
            static float s_sm;
            static bool s_have;
            if (!s_have || g_mwSnap || dt > 0.5f || !g_xpMeter) s_sm = tgt, s_have = true;
            else s_sm += (tgt - s_sm) * (1.f - expf(-dt / GH_EXPO_SMOOTH));
            tgt = s_sm;
        }
#endif
#ifdef GH_EXPO_ENTRYHOLD
        if (!g_xpMeter) InterlockedIncrement(&g_holdWrites);   // (the follower's target: hold and boost)
#endif
        if (g_mwSnap || dt > 0.5f || !g_xpMeter) g_mwCur = tgt, g_mwSnap = false;   // (a cut / back from a menu: the fresh value)
        else g_mwCur += (tgt - g_mwCur) * (1.f - expf(-dt / 1.f));      // (~1 s, an eye adapting)
#ifdef GH_EXPO_TEXEL1
        float v = exp2f(fminf(fmaxf(g_mwKE - (g_mwCur - ExpoOffStops()), -30.f), 30.f));   // texel 1: the exposure
        const UINT dstX = 1;
#else
        float v = exp2f(ExpoLimitL(g_mwCur - ExpoOffStops()));   // (offset + = brighter: less brightness; limits)
        const UINT dstX = 0;
#endif
        g_mpLastV = log2f(v), g_mpLastT = GetTickCount64();   // (pass patch)
        LONG ws = InterlockedIncrement(&g_mwSlot) & 63;
        if (half) {   // (float -> half, round to nearest; the values are well inside its range)
            uint32_t f;
            memcpy(&f, &v, 4);
            uint32_t sgn = (f >> 16) & 0x8000u, ex = (f >> 23) & 0xff, m = f & 0x7fffffu;
            uint16_t h = ex < 103 ? uint16_t(sgn) : ex > 142 ? uint16_t(sgn | 0x7bffu)
                       : ex < 113 ? uint16_t(sgn | ((m | 0x800000u) >> (126 - ex)))
                                  : uint16_t(sgn | ((ex - 112) << 10) | ((m + 0x1000u) >> 13));
            memcpy(g_mwUpMem + size_t(ws) * 512, &h, 2);
        } else memcpy(g_mwUpMem + size_t(ws) * 512, &v, 4);
        bar(cur, D3D12_RESOURCE_STATE_COPY_DEST);
        cur = D3D12_RESOURCE_STATE_COPY_DEST;
        D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
        dst.pResource = rt;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        src.pResource = g_mwUp;
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint.Offset = UINT64(ws) * 512;
        src.PlacedFootprint.Footprint = {half ? DXGI_FORMAT_R16_FLOAT : DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 256};
        D3D12_BOX box = {0, 0, 0, 1, 1, 1};
        cl->CopyTextureRegion(&dst, dstX, 0, 0, &src, &box);
        InterlockedIncrement(&g_mwWrites);
    }
    bar(cur, state);
}

// what the pass wrote a little while ago (the slot two copies back): brightness, exposure
bool ExpoLatestSlot(float& lum, float& expo)
{
    LONG s = g_xpSeq;
    if (g_xpRbState != 2 || s < 40) return false;
    LONG si = ((s - 16) & ~7) / 8 & 63;
    const uint8_t* p = g_xpRbMem + si * 512;
    UINT f = UINT(g_xpFmt);
    if (!(ExpoTexel(p, f, lum) && ExpoTexel(p + ExpoTexelBytes(f), f, expo))) return false;
    float c = g_xpSlotC[si];   // (pass patch: the game's own value = stored / 2^C; its exposure moved the other way)
    if (c != 0.f) lum *= exp2f(-c), expo *= exp2f(c);
    return true;
}
#ifdef GH_EXPO_TEXEL1
bool ExpoRawSlot(float& raw)   // FH5: texel 5 of the same slot, the frame's own metered brightness (not adapted)
{
    LONG s = g_xpSeq;
    if (g_xpRbState != 2 || s < 40) return false;
    const uint8_t* p = g_xpRbMem + (((s - 16) & ~7) / 8 & 63) * 512;
    UINT f = UINT(g_xpFmt);
    return ExpoTexel(p + 5 * ExpoTexelBytes(f), f, raw) && raw > 0.f && raw < 1e9f;
}
#endif


// --- outside meter (2026-11-05 TEST, GrayHorizon: "meter outside the car") --------------------------------------------------
// FH4 meters its exposure with a histogram of the whole view (no cockpit handling on PC; its weighted method with a
// cockpit stencil weight is built but never run - the switch is in protected code). So we measure ourselves: right
// after the mod's per-frame depth snapshot (TaaDepthCopy), one 16x16 group samples the resolved HDR scene on a 64x64
// grid and sums log2(luminance) over all samples and over the ones farther than meter_near_m (reverse infinite depth
// d = near / distance: outside = d <= near / meter_near_m; the sky is 0). Read back like the exposure readback.
// The follower (expo_meter=1): during the game's own exposure (a start / cut) it learns K = game log2 brightness -
// our all-sample mean; then the brightness the tone map reads becomes (our outside mean, smoothed ~1 s) + K - offset.
const char kMeterHlsl[] = R"(
cbuffer C : register(b0) { float g_nearCut; float3 g_pad; };
Texture2D<float4> Scene : register(t0);
Texture2D<float> Depth : register(t1);
RWStructuredBuffer<float4> Out : register(u0);
groupshared float4 s_acc[256];
[numthreads(16, 16, 1)]
void CS(uint3 gi : SV_GroupThreadID, uint li : SV_GroupIndex)
{
    uint w, h, dw, dh;
    Scene.GetDimensions(w, h);
    Depth.GetDimensions(dw, dh);
    float4 acc = 0;
    for (uint j = 0; j < 4; j++)
        for (uint i = 0; i < 4; i++) {
            float2 uv = (float2(gi.x * 4 + i, gi.y * 4 + j) + 0.5) / 64.0;
            float3 c = Scene.Load(int3(uv * float2(w, h), 0)).rgb;
            float d = Depth.Load(int3(uv * float2(dw, dh), 0));
            float lum = dot(c, float3(0.212671, 0.715160, 0.072169));
            if (lum > 1e-6 && lum < 1e6) {
                float l = log2(lum);
                acc.x += l;
                acc.y += 1;
                if (d <= g_nearCut) { acc.z += l; acc.w += 1; }
            }
        }
    s_acc[li] = acc;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 128; s > 0; s >>= 1) {
        if (li < s) s_acc[li] += s_acc[li + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (li == 0) Out[0] = s_acc[0];
}
)";
ID3D12PipelineState* g_meterPso;
ID3D12Resource *g_meterBuf, *g_meterRb;
uint8_t* g_meterRbMem;
UINT64 g_meterFence[16];
volatile LONG g_meterSlot, g_meterRuns, g_meterSkips, g_meterFailed;
volatile LONG g_meterSkipNew, g_meterSkipList, g_meterSkipFmt;   // (why: scene not seen before / its list did not move it / format)
float g_meterNearDefault = 0.1f;      // meter_near_plane: when the camera gives none (FH3 11-05: 0; FH4 measured 0.1)
volatile float g_meterNear;           // the camera near plane of the latest run (log)
// The scene image's state where the meter runs = its state after the lists SENT so far (FH3 11-05: the game records the
// next frame's lists while this one runs, so "the last barrier recorded" belongs to a list not sent yet). Per list
// that moves a tracked scene: its last state in the recording, made ready at the list's Close (only if that recording
// moved it) and applied when the list is submitted (dxhook's ExecuteCommandLists -> MeterExecMark).
struct MeterList { ID3D12CommandList* cl; D3D12_RESOURCE_STATES st; LONG64 rec, closed; bool ready; };
struct MeterTrack {
    ID3D12Resource* volatile res;
    MeterList ls[16];
    LONG n;
    D3D12_RESOURCE_STATES execSt;   // after the lists sent so far
    volatile bool execOk;
    SRWLOCK lk;
};
MeterTrack g_mtrack[4];
volatile LONG64 g_meterTick;
MeterList* MeterListOf(MeterTrack& t, ID3D12CommandList* cl, bool add)
{
    for (LONG i = 0; i < t.n; i++)
        if (t.ls[i].cl == cl) return &t.ls[i];
    if (!add) return nullptr;
    LONG i = t.n < 16 ? t.n++ : LONG(InterlockedIncrement64(&g_meterTick) & 15);   // (full: reuse one)
    t.ls[i] = MeterList{cl, D3D12_RESOURCE_STATE_COMMON, 0, 0, false};
    return &t.ls[i];
}
void MeterTrackBarriers(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    for (UINT i = 0; i < n; i++) {
        if (b[i].Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION) continue;
        for (auto& t : g_mtrack)
            if (t.res && t.res == b[i].Transition.pResource) {
                AcquireSRWLockExclusive(&t.lk);
                if (MeterList* m = MeterListOf(t, cl, true)) m->st = b[i].Transition.StateAfter, m->rec = InterlockedIncrement64(&g_meterTick);
                ReleaseSRWLockExclusive(&t.lk);
            }
    }
}
void MeterOnClose(ID3D12GraphicsCommandList* cl)   // (the Close hook)
{
    for (auto& t : g_mtrack) {
        if (!t.res || !t.n) continue;
        AcquireSRWLockExclusive(&t.lk);
        if (MeterList* m = MeterListOf(t, cl, false)) {
            m->ready = m->rec > m->closed;   // (this recording moved it)
            m->closed = InterlockedIncrement64(&g_meterTick);
        }
        ReleaseSRWLockExclusive(&t.lk);
    }
}
void MeterExecMark(ID3D12CommandList* const* l, UINT n)   // (right before each submit, in order)
{
    if (!g_mtrack[0].res) return;
    for (auto& t : g_mtrack) {
        if (!t.res || !t.n) continue;
        AcquireSRWLockExclusive(&t.lk);
        for (UINT i = 0; i < n; i++)
            if (MeterList* m = MeterListOf(t, l[i], false))
                if (m->ready) t.execSt = m->st, t.execOk = true;
        ReleaseSRWLockExclusive(&t.lk);
    }
}

bool MeterInit(ID3D12Device* dev)
{
    if (g_meterPso) return true;
    if (g_meterFailed || !g_taa.rs) return false;
    ID3DBlob *cs = nullptr, *err = nullptr;
    bool ok = SUCCEEDED(D3DCompile(kMeterHlsl, sizeof(kMeterHlsl) - 1, nullptr, nullptr, nullptr, "CS", "cs_5_0",
                                   D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &cs, &err));
    if (!ok) Log("outside meter: shader compile FAILED: %s", err ? (const char*)err->GetBufferPointer() : "?");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = g_taa.rs;
    if (ok) pd.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
    ok = ok && SUCCEEDED(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&g_meterPso)));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT}, rp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = 256;
    bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ok = ok && SUCCEEDED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                                      nullptr, IID_PPV_ARGS(&g_meterBuf)));
    bd.Width = 256 * 16;
    bd.Flags = D3D12_RESOURCE_FLAG_NONE;
    ok = ok && SUCCEEDED(dev->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                      IID_PPV_ARGS(&g_meterRb)));
    ok = ok && SUCCEEDED(g_meterRb->Map(0, nullptr, reinterpret_cast<void**>(&g_meterRbMem)));
    if (cs) cs->Release();
    if (err) err->Release();
    if (!ok) {
        InterlockedExchange(&g_meterFailed, 1);
        Log("outside meter: setup FAILED - the game's own metering stays");
        return false;
    }
    memset(g_meterRbMem, 0, 256 * 16);
    Log("outside meter: ready (outside = farther than %.1f m)", g_meterNearM);
    return true;
}

DXGI_FORMAT MeterSrvFormat(DXGI_FORMAT f)
{
    switch (f) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R32G32B32A32_FLOAT: case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R32G32B32_FLOAT: return f;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

// right after TaaDepthCopy (dxhook): the job's resolved scene + the fresh depth snapshot
void MeterRun(ID3D12CommandQueue* q, const TaaJob& j)
{
#ifdef GH_EXPO_ENTRYHOLD
    if (!g_xpOn || !j.scene || !g_taa.depth || !g_taa.list) return;   // (FH3: also for the roofed-car boost)
#else
    if (!g_xpMeter || !g_xpOn || !j.scene || !g_taa.depth || !g_taa.list) return;
#endif
    g_meterMode = j.msaa ? 0 : 1;   // (see g_meterMode; from the capture itself - FH3 11-14: guessed from the scene image, MSAA off
                                    //  still read as MSAA, its K drove the picture 8 stops dark)
    {   // only with this frame's depth (2026-11-14, FH4 + OpenXR Toolkit: bad runs read the same scene and depth textures as
        // good ones - left-eye frames with the depth still the right eye's, the views 11 deg apart: "outside" samples on the
        // cabin, 4+ stops too dark). TaaDepthCopy counts the snapshots it takes; none since the last run = skip.
        static LONG lastDepth = -1;
        static volatile LONG staleSkips;
        LONG ds = g_depthSeq;
        if (ds == lastDepth) {
            if (InterlockedIncrement(&staleSkips) % 200 == 1) Log("meter: run skipped - no fresh depth snapshot for this frame (%ld so far)", staleSkips);
            return;
        }
        lastDepth = ds;
    }
    // the scene's state at the end of its list: known only if that list moved it (tracked by the barrier hook)
    MeterTrack* tr = nullptr;
    for (auto& t : g_mtrack) if (t.res == j.scene) tr = &t;
    if (!tr) {
        for (auto& t : g_mtrack)
            if (!t.res) {
                InitializeSRWLock(&t.lk);
                t.n = 0, t.execOk = false;
                InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&t.res), j.scene);
                break;
            }
        InterlockedIncrement(&g_meterSkips);
        InterlockedIncrement(&g_meterSkipNew);
        return;
    }
    if (!tr->execOk) {   // (no list that moved it has been sent yet)
        InterlockedIncrement(&g_meterSkips);
        InterlockedIncrement(&g_meterSkipList);
        return;
    }
    D3D12_RESOURCE_STATES st = tr->execSt;
    D3D12_RESOURCE_DESC sd = j.scene->GetDesc();
    DXGI_FORMAT sf = MeterSrvFormat(sd.Format);
    float nearZ = j.e.camNear > 0.f ? j.e.camNear : g_meterNearDefault;
    if (sf == DXGI_FORMAT_UNKNOWN || sd.SampleDesc.Count != 1) {
        InterlockedIncrement(&g_meterSkips);
        if (InterlockedIncrement(&g_meterSkipFmt) == 1)
            Log("outside meter: the scene image is format %u, %u samples - not one it reads", UINT(sd.Format), sd.SampleDesc.Count);
        return;
    }
    ID3D12Device* dev = nullptr;
    if (FAILED(q->GetDevice(IID_PPV_ARGS(&dev)))) return;
    if (!MeterInit(dev)) {
        dev->Release();
        return;
    }
    Taa& t = g_taa;
    UINT ai;
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    D3D12_GPU_DESCRIPTOR_HANDLE g;
    ID3D12GraphicsCommandList* l = TaaBegin(&ai, &h, &g, g_meterPso);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MipLevels = 1;
    sv.Format = sf;
    dev->CreateShaderResourceView(j.scene, &sv, h);
    h.ptr += t.inc;
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    dev->CreateShaderResourceView(t.depth, &sv, h);
    h.ptr += t.inc;
    dev->CreateShaderResourceView(nullptr, &sv, h);   // t2 unused
    h.ptr += t.inc;
    D3D12_UNORDERED_ACCESS_VIEW_DESC uv{};
    uv.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uv.Buffer.NumElements = 1;
    uv.Buffer.StructureByteStride = 16;
    dev->CreateUnorderedAccessView(g_meterBuf, nullptr, &uv, h);
    h.ptr += t.inc;
    dev->CreateUnorderedAccessView(nullptr, nullptr, &uv, h);   // u1 unused
    const D3D12_RESOURCE_STATES kSrv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    bool move = !(st & kSrv) || (st & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_UNORDERED_ACCESS |
                                       D3D12_RESOURCE_STATE_COPY_DEST | D3D12_RESOURCE_STATE_RESOLVE_DEST));
    if (move) TaaBarrier(l, j.scene, st, kSrv);
    ID3D12DescriptorHeap* heaps[] = {t.heap};
    l->SetDescriptorHeaps(1, heaps);
    l->SetComputeRootSignature(t.rs);
    float c[4] = {nearZ / (g_meterNearM > 0.1f ? g_meterNearM : 0.1f), 0, 0, 0};
    l->SetComputeRoot32BitConstants(0, 4, c, 0);
    l->SetComputeRootDescriptorTable(1, g);
    l->Dispatch(1, 1, 1);
    if (move) TaaBarrier(l, j.scene, kSrv, st);
    LONG slot = g_meterSlot & 15;
    TaaBarrier(l, g_meterBuf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    l->CopyBufferRegion(g_meterRb, UINT64(slot) * 256, g_meterBuf, 0, 16);
    TaaBarrier(l, g_meterBuf, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    TaaSubmit(q, ai, "the mod's exposure meter list");
    g_meterFence[slot] = t.fenceVal;
    InterlockedIncrement(&g_meterSlot);
    InterlockedIncrement(&g_meterRuns);
    g_meterNear = nearZ;
    dev->Release();
}

// the newest finished run: mean log2 over all samples, over the outside ones, and the outside share
bool MeterLatest(float& all, float& out, float& frac)
{
    if (!g_meterRbMem || !g_taa.fence) return false;
    UINT64 done = g_taa.fence->GetCompletedValue();
    LONG s = g_meterSlot;
    for (LONG k = 1; k <= 8; k++) {
        LONG slot = (s - k) & 15;
        if (s - k < 0 || !g_meterFence[slot] || g_meterFence[slot] > done) continue;
        float v[4];
        memcpy(v, g_meterRbMem + slot * 256, 16);
        if (!(v[1] > 16.f)) return false;
        all = v[0] / v[1];
        frac = v[3] / v[1];
        out = v[3] > 0.f ? v[2] / v[3] : all;
        // An impossible reading - the view out 4+ stops darker than the whole picture, cabin included, AND 3+ stops below the
        // last good one at once - is thrown away: the exposure keeps its last good value. Seen with OpenXR Toolkit in (FH4,
        // FH3) and, rarer, WITHOUT it (FH4 learning drive 11-14: 8 such runs, picture up to 9.7 stops too bright, "almost
        // white"): FH4 alternates two scene images and now and then the meter reads one whose content does not match this
        // frame's depth. Real light changes are gradual or darken the cabin too; a run of them lasting 3 s is taken as real.
        {
            static float lastOut = 0.f;
            static bool haveLast = false;
            static ULONGLONG badSince = 0;
            ULONGLONG nowMs = GetTickCount64();
            bool bad = frac > 0.05f && out < all - 4.f && haveLast && out < lastOut - 3.f;
            if (bad) {
                if (!badSince) badSince = nowMs;
                if (nowMs - badSince < 3000) {
                    static volatile LONG rejected;
                    if (InterlockedIncrement(&rejected) % 100 == 1)
                        Log("meter: impossible reading thrown away (outside %.2f vs all %.2f, last good outside %.2f; %ld so far)", out, all, lastOut, rejected);
                    return false;
                }
            }
            badSince = 0;
            lastOut = out, haveLast = true;
        }
        return true;
    }
    return false;
}

void ExpoBarrierCheck(ID3D12GraphicsCommandList* cl, UINT n, const D3D12_RESOURCE_BARRIER* b)
{
    if (b && g_mtrack[0].res) MeterTrackBarriers(cl, n, b);
    if (!t_xpArmed || t_xpCl != cl || !b) return;
    LumBind& lb = g_lumBind[(reinterpret_cast<uintptr_t>(cl) >> 4) & 511];
    ID3D12Resource* rt = lb.cl == cl ? lb.res : g_lumTexN == 1 ? g_lumTex[0] : nullptr;
    if (!rt) return;
    for (UINT i = 0; i < n; i++)
        if (b[i].Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION && b[i].Transition.pResource == rt) {
            ExpoRead(cl, b[i].Transition.StateBefore, rt);
            return;
        }
}

void STDMETHODCALLTYPE Hook_XSetPSO(ID3D12GraphicsCommandList* cl, ID3D12PipelineState* pso)
{
    for (LONG i = 0, mn = g_meterN < 16 ? g_meterN : 16; i < mn; i++)
        if (g_meter[i].pso == pso) {
            InterlockedIncrement(&g_meterSets[g_meter[i].kind]);
            break;
        }
    if (t_xpArmed && t_xpCl == cl) ExpoRead(cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    LONG n = g_xpN;
    for (LONG i = 0; i < n; i++) {
        if (g_xp[i].game != pso) continue;
        t_xpCl = cl, t_xpArmed = true;
        InterlockedIncrement(&g_xpSets);
        t_xpPassC = 0.f;
        if (g_xpMeter && g_xp[i].mpReady) {   // pass patch: the prebuilt copy for C now - only in the 3D view
            LONG k = g_mpIdx;
            ID3D12PipelineState* m = k >= 0 && k < kMpN ? g_xp[i].mp[k] : nullptr;
            if (m && ExpoMwWanted()) t_xpPassC = float(k - kMpMid) / 8.f, pso = m, InterlockedIncrement(&g_mpPatched);
            else InterlockedIncrement(&g_mpPlain);
        } else if (ID3D12PipelineState* m = g_xp[i].mine) pso = m, InterlockedIncrement(&g_xpSwaps);
        break;
    }
    o_XSetPSO(cl, pso);
}

HRESULT STDMETHODCALLTYPE Hook_XClose(ID3D12GraphicsCommandList* cl)
{
    if (t_xpArmed && t_xpCl == cl) ExpoRead(cl, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr);
    if (g_mtrack[0].res) MeterOnClose(cl);
    return o_XClose(cl);
}

// A very dark scene (a night race measures log2 -15; 2026-12-22, see the one-pass filter below): log only - when, for how
// long, what was on, and the brightness we write for it (it should be near the game's).
void ExpoBlackWatch(bool gh, float gl, bool mh, float ma, ULONGLONG now)
{
    static ULONGLONG since, goodSince;
    static bool black;
    static LONG seqSeen = -1, said;
    LONG sq = g_xpSeq;
    if (sq == seqSeen) {   // (no new pass: nothing measured)
        if (!black) since = 0;
        return;
    }
    seqSeen = sq;
    bool dark = !gh || gl < -12.5f;
    if (dark) goodSince = 0;
    else if (!goodSince) goodSince = now;
    if (!black) {
        if (!dark) { since = 0; return; }
        if (!since) since = now;
        if (now - since < 1000) return;
        black = true;
        if (++said <= 40)
            Log("very dark scene (night?): the game measures log2 %+.2f for 1 s, our target %+.2f (our meter %+.2f%s) - paused %d, camera %d, "
                "game %ux%u, small textures %ld", gh ? gl : -99.f, float(g_mwTarget), mh ? ma : -99.f, mh ? "" : " = no reading", int(ExpoGamePaused()), int(g_outsideCam),
                g_rtW, g_rtH, g_lumTexN);
    } else if (goodSince && now - goodSince >= 300) {
        black = false;
        if (said <= 40) Log("very dark scene: over after %.1f s (log2 %+.2f)", double(goodSince - since) / 1000.0, gl);
        since = 0;
    }
}

// the follower: 4 times a second, the latest brightness the pass wrote (the game's own, v2) into the slow average
// (~30 s), and the floor moved when it is 0.15 stop off (at most twice a second).
DWORD WINAPI ExpoFollowThread(void*)
{
    LONG lastSeq = -1, snapAfter = 0;
    float fracAvg = 1.f;
    ULONGLONG lastT = GetTickCount64(), lastMove = 0, seeded = 0, lastCut = 0, settleUntil = 0, kSaved = 0;
    bool snapPending = true;
    for (;;) {
        Sleep(g_xpMeter ? 100 : 250);
        ULONGLONG now = GetTickCount64();
        float dt = float(now - lastT) / 1000.f;
        lastT = now;
#ifdef GH_EXPO_TEXEL1
        {
            float bl = 0, bex = 0;
            if (ExpoLatestSlot(bl, bex) && bl > 0.f && bl < 1e6f && bex > 0.f && bex < 1e9f) {
                g_mwKE = log2f(bex) + log2f(bl);
                g_mwKEOk = true;
                if (!g_xpMeter) {   // the game's own brightness, only the offset ours
                    g_mwTarget = log2f(bl);
                    g_mwValid = true;
                }
            }
            if (!g_xpMeter) continue;
        }
#endif
#ifdef GH_EXPO_ENTRYHOLD
        if (!g_xpMeter) {
            static bool wasAway = true;
            static ULONGLONG winEnd, lastCutH, holdSaved;
            static bool holdNew;
            static bool fracSnap = true;
            if (now - g_xpFeedT > 300) wasAway = true, g_holdOn = false;
            else {
                ULONGLONG cut = g_xpCutT;
                if (wasAway || cut != lastCutH)   // (entering the 3D view)
                    wasAway = false, lastCutH = cut, winEnd = now + 60000, fracSnap = true;
                float ma, mo, mf;
                if (MeterLatest(ma, mo, mf)) {   // the roofed-car share
                    g_meterLastAll = ma, g_meterLastOut = mo, g_meterLastFrac = mf;
                    g_roofFrac = fracSnap ? mf : g_roofFrac + (mf - g_roofFrac) * (1.f - expf(-dt / 10.f));
                    fracSnap = false;
                }
                float rw = fminf(fmaxf((0.30f - g_roofFrac) / 0.15f, 0.f), 1.f);
                g_roofBoost = rw * 0.25f * float(g_xpRoofQ > 0 ? g_xpRoofQ : 0);
                float lum = 0, ex = 0;
                LONG sq = g_xpSeq;
                if (sq - 16 >= g_xpActSeq + 8 && ExpoLatestSlot(lum, ex) && lum > 0.f && lum < 1e6f) {
                    float l = (log2f(lum) - g_xpActC) / (g_xpActS > 0.05f ? g_xpActS : 0.05f);   // the game's own
                    bool win = now < winEnd;
                    // Only while the game sits at its loading value (log2 -3.10 in every session; -3.02 on 11-06): a darker value is
                    // the game's own measurement. 11-06 Hot Wheels: the open BAC Mono measured -4.0 and the hold wrote the roofed
                    // Huracan's -6.43 over it for 40 s - 2.4 stops too bright.
                    bool on = win && g_holdOk && l > -3.5f && l > g_holdL + 1.f;
                    if (on != g_holdOn) Log("exposure hold: %s (the game's brightness log2 %+.2f, the last drive's %+.2f)",
                                            on ? "the last drive's brightness written" : "off - the game's own", l, float(g_holdL));
                    g_holdOn = on;
                    g_mwTarget = (on ? g_holdL : l) - g_roofBoost;   // (lower brightness = a brighter picture)
                    g_holdTgtOk = true;
                    if (!win) {   // driving: learn its value (the limit only moves with time of day / weather)
                        g_holdL = g_holdOk ? g_holdL + (l - g_holdL) * (1.f - expf(-dt / 5.f)) : l;
                        g_holdOk = holdNew = true;
                    }
                }
            }
            if (holdNew && now - holdSaved > 30000) {   // (kept for the next session)
                holdSaved = now, holdNew = false;
                wchar_t ini[MAX_PATH], hb[32];
                XrSettingsPath(ini);
                swprintf_s(hb, L"%.2f", float(g_holdL));
                WritePrivateProfileStringW(L"settings", L"expo_hold", hb, ini);
            }
        }
#endif
        if (g_xpMeter) {   // outside meter v2 (see g_mwTarget): no cut window, the value is written by ExpoRead
            ULONGLONG cut = g_xpCutT;
            bool away = now - g_xpFeedT > 300;
            if (away || cut != lastCut) {   // menus / a cut: snap to the first measurement made after this
                lastCut = cut;
                snapAfter = g_meterSlot;
                snapPending = true;
                settleUntil = now + 3000;   // (K: the game's own value is still adapting to the new scene)
                if (away) continue;
            }
            float ma, mo, mf;
            bool mh = MeterLatest(ma, mo, mf);
            bool fresh = mh && g_meterSlot - snapAfter >= 4;   // (MeterLatest reads a slot at most a few runs old)
            if (mh) g_meterLastAll = ma, g_meterLastOut = mo, g_meterLastFrac = mf;
            // the game's own brightness (the readback is taken before our write)
            float gl = 0, gex = 0;
            bool gh = ExpoLatestSlot(gl, gex) && gl > 0.f && gl < 1e6f;
            if (gh) gl = log2f(gl);
            ExpoBlackWatch(gh, gl, mh, ma, now);
            // (the game's one-pass log2 -13.3 readings - ~35 a minute, a player's FH4 2026-12-13 - are not its exposure: the
            // first write after the game's own camera took one as the target, a black frame until the snap)
            // Only a brief one: a reading that stays there is a real night (2026-12-22, an FH3 night race at log2 -15: every
            // reading was thrown away and a day's brightness written, 13 stops too dark - a black world, only lights and tags).
            // Until it is known which (400 ms) the target stays as it is.
            static ULONGLONG lowSince;
            bool lowWait = false;
            if (gh && gl < -12.5f) {
                if (!lowSince) lowSince = now;
                if (now - lowSince < 400) gh = false, lowWait = true;
            } else if (gh) lowSince = 0;
            MpBuildSets();   // (once per exposure pass)
            {   // pass patch: C = what we write - the game's own -> the nearest prebuilt copy (a little hysteresis)
                bool live = gh && MpOn() && GetTickCount64() - g_mpLastT < 300;
                float want = live ? fminf(fmaxf(float(g_mpLastV) - gl, -4.f), 4.f) : 0.f;
                LONG cur = g_mpIdx;
                if (fabsf(want - float(cur - kMpMid) / 8.f) > 0.09f) {
                    LONG k = LONG(lroundf(want * 8.f)) + kMpMid;
                    k = k < 0 ? 0 : k >= kMpN ? kMpN - 1 : k;
                    if (k != cur) InterlockedExchange(&g_mpIdx, k), InterlockedIncrement(&g_mpPicks);
                }
            }
#ifdef GH_EXPO_BIAS
            if (gh && gex > 0.f && gex < 1e6f) {   // the car's exposure bias (see g_xpBias)
                float bn = log2f(gex) + gl + kExpoBiasC;
                if (bn > -12.f && bn < 12.f) {
                    if (!g_xpBiasOk || fabsf(bn - g_xpBias) > 0.25f)
                        Log("exposure: the car's exposure bias %+.2f (was %+.2f)", bn, g_xpBiasOk ? float(g_xpBias) : 0.f);
                    g_xpBias = bn, g_xpBiasOk = true;
                }
            }
#endif
            // Fallback (11-05, FH3 Hot Wheels: a roofed car whose glass hides the outside from the depth test - 0% outside,
            // the open car's value held, the picture far too dark): with ~no outside in view for a while (the share
            // averaged over ~3 s, so a glance at the dash does not count) the game's own value is written instead,
            // blended in between 3% and 10%.
            if (mh) fracAvg += (mf - fracAvg) * (1.f - expf(-dt / 3.f));
            if (mh && snapPending && fresh) {   // (a cut / back from a menu: this view's values at once)
                if (mf > 0.05f) g_meterOut = mo;
                fracAvg = mf;
            } else if (mh && mf > 0.05f && !snapPending) {
                g_meterOut += (mo - g_meterOut) * (1.f - expf(-dt / 0.25f));   // (light; ExpoRead eases ~1 s)
            }
#ifdef GH_EXPO_TEXEL1
            // FH5 (11-06 drive): the scene image is PRE-EXPOSED by the game's own exposure (our means moved with it), so
            // the true outside level is (our outside mean - log2 of the game's exposure). K' = the game's raw metered
            // brightness - that for the whole view, learned where the view is mostly outside (as FH4's K) - steady
            // there, whatever the exposure. Target = (outside mean - log2 exposure) + K', blended toward the game's own
            // raw value when little outside is in view.
            {
                float raw = 0, bl = 0, bex = 0;
                if (mh && fresh && ExpoRawSlot(raw) && ExpoLatestSlot(bl, bex) && bex > 0.f && bex < 1e9f) {
                    float le = log2f(bex), lr = log2f(raw);
                    if (mf >= 0.5f && now > settleUntil && g_xpSeq != lastSeq) {
                        lastSeq = g_xpSeq;
                        g_meterK += (lr - (ma - le) - g_meterK) * (1.f - expf(-dt / 5.f));
                        g_meterKN++;
                        g_meterKLearnt = true;
                    }
                    float w = fminf(fmaxf((fracAvg - 0.03f) / 0.07f, 0.f), 1.f);
                    float ours = g_meterOut - le + g_meterK;
                    g_mwTarget = w * ours + (1.f - w) * lr;
                    g_meterW = w;
                    g_mwValid = true;
                    if (snapPending) g_mwSnap = true, snapPending = false;
                }
                if (g_meterKLearnt && now - kSaved > 30000) {
                    kSaved = now;
                    g_meterKLearnt = false;
                    wchar_t ini[MAX_PATH], kb[32];
                    XrSettingsPath(ini);
                    swprintf_s(kb, L"%.2f", g_meterK);
                    WritePrivateProfileStringW(L"settings", L"meter_kp", kb, ini);
                }
                continue;
            }
#endif
            {   // MSAA switched: K and D of the other mode (see g_meterMode)
                int md = g_meterMode;
                if (md >= 0 && md != g_modeCur) {
                    if (g_modeCur >= 0) {
                        g_kSlot[g_modeCur] = g_meterK, g_kSlotOk[g_modeCur] = g_meterKOk;
                        g_dSlot[g_modeCur] = g_pinD, g_dSlotOk[g_modeCur] = g_pinDOk;
                    }
                    g_modeCur = md;
                    if (g_kSlotOk[md]) g_meterK = g_kSlot[md];
                    g_meterKOk = g_kSlotOk[md];
                    g_pinD = g_dSlot[md], g_pinDOk = g_dSlotOk[md];
                    g_meterKLearnt = false;
                    Log("exposure: meter on the %s image - K %s, D %s", md ? "no-MSAA" : "MSAA",
                        g_meterKOk ? "known" : "not learnt yet (the game's own exposure until it is)", g_pinDOk ? "known" : "not learnt yet");
                }
            }
#ifdef GH_EXPO_UNPIN
            {   // the game pinned at its limit? (see g_pinOn)
                static float lastGl = -99.f;
                static ULONGLONG chgT, seqT;
                static LONG seqSeen;
                LONG sqn = g_xpSeq;
                if (sqn != seqSeen) seqSeen = sqn, seqT = now;
                if (!gh || fabsf(gl - lastGl) > 0.002f || away) chgT = now;
                if (gh) lastGl = gl;
                bool pin = gh && !snapPending && now - chgT >= 1000 && now - seqT < 300;
                if (pin != g_pinOn) Log("exposure: the game's brightness %s (log2 %+.2f)", pin ? "PINNED at its limit" : "measuring again", gl);
                g_pinOn = pin;
                if (mh) g_pinAll = snapPending ? ma : g_pinAll + (ma - g_pinAll) * (1.f - expf(-dt / 0.25f));
                // D while the game really measures - by day only (11-18: at dusk and night FH3's car bias readout drifts
                // -1.6 -> -5.5 with the time of day and D followed it, -8.4 -> -17; the next pin went 5-9 stops too bright)
                if (gh && !pin && mh && now > settleUntil && gl >= kPinDayL) {
                    float dn = gl - g_xpBias - g_pinAll;   // (bias-free)
                    g_pinD = g_pinDOk ? g_pinD + (dn - g_pinD) * (1.f - expf(-dt / 3.f)) : dn;
                    g_pinDOk = true;
                    static ULONGLONG dSaved;   // kept for the next session, per MSAA mode (meter_d / meter_d_msaa)
                    if (now - dSaved > 30000 && g_modeCur >= 0) {
                        dSaved = now;
                        wchar_t ini[MAX_PATH], b[32];
                        XrSettingsPath(ini);
                        swprintf_s(b, L"%.2f", float(g_pinD));
                        WritePrivateProfileStringW(L"settings", g_modeCur == 0 ? L"meter_d_msaa" : L"meter_d", b, ini);
                    }
                }
            }
#else
            const bool g_pinOn = false;
#endif
            if (mh && fresh && !lowWait && (!snapPending || mf > 0.05f || gh)) {
                float w = fminf(fmaxf((fracAvg - 0.03f) / 0.07f, 0.f), 1.f);
                float ours = g_meterOut + g_meterK + g_xpBias;   // (K bias-free, the car's bias added)
                if (!g_meterKOk && gh) w = 0.f;   // (K not learnt in this MSAA mode: the game's own)
                float t = gh ? w * ours + (1.f - w) * gl : ours;
                g_mwTarget = gh ? gl + g_meterS * (t - gl) : t;   // (meter_strength: part of the way from the game's)
#ifdef GH_EXPO_NIGHT
                if (gh) {   // night fade (see g_xpNightQ)
                    float day = fminf(fmaxf((gl + 8.f) / 3.f, 0.f), 1.f);
                    float f = g_xpNightQ / 100.f + (1.f - g_xpNightQ / 100.f) * day;
                    float off = ExpoOffStops();
                    g_mwTarget = gl + off + f * (g_mwTarget - off - gl);   // (written = target - off)
                    g_xpNightF = f;
                }
#endif
#ifdef GH_EXPO_UNPIN
                if (g_unpin && g_pinOn && gh && g_pinDOk && gl >= -12.5f) {   // (not at night: D is a day's)
                      // past the game's limit: the game's own metering, carried on
                    // (only with D learnt in this MSAA mode - K as a stand-in was 8 stops off after an MSAA switch, FH3 11-14)
                    float tp = g_pinAll + g_pinD + g_xpBias;
                    // never more than kPinMaxStops past the game's own value (11-18 guard against a stale D)
                    tp = fminf(fmaxf(tp, gl - kPinMaxStops), gl + kPinMaxStops);
                    if (g_unpin == 2 ? fabsf(tp - g_mwTarget) > 0.02f : tp > g_mwTarget) {
                        if (tp > g_mwTarget) InterlockedIncrement(&g_pinWrites); else InterlockedIncrement(&g_pinBright);
                        g_mwTarget = tp;
                    }
                }
#endif
                g_meterW = w;
                g_mwValid = true;
                if (snapPending) g_mwSnap = true, snapPending = false;
            }
            // K = the game's log2 brightness - our all-sample mean, learned only where the view is mostly outside
            // (an open car, 50%+ beyond the cut): there the game's metering IS outside metering. In a roofed car
            // the dark cabin drags our mean down and K came out 1-2 stops too big (GrayHorizon 11-05: Camaro +3.6..4.8,
            // open car +2.45), so a roofed car keeps the K learned outside (gh4vr.ini meter_k). The readback is
            // taken before our write: always the game's own value.
            float lum = 0, ex = 0;
            LONG sq = g_xpSeq;
#ifdef GH_EXPO_ENTRYHOLD
            const bool kLearn = false;   // (FH3: K stays at gh3vr.ini meter_k)
#else
            const bool kLearn = true;
#endif
            if (kLearn && !g_pinOn && mh && mf >= 0.5f && now > settleUntil && sq != lastSeq && ExpoLatestSlot(lum, ex) && lum > 0.f && lum < 1e6f) {
                lastSeq = sq;
                g_meterK = g_meterKOk ? g_meterK + (log2f(lum) - g_xpBias - ma - g_meterK) * (1.f - expf(-dt / 5.f))
                                      : log2f(lum) - g_xpBias - ma;   // (bias-free; first in this MSAA mode: taken as is)
                g_meterKOk = true;
                g_meterKN++;
                g_meterKLearnt = true;
            }
            if (g_meterKLearnt && now - kSaved > 30000) {   // (kept for the next session)
                kSaved = now;
                g_meterKLearnt = false;
                wchar_t ini[MAX_PATH], b[32];
                XrSettingsPath(ini);
                swprintf_s(b, L"%.2f", g_meterK);
                WritePrivateProfileStringW(L"settings", g_modeCur == 0 ? L"meter_k_msaa" : L"meter_k", b, ini);
            }
            continue;
        }
        if (now - g_xpFeedT > 1000) {   // no 3D view (menus, loading): nothing learnt; the cut comes when it is back
            lastSeq = g_xpSeq;
            continue;
        }
        ULONGLONG cut = g_xpCutT;
        if (cut && now - cut < 3000) {   // a cut: the game's own exposure while it settles on the new scene
            g_xpAvgOk = false;
            g_meterKN = 0;   // (the outside meter learns K again on this scene)
            lastSeq = g_xpSeq;   // (only passes after the window count)
            continue;
        }
        float lum = 0, ex = 0;
        LONG sq = g_xpSeq;
        if (sq == lastSeq || !ExpoLatestSlot(lum, ex) || !(lum > 0.f) || !(lum < 1e6f)) continue;   // (no new pass)
        lastSeq = sq;
        if (sq - 16 < g_xpActSeq + 8) continue;   // (the slot read may be from before the patch now in)
        float l = fminf(fmaxf((log2f(lum) - g_xpActC) / (g_xpActS > 0.05f ? g_xpActS : 0.05f), -24.f), 12.f);
        if (!g_xpAvgOk) g_xpAvg = l, g_xpAvgOk = true, seeded = now;
        else {
            float tau = now - seeded < 10000 ? 3.f : 30.f;   // (fast for 10 s after a start / cut)
            g_xpAvg = g_xpAvg + (l - g_xpAvg) * (1.f - expf(-dt / tau));
        }
    }
}

// from InstallDxHooks, with the dummy device and command list
void ExpoInstall(ID3D12Device* dev, ID3D12GraphicsCommandList* list)
{
    wchar_t ini[MAX_PATH];
    XrSettingsPath(ini);
    g_maxExpo = GetPrivateProfileIntW(L"settings", L"max_exposure", 100, ini);
    if (g_maxExpo < 1 || g_maxExpo > 100) g_maxExpo = 100;
    g_xpFollow = GetPrivateProfileIntW(L"settings", L"exposure_follow", 1, ini) != 0;
#ifdef GH_EXPO_ENTRYHOLD
    g_xpOffQ = GetPrivateProfileIntW(L"settings", L"expo_offset", 0, ini);
#else
#ifdef GH_EXPO_NIGHT
    g_xpNightQ = GetPrivateProfileIntW(L"settings", L"meter_night", GH_EXPO_NIGHT, ini);
    g_xpNightQ = g_xpNightQ < 0 ? 0 : g_xpNightQ > 100 ? 100 : g_xpNightQ;
#endif
#ifdef GH_EXPO_UNPIN
    g_xpMaxQ = GetPrivateProfileIntW(L"settings", L"expo_max_b", 999, ini);
    g_xpMinQ = GetPrivateProfileIntW(L"settings", L"expo_min_b", -999, ini);
    g_unpin = GetPrivateProfileIntW(L"settings", L"expo_unpin", 2, ini);
    g_unpin = g_unpin < 0 ? 0 : g_unpin > 2 ? 2 : g_unpin;
#endif
#ifdef GH_EXPO_OFFQ_INI
    g_xpOffQ = GetPrivateProfileIntW(L"settings", L"expo_offset", GH_EXPO_OFFQ, ini);   // (FH3 11-13: menu row)
#else
    g_xpOffQ = GH_EXPO_OFFQ;   // FH4 (GrayHorizon, 11-06): the outside meter always on at +2 stops, no menu rows; ini expo_offset ignored
#endif
#endif
#ifdef GH_EXPO_ENTRYHOLD
    g_xpMeter = GetPrivateProfileIntW(L"settings", L"expo_meter", 0, ini) != 0 ? 1 : 0;   // (FH3: the game's by default)
    {
        wchar_t hb[32];
        GetPrivateProfileStringW(L"settings", L"expo_hold", L"", hb, 32, ini);
        float hv = float(_wtof(hb));
        if (hb[0] && hv > -20.f && hv < 10.f) g_holdL = hv, g_holdOk = true;
        g_xpRoofQ = GetPrivateProfileIntW(L"settings", L"expo_roof", 6, ini);
        g_xpRoofQ = g_xpRoofQ < 0 ? 0 : g_xpRoofQ > 16 ? 16 : g_xpRoofQ;
    }
#else
    g_xpMeter = 1;   // (FH4: always the outside meter; gh4vr.ini expo_meter ignored)
#endif
    {
        wchar_t b[32];
        GetPrivateProfileStringW(L"settings", L"meter_near_m", L"3", b, 32, ini);
        float v = float(_wtof(b));
        g_meterNearM = v >= 0.5f && v <= 20.f ? v : 3.f;
        GetPrivateProfileStringW(L"settings", L"meter_near_plane", L"0.1", b, 32, ini);
        v = float(_wtof(b));
        g_meterNearDefault = v > 0.001f && v < 5.f ? v : 0.1f;
        GetPrivateProfileStringW(L"settings", L"meter_k", GH_EXPO_METER_KW, b, 32, ini);   // (GrayHorizon's open car, 11-05)
        v = float(_wtof(b));
        g_meterK = v > -10.f && v < 15.f ? v : GH_EXPO_METER_K;
        g_kSlot[1] = g_meterK, g_kSlotOk[1] = true;   // meter_k: without MSAA (see g_meterMode)
        GetPrivateProfileStringW(L"settings", L"meter_k_msaa", L"", b, 32, ini);
        v = float(_wtof(b));
        if (b[0] && v > -12.f && v < 15.f) g_kSlot[0] = v, g_kSlotOk[0] = true;
        // D (past the game's limit) per MSAA mode, from the last session (2026-11-14: each session and each MSAA switch
        // otherwise waited for the game to measure once - in a roofed car pinned for minutes, no extension meanwhile)
        GetPrivateProfileStringW(L"settings", L"meter_d", L"", b, 32, ini);
        v = float(_wtof(b));
        if (b[0] && v > -20.f && v < 20.f) g_dSlot[1] = v, g_dSlotOk[1] = true;
        GetPrivateProfileStringW(L"settings", L"meter_d_msaa", L"", b, 32, ini);
        v = float(_wtof(b));
        if (b[0] && v > -20.f && v < 20.f) g_dSlot[0] = v, g_dSlotOk[0] = true;
#ifdef GH_EXPO_TEXEL1
        GetPrivateProfileStringW(L"settings", L"meter_kp", L"2.8", b, 32, ini);   // (GrayHorizon's open car, 11-06)
        v = float(_wtof(b));
        g_meterK = v > -10.f && v < 15.f ? v : 2.8f;
#endif
    }
    g_xpOffQ = g_xpOffQ < -12 ? -12 : g_xpOffQ > 12 ? 12 : g_xpOffQ;
    g_expoFloor = ExpoFloorNow();
    bool ok = (g_cpsEarly || PatchSlot(dev, SLOT_X_CREATECPS, (void*)&Hook_XCreateCPS, &o_XCreateCPS)) &&   // (not twice)
              PatchSlot(dev, SLOT_X_CREATEUAV, (void*)&Hook_XCreateUAV, &o_XCreateUAV) &&
              PatchSlot(dev, SLOT_X_COPYDESCS, (void*)&Hook_XCopyDescs, &o_XCopyDescs) &&
              PatchSlot(dev, SLOT_X_CREATEHEAP, (void*)&Hook_XCreateHeap, &o_XCreateHeap) &&
              PatchSlot(list, SLOT_X_SETPSO, (void*)&Hook_XSetPSO, &o_XSetPSO) &&
              PatchSlot(list, SLOT_X_CLOSE, (void*)&Hook_XClose, &o_XClose) &&
              PatchSlot(list, SLOT_X_SETCTABLE, (void*)&Hook_XSetCTable, &o_XSetCTable) &&
              PatchSlot(list, SLOT_X_SETHEAPS, (void*)&Hook_XSetHeaps, &o_XSetHeaps);
    // (the other ways of making a PSO: optional)
    ID3D12Device2* d2 = nullptr;
    ID3D12Device1* d1 = nullptr;
    ID3D12PipelineLibrary* lib = nullptr;
    ID3D12PipelineLibrary1* lib1 = nullptr;
    bool s2 = g_dcEarlyPs || (ok && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d2))) &&
              PatchSlot(d2, SLOT_X_CREATEPS, (void*)&Hook_XCreatePS, &o_XCreatePS));   // (not twice)
    bool sl = ok && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&d1))) &&
              SUCCEEDED(d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&lib))) &&
              SUCCEEDED(lib->QueryInterface(IID_PPV_ARGS(&lib1))) &&
              (g_dcEarlyLibP || PatchSlot(lib1, SLOT_X_LIBLOADP, (void*)&Hook_XLibLoadP, &o_XLibLoadP));
    // the graphics PSO hooks (depth_clamp), when they did not go in early
    bool sg = g_gpsEarly || (ok && PatchSlot(dev, SLOT_X_CREATEGPS, (void*)&Hook_XCreateGPS, &o_XCreateGPS));   // (not twice)
    bool slg = g_dcEarlyLibG || (sg && lib && PatchSlot(lib, SLOT_X_LIBLOADG, (void*)&Hook_XLibLoadG, &o_XLibLoadG));
    Log("graphics PSO hooks: graphics %s, library graphics %s", sg ? "yes" : "FAILED", slg ? "yes" : "no");
    if (lib1) lib1->Release();
    if (lib) lib->Release();
    if (d1) d1->Release();
    if (d2) d2->Release();
    if (ok) InterlockedExchange(&g_xpOn, 1);
    if (ok && g_xpFollow) {
        HANDLE th = CreateThread(nullptr, 0, ExpoFollowThread, nullptr, 0, nullptr);
        if (th) CloseHandle(th);
        else g_xpFollow = false;
    }
    Log("max exposure hooks %s (stream %s, library %s); config: max_exposure=%d (%s), exposure_follow=%d (%s)",
        ok ? "installed" : "FAILED", s2 ? "yes" : "no", sl ? "yes" : "no", g_maxExpo,
        g_maxExpo >= 100 ? "off: the game's own exposure" : "a ceiling on the game's exposure", g_xpFollow ? 1 : 0,
        g_xpFollow ? "the floor follows a slow average of the brightness" : "a fixed floor");
}

// ReportDx, every 5 s
void ExpoReport()
{
    {
        wchar_t ini[MAX_PATH];
        XrSettingsPath(ini);
        int st = GetPrivateProfileIntW(L"settings", L"meter_strength", GH_EXPO_STRENGTH, ini);
        st = st < 0 ? 0 : st > 150 ? 150 : st;
        if (st != int(g_meterS * 100.f + 0.5f)) Log("outside meter: strength %d%% (meter_strength)", st);
        g_meterS = st / 100.f;
    }
#ifdef GH_EXPO_ENTRYHOLD
    if (g_xpOn && !g_xpMeter)
        Log("exposure hold (5s): %s, last drive log2 %+.2f%s, %ld writes | roofed-car boost %+.2f stops (outside share %.0f%%, "
            "now %.0f%%; expo_roof %+.2f)", g_holdOn ? "ON" : "off", float(g_holdL), g_holdOk ? "" : " (not known yet)",
            InterlockedExchange(&g_holdWrites, 0), float(g_roofBoost), 100.f * g_roofFrac, 100.f * g_meterLastFrac,
            0.25f * g_xpRoofQ);
#endif
#ifdef GH_EXPO_TEXEL1
    if (g_xpOn)
        Log("exposure write (FH5, 5s): KE %+.2f%s, writing %s", float(g_mwKE), g_mwKEOk ? "" : " (not read yet)",
            ExpoMwWanted() ? "yes" : "no");
#endif
    if (g_xpOn && g_xpMeter)
        Log("outside meter (5s): %ld runs, %ld skipped (%ld new, %ld list, %ld format), %ld writes | all log2 %+.2f, outside %+.2f (%.0f%% of samples), K %+.2f "
            "(%ld), written %+.2f (target %+.2f, %.0f%% ours), near plane %.4f m, cut %.1f m", InterlockedExchange(&g_meterRuns, 0),
            InterlockedExchange(&g_meterSkips, 0), InterlockedExchange(&g_meterSkipNew, 0), InterlockedExchange(&g_meterSkipList, 0),
            g_meterSkipFmt, InterlockedExchange(&g_mwWrites, 0), g_meterLastAll, g_meterLastOut,
            100.f * g_meterLastFrac, g_meterK, g_meterKN, g_mwCur - ExpoOffStops(), float(g_mwTarget), 100.f * g_meterW, g_meterNear,
            g_meterNearM);
    if (g_xpMeter && MpOn())
        Log("exposure pass patch (5s): C %+.3f (ours - the game's, stored by the pass itself), %ld changes, %ld passes patched, "
            "%ld the game's own (menus)", float(g_mpIdx - kMpMid) / 8.f, InterlockedExchange(&g_mpPicks, 0),
            InterlockedExchange(&g_mpPatched, 0), InterlockedExchange(&g_mpPlain, 0));
    if (g_xpOn && g_xpMeter) {   // (the readback is taken before our write: the game's own value)
        float gl = 0, ge = 0;
        float ours = g_mwCur - ExpoOffStops();
        if (ExpoLatestSlot(gl, ge) && gl > 0.f && gl < 1e6f)
            Log("exposure vs game (5s): game's brightness log2 %+.2f, written %+.2f -> picture %+.2f stops against the game's "
                "(outside share %.0f%%, strength %.0f%%, car bias %+.2f)%s", log2f(gl), ExpoLimitL(ours), log2f(gl) - ExpoLimitL(ours),
                100.f * g_meterLastFrac, 100.f * g_meterS, float(g_xpBias), g_pinOn ? " | game PINNED at its limit" : "");
#ifdef GH_EXPO_NIGHT
        Log("night fade (5s): meter %.0f%% (night setting %d%%)", 100.f * g_xpNightF, g_xpNightQ);
#endif
#ifdef GH_EXPO_UNPIN
        Log("past the game's limit (5s): %s, D %+.2f%s (whole picture), %ld darker / %ld brighter targets",
            g_unpin == 2 ? "both limits" : g_unpin ? "bright scenes" : "off", float(g_pinD), g_pinDOk ? "" : " (not learnt yet: K)",
            InterlockedExchange(&g_pinWrites, 0), InterlockedExchange(&g_pinBright, 0));
#endif
    }
    if (g_xpOn)
        Log("metering (5s): downsample plain %ld, downsample skipping the cockpit %ld, histogram %ld (PSOs made %ld / %ld / %ld)",
            InterlockedExchange(&g_meterSets[0], 0), InterlockedExchange(&g_meterSets[1], 0), InterlockedExchange(&g_meterSets[2], 0),
            g_meterMade[0], g_meterMade[1], g_meterMade[2]);
    if (!g_xpOn) return;
    float lum = 0, ex = 0;
    bool have = ExpoLatestSlot(lum, ex);
    LONG sets = InterlockedExchange(&g_xpSets, 0), sw = InterlockedExchange(&g_xpSwaps, 0);
    LONG rd = InterlockedExchange(&g_xpReads, 0), nb = InterlockedExchange(&g_xpNoBind, 0);
    char fol[240] = "";
    if (g_xpFollow)
        sprintf_s(fol, " | follow: average log2 %+.2f, %+.2f stops below it, floor log2 %+.2f, %ld moves, %ld cuts | offset %+.2f", g_xpAvgOk ? g_xpAvg : -99.f, FollowMargin(g_maxExpo),
                  g_expoFloor > 0 ? log2f(g_expoFloor) : -99.f, InterlockedExchange(&g_xpMoves, 0), InterlockedExchange(&g_xpCuts, 0),
                  0.25f * g_xpOffQ);
    if (have)
        Log("max exposure (5s): %d (floor %.5f) | exposure pass %ld (ours %ld) | brightness %.5f (log2 %+.2f), exposure %.3f "
            "(log2 %+.2f) [%ld reads, %ld unknown]%s", g_maxExpo, g_expoFloor, sets, sw, lum, lum > 0 ? log2f(lum) : -99.f, ex,
            ex > 0 ? log2f(ex) : -99.f, rd, nb, fol);
    else
        Log("max exposure (5s): %d (floor %.5f) | exposure pass %ld (ours %ld), PSOs known %ld | nothing read yet (%ld small "
            "textures, %ld descriptors, %ld heaps, %ld unknown)", g_maxExpo, g_expoFloor, sets, sw, g_xpN, g_lumTexN, g_lumDescN,
            g_gHeapN, nb);
}
