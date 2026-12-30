// ghcpu.inc - which CPU cores the busy threads run on (2026-11-17). Identical copy in FH3VR/dll, FH4VR/dll, FH5VR/vr,
// FH6VR/vr; included in camhook.cpp after Log().
//
// Why: FH games are often limited by one or two threads (FH6's render / submit thread). On a Ryzen X3D only one chiplet
// has the big L3 (V-Cache) and the game runs noticeably faster there; on an Intel hybrid CPU the P cores are the fast
// ones. A log could not tell where those threads ran. Now:
//   - once at start: the L3 groups (cores sharing one L3), their sizes, the core classes (P / E), the process affinity;
//   - our own hooks call GhCpuSample on the game thread (camera update), the submit threads (ExecuteCommandLists) and the
//     present thread: GetCurrentProcessorNumberEx, a few counters, nothing else;
//   - every report (GhCpuWhere): each sampled thread's share per L3 group, the cores it was seen on, its busy %, and each
//     L3 group's load from all programs; a note when a busy thread sits off the big-L3 group / off the P cores.
// GhCpuReportLite: the "cpu: process ... busiest threads" line for the mods without FH6's CpuReport.
// (camhook.cpp includes <tlhelp32.h>, <algorithm>, <string>, <unordered_map> and <vector> at its top: this file is
// included inside camhook's anonymous namespace, where no header may be first included.)

enum { GHCPU_GAME = 0, GHCPU_SUBMIT = 1, GHCPU_PRESENT = 2 };

namespace ghcpu {
const int kMaxCpu = 256, kMaxGrp = 8, kSlots = 24;
int g_grpOf[kMaxCpu];          // logical cpu (group * 64 + number) -> L3 group, -1 = unknown
BYTE g_classOf[kMaxCpu];       // its core's efficiency class (higher = faster; all 0 on CPUs with one kind of core)
BYTE g_maxClass;
int g_nGrp, g_bigGrp = -1;     // the L3 group with the largest L3 when they differ (X3D), else -1
DWORD g_grpMB[kMaxGrp];
KAFFINITY g_grpMask[kMaxGrp];  // (processor group 0 only - every desktop CPU up to 64 logical cores)
char g_grpText[kMaxGrp][96];
volatile LONG g_ready;
struct Slot {
    volatile LONG tid;
    volatile LONG what;        // GHCPU_* of the first sample
    volatile LONG total, fast, n[kMaxGrp];
    volatile LONG64 seen;      // logical cores it was seen on (group 0)
};
Slot g_slot[kSlots];
volatile LONG g_notes;

// "0-15" / "0-7,16-23" for a core mask
void MaskText(KAFFINITY m, char* out, size_t cap)
{
    out[0] = 0;
    for (int b = 0; b < 64;) {
        if (!(m & (KAFFINITY(1) << b))) { b++; continue; }
        int e = b;
        while (e + 1 < 64 && (m & (KAFFINITY(1) << (e + 1)))) e++;
        char t[24];
        if (e == b) snprintf(t, sizeof(t), "%s%d", out[0] ? "," : "", b);
        else snprintf(t, sizeof(t), "%s%d-%d", out[0] ? "," : "", b, e);
        strncat_s(out, cap, t, _TRUNCATE);
        b = e + 1;
    }
    if (!out[0]) strcpy_s(out, cap, "none");
}

const char* WhatName(LONG w) { return w == GHCPU_GAME ? "game" : w == GHCPU_SUBMIT ? "submit" : w == GHCPU_PRESENT ? "present" : "?"; }
}  // namespace ghcpu

