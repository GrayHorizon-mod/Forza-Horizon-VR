// ghlog.inc - the log writer (shared by the four mods; master: FH6VR/vr). Included in camhook.cpp after g_log / g_mx.
//
// GrayHorizon 2026-12-16 ("we do have a lot of debug stuff probably in the log that might could be removed"): a 22-minute FH6
// session wrote 1.5 MB, an FH4 one 7 MB - nearly all of it ~30 status lines every 5 s, the events a tester's problem
// needs (scenes, cameras, menus, errors) ~5% of it. And every line was flushed to the file on the spot, some on the
// game's Present thread.
//
// Now, per line (the text decides - no call site changed):
//   - events: written, as before
//   - the main status lines (frame timing, headset rate, GPU load, warp, HUD layer, CPU, upscaler): every 30 s
//   - the developer detail (TAA, DLSS chain, VRS, probes, binds, exposure internals ...): only with log_detail=1
//     ([settings] in the ini; read at start), and for 3 s after a frame capture (the capture hotkey)
//   - one line repeated 5+ times in 5 s (an error every frame): the rest of that 5 s counted, then one note
//   - lines starting with spaces continue the line before: kept or dropped with it
// Lines go to the C runtime's buffer; a thread flushes it every 250 ms. A line with FAIL / failed / error / crash /
// removed / hung / WRONG is flushed at once, and the crash logger and the exit note flush first (GhLogFlushNow).

int g_logDetail;   // log_detail=1: every line, as before 2026-12-16

struct GhLogRule {
    const char* start;   // the line starts with this
    const char* has;     // and holds this (nullptr: anything)
    int kind;            // 1 = every 30 s, 2 = only with log_detail
};
const GhLogRule kGhLogRules[] = {
    // detail first (some share a start with a summary line)
    {"hud layer (5s): back-buffer", nullptr, 2},
    {"toolkit (10s)", nullptr, 1},   // OpenXR Toolkit's copied RTVs: every 30 s (2026-12-16)
    {"eye split: ", "per 720 frames", 2},
    {"other cars: ", "quick passes avg", 2},
    {"other cars: ", "list changes", 2},
    {"other cars: ", " pass - ", 2},
    {"other cars: ", " pass: ", 2},
    {"other cars: ", "car object(s) listed", 2},
    {"other cars: ", "motion vector passes/5s", 2},
    {"warp layers: ", "with a tag place this frame", 2},
    {"warp layers (5s)", nullptr, 2},
    {"report:", nullptr, 2},
    {"probe:", nullptr, 2},
    {"tag layer (5s)", nullptr, 2},
    {"car size (5s)", nullptr, 2},
    {"road plane (5s)", nullptr, 2},
    {"dx: ", "presents/5s", 2},
    {"menu detector:", nullptr, 2},
    {"perf: upscaler stages", nullptr, 2},
    {"dlss chain (5s)", nullptr, 2},
    {"taa: ", "runs/5s", 2},
    {"taa: ", "| 5s:", 2},
    {"taa: depth probe", nullptr, 2},
    {"taa: straight ahead", nullptr, 2},
    {"vrs: ", "foveated binds", 2},
    {"cpu: where", nullptr, 2},
    {"upscaling: ", nullptr, 2},
    {"mip bias ", "game samplers", 2},
    {"xr: frame cap on", nullptr, 2},
    {"xr: runtime IPD", nullptr, 2},
    {"xr: frame queue at Present", nullptr, 2},
    {"xr: eye directions", nullptr, 2},
    {"xr: ", "repeated rewind images skipped (5s)", 2},
    {"eye tag (5s)", nullptr, 2},
    {"reflection fix (5s)", nullptr, 2},
    {"weather particles: ", "/5s", 2},
    {"bumper view: bump smoothing", nullptr, 2},
    {"late frame:", nullptr, 2},
    {"eye frustum: ", "built on the render thread", 2},
    {"outside meter (5s)", nullptr, 2},
    {"exposure trace (5s)", nullptr, 2},
    {"exposure pass patch (5s)", nullptr, 2},
    {"meter checks (5s)", nullptr, 2},
    {"night fade (5s)", nullptr, 2},
    {"metering (5s)", nullptr, 2},
    {"max exposure (5s)", nullptr, 2},
    {"past the game's limit (5s)", nullptr, 2},
    {"gpu jobs (5s)", nullptr, 2},
    {"compute_barrier=", "(5s)", 2},
    {"fx pm ", nullptr, 2},
    {"swap pass", nullptr, 2},
    {"hooked deferred camera object at", nullptr, 2},
    {"wheel pad: wheel ", nullptr, 2},
    {"ui ", ": bind back buffer", 2},
    {"tonemap list ", nullptr, 2},
    {"projection survey", nullptr, 2},
    {"desc: ", nullptr, 2},
    {"history diag", nullptr, 2},
    {"hist swap", nullptr, 2},
    {"ngx: [", nullptr, 2},
    // the main status: every 30 s
    {"xr: headset rate (5s)", nullptr, 1},
    {"xr: ", "stereo pairs", 1},
    {"xr: xrWaitFrame (5s)", nullptr, 1},
    {"frame timing (5s", nullptr, 1},
    {"late frames (5s)", nullptr, 1},
    {"warp (5s)", nullptr, 1},
    {"perf: GPU load", nullptr, 1},
    {"hud layer (5s)", nullptr, 1},
    {"cpu: process", nullptr, 1},
    {"", " upscaled / ", 1},
    {"car exposure (5s)", nullptr, 1},
    {"exposure vs game (5s)", nullptr, 1},
};
constexpr int kGhLogRuleN = int(sizeof(kGhLogRules) / sizeof(kGhLogRules[0]));
ULONGLONG g_logRuleAt[kGhLogRuleN];
bool g_logPrevKept = true;
ULONGLONG g_logAllUntil;
char g_logLine[8192];        // (under g_mx: not on the caller's stack - some game threads have small ones, GitHub #3)
volatile bool g_logDirty;
HANDLE g_logFlusher;

