// ghresolve5.inc - FH5's address resolver (2026-11-28, ported from FH6's camhook.cpp resolver).
//
// FH5 used to run only on the two exes it had address tables for (Steam 1.688.109.0, Game Pass 3.688.109.0). This
// finds the same things in the exe image itself, so a game update need not switch the mod off:
//   - the multicam and the camera classes: by the real names on their std::_Ref_count_obj2<Camera::X> control
//     blocks (FH5 scrambles the classes' own RTTI names but keeps these); the object vtables are then read off the
//     live objects (object = control block + 0x10, FindMultiCam)
//   - car presentation, presentation camera, UI renderer: by vtable shape (scrambled-name length + slot count; the
//     values FH6's resolver was first built from)
//   - the presentation camera's setters: slots of its vtable
//   - the render command queue: the calls inside the camera's SetViewVolume (slot 0xA8)
//   - the render camera's frustum update: by its code shape (the render-camera fields it uses)
// On the two known exes the tables stay in charge and the resolver's answers are checked against them in the log.
// Needs from the includer: g_base, g_textLo/g_textHi, InText, SafeRead, Log. Also built into tools\resolvetest.exe,
// which runs it on the decrypted image dumps in FH5VR\gamepass (offline check).

uintptr_t g_rdataLo, g_rdataHi, g_dataLo, g_dataHi;

struct VtInfo { uintptr_t vt, col; uint32_t nameLen, slots; };
std::vector<VtInfo> g_vts;

const char* const kCamClasses[] = {"CCamDriver", "CCamHood", "CCamBumperHigh", "CCamFollowHigh", "CCamWheel", "CCamFollowLow"};
constexpr int kNumCams = int(sizeof(kCamClasses) / sizeof(kCamClasses[0]));   // [0] = cockpit
uintptr_t g_ctrlMultiCam;                 // control-block vtables (by name, at launch)
uintptr_t g_ctrlCams[kNumCams];
uintptr_t g_vtMultiCam;                   // object vtables (table, or read off the live objects)
uintptr_t g_vtCams[kNumCams];
uintptr_t g_resCarPres0, g_resPresCam, g_resUiRenderer;   // by shape (0 = not found / ambiguous)
std::vector<uintptr_t> g_uiCands;         // UI renderer shape matches; the live object decides

inline bool InRdata(uintptr_t p) { return p >= g_rdataLo && p < g_rdataHi; }

void FindSections()
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    auto* sec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        uintptr_t lo = g_base + sec[i].VirtualAddress, hi = lo + sec[i].Misc.VirtualSize;
        if (!memcmp(sec[i].Name, ".text", 6)) g_textLo = lo, g_textHi = hi;
        else if (!memcmp(sec[i].Name, ".rdata", 7)) g_rdataLo = lo, g_rdataHi = hi;
        else if (!memcmp(sec[i].Name, ".data", 6)) g_dataLo = lo, g_dataHi = hi;
    }
}

// A CompleteObjectLocator's TypeDescriptor name (real or a scrambled placeholder); null if it is not a locator.
const char* ColName(uintptr_t col)
{
    const auto* c = reinterpret_cast<const uint32_t*>(col);
    if (c[0] != 1 || c[5] != uint32_t(col - g_base)) return nullptr;
    uintptr_t td = g_base + c[3];
    bool inData = td >= g_dataLo && td + 0x18 < g_dataHi;
    if (!inData && !(InRdata(td) && td + 0x18 < g_rdataHi)) return nullptr;
    return reinterpret_cast<const char*>(td + 0x10);
}

uint32_t SlotCount(uintptr_t vt)
{
    const auto* v = reinterpret_cast<const uintptr_t*>(vt);
    uint32_t n = 0;
    while (n < 400 && vt + (n + 1) * 8 <= g_rdataHi && InText(v[n])) n++;
    return n;
}