// Once, at start (from the worker): the CPU's layout.
void GhCpuInit()
{
    using namespace ghcpu;
    if (g_ready) return;
    for (int i = 0; i < kMaxCpu; i++) g_grpOf[i] = -1, g_classOf[i] = 0;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationAll, nullptr, &len);
    std::vector<uint8_t> buf(len ? len : 1);
    KAFFINITY classMask[8] = {};
    if (len && GetLogicalProcessorInformationEx(RelationAll, reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len)) {
        for (DWORD off = 0; off + sizeof(DWORD) * 2 <= len;) {
            auto* p = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + off);
            if (!p->Size) break;
            if (p->Relationship == RelationCache && p->Cache.Level == 3 && g_nGrp < kMaxGrp) {
                int gi = g_nGrp++;
                const GROUP_AFFINITY& ga = p->Cache.GroupMask;
                g_grpMB[gi] = p->Cache.CacheSize / (1024 * 1024);
                if (ga.Group == 0) g_grpMask[gi] = ga.Mask;
                for (int b = 0; b < 64; b++)
                    if (ga.Mask & (KAFFINITY(1) << b)) {
                        int id = ga.Group * 64 + b;
                        if (id < kMaxCpu) g_grpOf[id] = gi;
                    }
                MaskText(ga.Mask, g_grpText[gi], sizeof(g_grpText[gi]));
            } else if (p->Relationship == RelationProcessorCore && p->Processor.GroupCount) {
                BYTE ec = p->Processor.EfficiencyClass;
                const GROUP_AFFINITY& ga = p->Processor.GroupMask[0];
                if (ec > g_maxClass) g_maxClass = ec;
                if (ga.Group == 0 && ec < 8) classMask[ec] |= ga.Mask;
                for (int b = 0; b < 64; b++)
                    if (ga.Mask & (KAFFINITY(1) << b)) {
                        int id = ga.Group * 64 + b;
                        if (id < kMaxCpu) g_classOf[id] = ec;
                    }
            }
            off += p->Size;
        }
    }
    DWORD big = 0, least = ~0u;
    for (int i = 0; i < g_nGrp; i++) {
        if (g_grpMB[i] > big) big = g_grpMB[i], g_bigGrp = i;
        if (g_grpMB[i] < least) least = g_grpMB[i];
    }
    if (g_nGrp < 2 || big == least) g_bigGrp = -1;
    for (int i = 0; i < g_nGrp; i++)
        Log("cpu: L3 group %d: logical cores %s, %lu MB L3%s", i, g_grpText[i], g_grpMB[i],
            i == g_bigGrp ? " (the largest: V-Cache - games run fastest here)" : "");
    if (!g_nGrp) Log("cpu: L3 groups unknown");
    if (g_maxClass > 0) {
        char f[96], s[96];
        MaskText(classMask[g_maxClass], f, sizeof(f));
        KAFFINITY rest = 0;
        for (int c = 0; c < g_maxClass && c < 8; c++) rest |= classMask[c];
        MaskText(rest, s, sizeof(s));
        Log("cpu: hybrid CPU: fast (P) cores %s, efficient (E) cores %s", f, s);
    }
    DWORD_PTR pm = 0, sm = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &pm, &sm)) {
        char t[96];
        MaskText(pm, t, sizeof(t));
        if (pm != sm) Log("cpu: the game is limited to logical cores %s (affinity set by hand or by a tool)", t);
        else Log("cpu: the game may run on every core (%s)", t);
    }
    InterlockedExchange(&g_ready, 1);
}

// From our hooks: which core this thread is on right now. Cheap (no system call on current CPUs). camhook gives dxhook
// GhCpuSample(int) outside its anonymous namespace, which calls this.
void GhCpuSampleIn(int what)
{
    using namespace ghcpu;
    if (!g_ready) return;
    PROCESSOR_NUMBER pn;
    GetCurrentProcessorNumberEx(&pn);
    int id = pn.Group * 64 + pn.Number;
    if (id >= kMaxCpu) return;
    LONG tid = LONG(GetCurrentThreadId());
    Slot* s = nullptr;
    for (int i = 0; i < kSlots && !s; i++) {
        LONG t = g_slot[i].tid;
        if (t == tid) s = &g_slot[i];
        else if (!t) {
            LONG was = InterlockedCompareExchange(&g_slot[i].tid, tid, 0);
            if (!was) {
                InterlockedExchange(&g_slot[i].what, what);
                s = &g_slot[i];
            } else if (was == tid)
                s = &g_slot[i];
        }
    }
    if (!s) return;
    InterlockedIncrement(&s->total);
    int gi = g_grpOf[id];
    if (gi >= 0) InterlockedIncrement(&s->n[gi]);
    if (g_classOf[id] == g_maxClass) InterlockedIncrement(&s->fast);
    if (pn.Group == 0) InterlockedOr64(&s->seen, LONG64(1) << pn.Number);
}