struct GhLogRep {
    unsigned hash;
    ULONGLONG since;   // this 5 s window began
    int count;         // seen in it
    int dropped;       // of those, not written
    char text[96];
};
GhLogRep g_logRep[16];

// 0 = event (always), 1 = every 30 s, 2 = only with log_detail; *rule = the rule
int GhLogClass(const char* s, int* rule)
{
    for (int i = 0; i < kGhLogRuleN; i++) {
        const GhLogRule& r = kGhLogRules[i];
        size_t n = strlen(r.start);
        if (strncmp(s, r.start, n)) continue;
        if (r.has && !strstr(s + n, r.has)) continue;
        *rule = i;
        return r.kind;
    }
    return 0;
}

bool GhLogUrgent(const char* s)
{
    return strstr(s, "FAIL") || strstr(s, "failed") || strstr(s, "error") || strstr(s, "crash") || strstr(s, "removed") ||
           strstr(s, "hung") || strstr(s, "WRONG");
}

void GhLogStamp()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
}

// (under g_mx) the repeats a closed window left out
void GhLogRepNotes(ULONGLONG now)
{
    for (GhLogRep& r : g_logRep) {
        if (!r.dropped || now - r.since < 5000) continue;
        GhLogStamp();
        fprintf(g_log, "(the line \"%s%s\" came %d more time(s) in those 5 s)\r\n", r.text, strlen(r.text) >= 95 ? "..." : "",
                r.dropped);
        r.dropped = 0;
        g_logDirty = true;
    }
}

DWORD WINAPI GhLogFlushLoop(LPVOID)
{
    for (;;) {
        Sleep(250);
        std::lock_guard<std::mutex> lk(g_mx);
        if (!g_log) continue;
        GhLogRepNotes(GetTickCount64());
        if (g_logDirty) {
            g_logDirty = false;
            fflush(g_log);
        }
    }
}

// the crash logger and the exit note, before they write straight to the file (a crashed thread may hold the lock)
void GhLogFlushNow()
{
    if (!g_mx.try_lock()) return;
    if (g_log) fflush(g_log);
    g_mx.unlock();
}

void LogV(const char* fmt, va_list ap)
{
    if (!g_log) return;
    std::lock_guard<std::mutex> lk(g_mx);
    int n = vsnprintf(g_logLine, sizeof(g_logLine), fmt, ap);
    if (n < 0) return;
    if (n >= int(sizeof(g_logLine))) n = int(sizeof(g_logLine)) - 1;
    ULONGLONG now = GetTickCount64();
    if (!strncmp(g_logLine, "frame capture requested", 23)) g_logAllUntil = now + 3000;
    const bool all = g_logDetail || now < g_logAllUntil;
    bool keep = true;
    if (g_logLine[0] == ' ') {
        keep = all || g_logPrevKept;   // (continues the line before)
    } else {
        int rule = 0, kind = GhLogClass(g_logLine, &rule);
        if (!all && kind == 2) keep = false;
        if (!all && kind == 1) {
            if (g_logRuleAt[rule] && now - g_logRuleAt[rule] < 29000) keep = false;
            else g_logRuleAt[rule] = now;
        }
        g_logPrevKept = keep;
        if (keep && kind == 0 && !g_logDetail) {
            // one line over and over (an error every frame): 5 in a 5 s window, then counted
            unsigned h = 2166136261u;
            for (const char* p = g_logLine; *p; p++) h = (h ^ (unsigned char)*p) * 16777619u;
            GhLogRep* e = nullptr;
            for (GhLogRep& r : g_logRep)
                if (r.count && r.hash == h) e = &r;
            if (e && now - e->since < 5000) {
                if (++e->count > 5) {
                    e->dropped++;
                    keep = false;
                }
            } else {
                if (!e) {   // a slot: the oldest
                    e = &g_logRep[0];
                    for (GhLogRep& r : g_logRep)
                        if (r.since < e->since) e = &r;
                    if (e->dropped) {   // (its note first)
                        e->since = 0;
                        GhLogRepNotes(now);
                    }
                    e->hash = h;
                    strncpy_s(e->text, g_logLine, _TRUNCATE);
                    e->dropped = 0;
                } else if (e->dropped) {
                    GhLogRepNotes(now);
                }
                e->since = now;
                e->count = 1;
            }
        }
    }
    if (!keep) return;
    GhLogStamp();
    fwrite(g_logLine, 1, size_t(n), g_log);
    fputs("\r\n", g_log);
    if (GhLogUrgent(g_logLine)) {
        fflush(g_log);
    } else {
        g_logDirty = true;
        if (!g_logFlusher) g_logFlusher = CreateThread(nullptr, 64 * 1024, GhLogFlushLoop, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    }
}

// FH3 / FH4's 5 s camera report writes its lines straight to the file (under g_mx): only with log_detail
void ReportF(const char* fmt, ...)
{
    if (!g_logDetail || !g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    g_logDirty = true;
}