void IndexVtables()
{
    __try {
        for (uintptr_t a = g_rdataLo; a + 16 <= g_rdataHi; a += 8) {
            uintptr_t col = *reinterpret_cast<const uintptr_t*>(a);
            if ((col & 3) || !InRdata(col) || col + 24 > g_rdataHi) continue;
            const char* nm = ColName(col);
            if (!nm) continue;
            g_vts.push_back({a + 8, col, uint32_t(strnlen(nm, 1024)), SlotCount(a + 8)});
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("resolver: fault while indexing vtables (%zu so far)", g_vts.size());
    }
}

// The one vtable whose locator carries this (real) name; 0 if none or ambiguous.
uintptr_t VtableByName(const char* name)
{
    uintptr_t found = 0;
    int n = 0;
    for (const VtInfo& v : g_vts)
        if (!strcmp(ColName(v.col), name)) found = v.vt, n++;
    if (n != 1) Log("resolver: %d vtable(s) named %s", n, name);
    return n == 1 ? found : 0;
}

// Vtables by shape: scrambled-name length and slot count range. `pair`: two vtables 0x10 apart with the same
// TypeDescriptor, the first with one slot, the range applying to the second (returns the first). `nearTo`: several
// matches -> the one closest to it (within 64 KB).
uintptr_t VtableByShape(const char* what, uint32_t nameLen, uint32_t lo, uint32_t hi, bool pair, uintptr_t nearTo = 0,
                        std::vector<uintptr_t>* all = nullptr)
{
    std::vector<uintptr_t> hits;
    for (size_t i = 0; i < g_vts.size(); i++) {
        const VtInfo& v = g_vts[i];
        if (v.nameLen != nameLen) continue;
        if (pair) {
            if (v.slots != 1 || i + 1 >= g_vts.size()) continue;
            const VtInfo& w = g_vts[i + 1];
            if (w.vt != v.vt + 0x10 || ColName(w.col) != ColName(v.col) || w.slots < lo || w.slots > hi) continue;
        } else if (v.slots < lo || v.slots > hi) {
            continue;
        }
        hits.push_back(v.vt);
    }
    uintptr_t pick = hits.size() == 1 ? hits[0] : 0;
    if (hits.size() > 1 && nearTo) {
        auto dist = [&](uintptr_t a) { return a > nearTo ? a - nearTo : nearTo - a; };
        pick = *std::min_element(hits.begin(), hits.end(), [&](uintptr_t a, uintptr_t b) { return dist(a) < dist(b); });
        if (dist(pick) > 0x10000) pick = 0;
    }
    std::string list;
    for (size_t i = 0; i < hits.size() && i < 8; i++) {
        char b[48];
        snprintf(b, sizeof(b), " exe+0x%llx(%u)", (unsigned long long)(hits[i] - g_base), SlotCount(hits[i] + (pair ? 0x10 : 0)));
        list += b;
    }
    Log("resolver: %s: %zu shape match(es)%s -> %s%llx", what, hits.size(), list.c_str(), pick ? "exe+0x" : "none ",
        (unsigned long long)(pick ? pick - g_base : 0));
    if (all) *all = hits;
    return pick;
}

// The render command queue, read from the presentation camera's SetViewVolume (slot 0xA8):
//   call allocator(proxy) / mov edx, size / call alloc / lea rcx, [command vtable] / ... / call queue
struct CmdQueueInfo { uintptr_t allocator, alloc, queue, vt; unsigned size; };
bool FindCmdQueueIn(const uintptr_t* pcVt, size_t slot, CmdQueueInfo* out)
{
    uintptr_t fn = pcVt[slot / 8];
    unsigned char b[0x100];
    if (!InText(fn) || !SafeRead(reinterpret_cast<void*>(fn), b, sizeof(b))) return false;
    uintptr_t calls[3] = {};
    int nc = 0;
    uintptr_t lea = 0;
    unsigned size = 0;
    for (int i = 0; i + 7 <= int(sizeof(b)) && nc < 3; i++) {
        if (b[i] == 0xC3) break;
        int32_t rel;
        if (b[i] == 0xE8) {
            memcpy(&rel, b + i + 1, 4);
            calls[nc++] = fn + i + 5 + rel;
            i += 4;
        } else if (b[i] == 0xBA && nc == 1 && !size) {
            memcpy(&size, b + i + 1, 4);
            i += 4;
        } else if (b[i] == 0x48 && b[i + 1] == 0x8D && b[i + 2] == 0x0D && nc == 2 && !lea) {
            memcpy(&rel, b + i + 3, 4);
            lea = fn + i + 7 + rel;
            i += 6;
        }
    }
    uintptr_t dtor = 0;
    bool ok = nc == 3 && InText(calls[0]) && InText(calls[1]) && InText(calls[2]) && size >= 0x10 && size <= 0x100 && lea &&
              SafeRead(reinterpret_cast<void*>(lea), &dtor, 8) && InText(dtor);
    if (!ok) {
        Log("resolver: the camera's view-volume setter (exe+0x%llx) is not as expected (%d calls, size 0x%x)",
            (unsigned long long)(fn - g_base), nc, size);
        return false;
    }
    *out = {calls[0], calls[1], calls[2], lea, size};
    return true;
}

// The render camera's frustum update (FH5 1.688: exe+0x129CEA0 Steam, exe+0x1264ED0 Game Pass) - not virtual, so found
// by its shape, which is made of the very render-camera fields EyeFrustumHandler writes before calling it:
//   cmp byte [rcx+0x2F0], 0 (the dirty flag) near the start ... lea rcx, [rbx+0x1E0] (the frustum) ...
//   movss xmm?, [rbx+0x1C4] (the FOV) ... mov byte [rbx+0x2F0], 0
// over every function start in the unwind table. Exactly one match, else 0 (eye frustum off).
uintptr_t FindFrustumUpdate()
{
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_base + reinterpret_cast<IMAGE_DOS_HEADER*>(g_base)->e_lfanew);
    const auto& pd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const auto* rf = reinterpret_cast<const RUNTIME_FUNCTION*>(g_base + pd.VirtualAddress);
    size_t n = pd.Size / sizeof(RUNTIME_FUNCTION);
    auto has = [](const uint8_t* p, size_t len, uint8_t op, uint8_t modMask, uint8_t modVal, uint32_t disp, int imm8) {
        for (size_t i = 0; i + 6 + (imm8 >= 0) <= len; i++)
            if (p[i] == op && (p[i + 1] & modMask) == modVal && !memcmp(p + i + 2, &disp, 4) && (imm8 < 0 || p[i + 6] == imm8))
                return true;
        return false;
    };
    uintptr_t found = 0;
    int hits = 0;
    __try {
        for (size_t k = 0; k < n; k++) {
            uintptr_t f = g_base + rf[k].BeginAddress;
            size_t len = rf[k].EndAddress - rf[k].BeginAddress;
            if (len < 0x40 || !InText(f)) continue;
            const auto* p = reinterpret_cast<const uint8_t*>(f);
            // cmp byte [r+disp32], 0 : 80 /7 (mod 10) within the first 0x20 bytes
            if (!has(p, 0x20, 0x80, 0xF8, 0xB8, 0x2F0, 0)) continue;
            size_t body = len < 0x400 ? len : 0x400;
            if (!has(p, body, 0xC6, 0xF8, 0x80, 0x2F0, 0)) continue;       // mov byte [r+0x2F0], 0
            if (!has(p, body, 0x8D, 0xC0, 0x80, 0x1E0, -1)) continue;      // lea r, [r+0x1E0]
            if (!has(p, body, 0x10, 0xC0, 0x80, 0x1C4, -1)) continue;      // movss xmm, [r+0x1C4]
            found = f;
            hits++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("resolver: fault while looking for the frustum update");
        return 0;
    }
    Log("resolver: render camera frustum update: %d match(es) -> %s%llx", hits, hits == 1 ? "exe+0x" : "none ",
        (unsigned long long)(hits == 1 ? found - g_base : 0));
    return hits == 1 ? found : 0;
}

// At launch: everything that can be found in the exe image alone. False = the camera control blocks are missing.
bool ResolveStatic()
{
    ULONGLONG t0 = GetTickCount64();
    FindSections();
    if (!g_textLo || !g_rdataLo || !g_dataLo) {
        Log("resolver: .text/.rdata/.data not found");
        return false;
    }
    IndexVtables();
    Log("resolver: %zu vtables indexed in %llu ms", g_vts.size(), GetTickCount64() - t0);
    g_ctrlMultiCam = VtableByName(".?AV?$_Ref_count_obj2@VForzaMultiCam@Camera@@@std@@");
    int cams = 0;
    for (int i = 0; i < kNumCams; i++) {
        std::string n = std::string(".?AV?$_Ref_count_obj2@V") + kCamClasses[i] + "@Camera@@@std@@";
        g_ctrlCams[i] = VtableByName(n.c_str());
        cams += g_ctrlCams[i] != 0;
    }
    Log("resolver: control blocks: ForzaMultiCam %s, cameras %d/%d", g_ctrlMultiCam ? "found" : "MISSING", cams, kNumCams);
    g_resCarPres0 = VtableByShape("car presentation", 97, 150, 260, true);
    g_resPresCam = VtableByShape("presentation camera", 66, 66, 80, false, g_resCarPres0);
    g_resUiRenderer = VtableByShape("UI renderer", 16, 78, 92, false, 0, &g_uiCands);   // several: the live object decides
    return g_ctrlMultiCam && g_ctrlCams[0];
}