// Every report: where the sampled threads ran since the last one, and the L3 groups' load from all programs.
// tids / pcts: the busiest threads (busy % of one core) for the labels; may be empty.
// GH_CPU_IN3D: the mod's "driving in 3D right now" test, defined before the include (else always true).
#ifndef GH_CPU_IN3D
#define GH_CPU_IN3D true
#endif
void GhCpuWhere(const DWORD* tids, const double* pcts, int nt)
{
    using namespace ghcpu;
    if (!g_ready) return;
    bool in3d = GH_CPU_IN3D;
    // L3 groups' load (all programs): per-core busy time, group 0
    typedef LONG(NTAPI * QsiFn)(int, PVOID, ULONG, PULONG);
    static QsiFn qsi = (QsiFn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    struct Perf { LARGE_INTEGER idle, kernel, user, r1[2]; ULONG r2; };
    static Perf last[64];
    static bool haveLast;
    Perf now[64] = {};
    ULONG got = 0;
    char load[300] = "";
    if (qsi && g_nGrp && qsi(8 /* SystemProcessorPerformanceInformation */, now, sizeof(now), &got) == 0) {
        int n = int(got / sizeof(Perf));
        if (haveLast)
            for (int g = 0; g < g_nGrp; g++) {
                double busy = 0, all = 0;
                for (int c = 0; c < n && c < 64; c++) {
                    if (!(g_grpMask[g] & (KAFFINITY(1) << c))) continue;
                    double tot = double(now[c].kernel.QuadPart - last[c].kernel.QuadPart + now[c].user.QuadPart - last[c].user.QuadPart);
                    double idle = double(now[c].idle.QuadPart - last[c].idle.QuadPart);   // (kernel time includes idle)
                    all += tot, busy += tot - idle;
                }
                char t[120];
                snprintf(t, sizeof(t), "%s%s %.0f%%", load[0] ? ", " : "", g_grpText[g], all > 0 ? 100.0 * busy / all : 0.0);
                strncat_s(load, t, _TRUNCATE);
            }
        memcpy(last, now, sizeof(last));
        haveLast = true;
    }
    // the sampled threads, busiest first by samples
    std::string line;
    int order[kSlots], no = 0;
    for (int i = 0; i < kSlots; i++)
        if (g_slot[i].tid && g_slot[i].total >= 20) order[no++] = i;
    std::sort(order, order + no, [](int a, int b) { return g_slot[a].total > g_slot[b].total; });
    for (int k = 0; k < no && k < 5; k++) {
        Slot& s = g_slot[order[k]];
        DWORD tid = DWORD(s.tid);
        double pct = -1;
        for (int j = 0; j < nt; j++)
            if (tids[j] == tid) pct = pcts[j];
        char cores[96], t[300], grp[160] = "";
        MaskText(KAFFINITY(s.seen), cores, sizeof(cores));
        if (g_nGrp > 1)
            for (int g = 0; g < g_nGrp; g++) {
                char u[48];
                snprintf(u, sizeof(u), "%sL3 %d %.0f%%", grp[0] ? " / " : "", g, 100.0 * s.n[g] / s.total);
                strncat_s(grp, u, _TRUNCATE);
            }
        if (g_maxClass > 0) {
            char u[48];
            snprintf(u, sizeof(u), "%sP cores %.0f%%", grp[0] ? " / " : "", 100.0 * s.fast / s.total);
            strncat_s(grp, u, _TRUNCATE);
        }
        char busy[24] = "";
        if (pct >= 0) snprintf(busy, sizeof(busy), ", %.0f%% busy", pct);
        snprintf(t, sizeof(t), "%s%lu (%s%s): %s%scores %s", line.empty() ? "" : " | ", tid, WhatName(s.what), busy, grp,
                 grp[0] ? ", " : "", cores);
        line += t;
        // a busy thread off the fast cores: say so (a few times per session). Only while driving in 3D and for 3 reports
        // in a row: Windows moves the threads to the other chiplet as soon as the load drops in a menu (FH6 11-17: the
        // submit thread was 99-100% on the V-Cache cores the whole drive, then 0% within 5 s of the pause menu).
        static int bad[kSlots];
        bool offBig = g_bigGrp >= 0 && s.n[g_bigGrp] < s.total * 8 / 10;
        bool offP = g_maxClass > 0 && s.fast < s.total * 8 / 10;
        int& run = bad[order[k]];
        run = pct >= 40 && (offBig || offP) && in3d ? run + 1 : 0;
        if (run == 3 && InterlockedIncrement(&g_notes) <= 3) {
            if (offBig)
                Log("cpu: note: thread %lu (%s, %.0f%% busy) ran on the V-Cache cores (%s) only %.0f%% of the time. On a Ryzen X3D "
                    "the game is faster there: Windows Game Mode and the AMD chipset driver normally keep it there; setting the "
                    "game's affinity to %s is the manual way.", tid, WhatName(s.what), pct, g_grpText[g_bigGrp],
                    100.0 * s.n[g_bigGrp] / s.total, g_grpText[g_bigGrp]);
            else
                Log("cpu: note: thread %lu (%s, %.0f%% busy) ran on the fast (P) cores only %.0f%% of the time.", tid,
                    WhatName(s.what), pct, 100.0 * s.fast / s.total);
        }
    }
    for (int i = 0; i < kSlots; i++) {   // the next report counts afresh (the threads keep their places)
        InterlockedExchange(&g_slot[i].total, 0);
        InterlockedExchange(&g_slot[i].fast, 0);
        InterlockedExchange64(&g_slot[i].seen, 0);
        for (int g = 0; g < kMaxGrp; g++) InterlockedExchange(&g_slot[i].n[g], 0);
    }
    if (!line.empty() || load[0])
        Log("cpu: where%s: %s%s%s", in3d ? "" : " (menu / flat screen)", line.empty() ? "no samples" : line.c_str(),
            load[0] ? " | L3 group load (all programs): " : "", load);
}

// For the mods without FH6's CpuReport: process CPU and the busiest threads (busy % of one core), then GhCpuWhere.
// The first call logs the CPU model and its layout (GhCpuInit).
void GhCpuReportLite()
{
    static bool said;
    if (!said) {
        said = true;
        char cpu[128] = "";
        DWORD n = sizeof(cpu), mhz = 0, mn = sizeof(mhz);
        RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "ProcessorNameString",
                     RRF_RT_REG_SZ, nullptr, cpu, &n);
        RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "~MHz", RRF_RT_REG_DWORD,
                     nullptr, &mhz, &mn);
        for (size_t i = strlen(cpu); i && cpu[i - 1] == ' '; i--) cpu[i - 1] = 0;   // AMD pads the name with spaces
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        MEMORYSTATUSEX ms{sizeof(ms)};
        GlobalMemoryStatusEx(&ms);
        Log("cpu: %s (%lu MHz), %lu logical cores, %.0f GB RAM", *cpu ? cpu : "unknown CPU", mhz, si.dwNumberOfProcessors,
            double(ms.ullTotalPhys) / (1024.0 * 1024 * 1024));
        GhCpuInit();
    }
    static ULONGLONG lastWall, lastProc;
    static std::unordered_map<DWORD, ULONGLONG> lastThread;
    auto ft = [](const FILETIME& f) { return (ULONGLONG(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    FILETIME c, e, k, u, wf;
    GetSystemTimeAsFileTime(&wf);
    ULONGLONG wall = ft(wf);
    if (!GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) return;
    ULONGLONG proc = ft(k) + ft(u);
    DWORD top[4] = {};
    double pct4[4] = {};
    std::unordered_map<DWORD, ULONGLONG> now;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te{sizeof(te)};
        DWORD pid = GetCurrentProcessId();
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!th) continue;
            if (GetThreadTimes(th, &c, &e, &k, &u)) {
                ULONGLONG t = ft(k) + ft(u);
                now[te.th32ThreadID] = t;
                auto it = lastThread.find(te.th32ThreadID);
                if (lastWall && it != lastThread.end() && wall > lastWall) {
                    double p = 100.0 * double(t - it->second) / double(wall - lastWall);
                    for (int i = 0; i < 4; i++)
                        if (p > pct4[i]) {
                            for (int j = 3; j > i; j--) top[j] = top[j - 1], pct4[j] = pct4[j - 1];
                            top[i] = te.th32ThreadID, pct4[i] = p;
                            break;
                        }
                }
            }
            CloseHandle(th);
        }
        CloseHandle(snap);
    }
    lastThread.swap(now);
    if (lastWall && wall > lastWall) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        double cores = double(proc - lastProc) / double(wall - lastWall);
        char t[200] = "";
        for (int i = 0; i < 4; i++)
            if (top[i]) {
                char b[48];
                snprintf(b, sizeof(b), " %lu:%.0f%%", top[i], pct4[i]);
                strcat_s(t, b);
            }
        Log("cpu: process %.1f of %lu logical cores (%.0f%%) | busiest threads%s", cores, si.dwNumberOfProcessors,
            100.0 * cores / si.dwNumberOfProcessors, t);
        GhCpuWhere(top, pct4, 4);
    }
    lastWall = wall;
    lastProc = proc;
}
