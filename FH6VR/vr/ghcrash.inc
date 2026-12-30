// ghcrash.inc - the crash logger (the same file in all four mods; included once, by camhook.cpp).
//
// A crash the game does not handle itself lands in the log as: the exception code, where it happened as
// module+offset, the thread, its stack (how much was left), and a walk of the call stack, module+offset per
// frame. Offsets in our own DLL map to functions with the xinput1_3.map that the build leaves next to it (only
// for that exact build); game offsets go with the exe build stamp near the top of the log.
//
// An unhandled-exception filter, so only crashes nobody handled: the game's own __try / __except and first-chance
// exceptions never get here. The game (or the Steam overlay) can put its own filter in after ours; the writer
// thread checks every two seconds and puts ours back in front, passing on to theirs.
//
// The crashed thread does almost nothing: it hands the exception to the writer thread (made at launch, its own
// stack) and waits for it. So a stack overflow or a guard-page fault with no stack left still gets logged, and
// nothing allocates: the writer formats into a static buffer, writes straight to the log file's handle, finds
// modules by walking the loader's list (no loader lock) and unwinds with RtlVirtualUnwind.
//
// Test: <mod>.ini [debug] crash_test=1 access violation, 2 stack overflow, 3 guard-page fault (issue #3's code),
// 4 the GPU device removed (give it crash_test_delay=75, the game needs to be running),
// crash_test_delay=<seconds after launch, default 20>. Off when missing.

#include <io.h>
#include <winternl.h>
#include <intrin.h>

namespace ghc {

HANDLE g_file;                          // the log's own handle (the CRT's FILE, flushed after every line)
HMODULE g_self;
const char* g_tag;                      // "gh6vr 1.0.4"
LPTOP_LEVEL_EXCEPTION_FILTER g_prev;    // the filter that was there before ours (the game's)
HANDLE g_go, g_done, g_thread;
DWORD g_threadId;
volatile LONG g_busy;                   // ours is running (a chained filter calling back to us = pass on)
volatile LONG g_count;                  // crashes logged (at most a few: a filter that resumes could repeat)
// the crash, handed from the crashed thread to the writer
EXCEPTION_POINTERS* g_ep;
DWORD g_tid;
ULONG_PTR g_stackLo, g_stackHi;        // the crashed thread's whole reserved stack (TEB DeallocationStack .. StackBase)
CONTEXT g_ctx;                          // the unwind works on a copy
char g_buf[1024];                       // one line
char g_name[64];                        // a module name
size_t g_len;

void Put(const char* s)
{
    while (*s && g_len < sizeof(g_buf) - 3) g_buf[g_len++] = *s++;
}

void Hex(ULONG_PTR v)
{
    char t[20];
    int n = 0;
    do {
        t[n++] = "0123456789ABCDEF"[v & 15];
        v >>= 4;
    } while (v && n < 16);
    Put("0x");
    while (n && g_len < sizeof(g_buf) - 3) g_buf[g_len++] = t[--n];
}

void Dec(unsigned long long v)
{
    char t[24];
    int n = 0;
    do {
        t[n++] = char('0' + v % 10);
        v /= 10;
    } while (v && n < 20);
    while (n && g_len < sizeof(g_buf) - 3) g_buf[g_len++] = t[--n];
}

void Begin(const char* kind = "CRASH: ")
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    g_len = 0;
    char ts[16] = {char('0' + t.wHour / 10), char('0' + t.wHour % 10), ':', char('0' + t.wMinute / 10),
                   char('0' + t.wMinute % 10), ':', char('0' + t.wSecond / 10), char('0' + t.wSecond % 10), '.',
                   char('0' + t.wMilliseconds / 100), char('0' + t.wMilliseconds / 10 % 10),
                   char('0' + t.wMilliseconds % 10), ' ', 0};
    Put(ts);
    Put(kind);
}

void End()
{
    g_buf[g_len++] = '\r';
    g_buf[g_len++] = '\n';
    if (!g_file) return;
    LARGE_INTEGER z{};
    SetFilePointerEx(g_file, z, nullptr, FILE_END);
    DWORD w;
    WriteFile(g_file, g_buf, DWORD(g_len), &w, nullptr);
}

// the module holding address a: its base, name in g_name (false = none). The loader's list, read without its
// lock (a crashed thread may hold it); a list caught changing just gives no name.
bool FindModule(ULONG_PTR a, ULONG_PTR* base)
{
    g_name[0] = 0;
    __try {
        PPEB peb = NtCurrentTeb()->ProcessEnvironmentBlock;
        LIST_ENTRY* head = &peb->Ldr->InMemoryOrderModuleList;
        int guard = 0;
        for (LIST_ENTRY* l = head->Flink; l != head && guard < 2000; l = l->Flink, guard++) {
            auto* e = CONTAINING_RECORD(l, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
            ULONG_PTR b = ULONG_PTR(e->DllBase), size = ULONG_PTR(e->Reserved3[1]);   // Reserved3[1] = SizeOfImage
            if (a < b || a >= b + size) continue;
            const wchar_t* p = e->FullDllName.Buffer;
            int n = e->FullDllName.Length / 2, s = 0;
            for (int i = 0; i < n; i++)
                if (p[i] == L'\\' || p[i] == L'/') s = i + 1;
            int k = 0;
            for (int i = s; i < n && k < int(sizeof(g_name)) - 1; i++) g_name[k++] = p[i] < 128 ? char(p[i]) : '?';
            g_name[k] = 0;
            *base = b;
            return true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_name[0] = 0;
    }
    return false;
}

void Where(ULONG_PTR a)
{
    ULONG_PTR b;
    if (FindModule(a, &b)) {
        Put(g_name[0] ? g_name : "?");
        Put("+");
        Hex(a - b);
    } else {
        Hex(a);
        Put(" (in no module)");
    }
}

const char* CodeName(DWORD c)
{
    switch (c) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_GUARD_PAGE: return "guard-page violation";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_INT_OVERFLOW: return "integer overflow";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds";
    case EXCEPTION_BREAKPOINT: return "breakpoint";
    case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "non-continuable exception";
    case EXCEPTION_INVALID_DISPOSITION: return "invalid disposition";
    case 0xE06D7363: return "C++ exception (throw)";
    case 0xC0000409: return "stack buffer overrun / fail-fast";
    case 0xC0000374: return "heap corruption";
    default: return c >= 0xC0000000 ? "error" : "other";
    }
}

// for the ordinary log lines (not on the crash path): "name+0x..." of an address
const char* ModuleOf(const void* a, char (&out)[MAX_PATH])
{
    HMODULE m = nullptr;
    char path[MAX_PATH];
    if (!a || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                  static_cast<LPCSTR>(a), &m) ||
        !GetModuleFileNameA(m, path, MAX_PATH)) {
        sprintf_s(out, "%p", a);
        return out;
    }
    const char* n = strrchr(path, '\\');
    sprintf_s(out, "%s+0x%llX", n ? n + 1 : path, (unsigned long long)(ULONG_PTR(a) - ULONG_PTR(m)));
    return out;
}

// The stack guard's slots (GhStackLow, below): every 2 s what is new in them, and all of them in a crash report.
GhStackSlot* volatile g_slots;

void StackReport(bool crash)
{
    for (GhStackSlot* s = g_slots; s; s = s->next) {
        size_t room = s->minRoom;
        LONG low = s->low;
        bool game = s->foreignAtMin != 0;
        const char* where = game ? "a stack the game manages itself" : "the thread's own stack";
        if (crash) {
            Begin("stack seen: ");
            Put(s->name);
            Put(" - least ");
            Dec(room / 1024);
            Put(" KB left, on ");
            Put(where);
            if (low) {
                Put(", ");
                Dec(ULONGLONG(low));
                Put(" call(s) passed straight on");
            }
            End();
            continue;
        }
        bool say = s->seen ? room + 4096 <= s->minLogged : game || s->always;
        if (!s->seen || say) s->minLogged = room;
        s->seen = true;
        if (say && s->lines < 12) {
            s->lines++;
            Begin("stack: ");
            Put(s->name);
            Put(" runs on ");
            Put(where);
            Put(", ");
            Dec(room / 1024);
            Put(" KB left");
            End();
        }
        if (low != s->lowLogged && s->lowLines < 20) {
            s->lowLines++;
            Begin("stack: ");
            Put(s->name);
            Put(": ");
            Dec(ULONGLONG(low - s->lowLogged));
            Put(" call(s) with under ");
            Dec(s->need / 1024);
            Put(" KB of stack left (least ");
            Dec(room / 1024);
            Put(" KB, on ");
            Put(where);
            Put(") passed straight on, without the mod's part");
            End();
            s->lowLogged = low;
        }
    }
}

void (*g_ghCrashExtra)();   // set by the mod: more for the report, on the writer thread (DxDredReport)

void Write()
{
    const EXCEPTION_RECORD* r = g_ep->ExceptionRecord;
    ULONG_PTR rsp = 0;
    __try {
        Begin();
        Put("exception ");
        Hex(r->ExceptionCode);
        Put(" (");
        Put(CodeName(r->ExceptionCode));
        if ((r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || r->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
            r->NumberParameters >= 2) {
            ULONG_PTR k = r->ExceptionInformation[0];
            Put(k == 0 ? ": read of " : k == 1 ? ": write to " : k == 8 ? ": execute at " : ": at ");
            Hex(r->ExceptionInformation[1]);
        } else if (r->ExceptionCode == EXCEPTION_GUARD_PAGE && r->NumberParameters >= 2) {
            Put(": at ");
            Hex(r->ExceptionInformation[1]);
        }
        Put(") in thread ");
        Dec(g_tid);
        Put(" - ");
        Put(g_tag);
        End();
        Begin();
        Put("at ");
        Where(ULONG_PTR(r->ExceptionAddress));
        End();
        rsp = ULONG_PTR(g_ep->ContextRecord->Rsp);
        Begin();
        Put("rsp ");
        Hex(rsp);
        Put(", thread stack ");
        Hex(g_stackLo);
        Put(" - ");
        Hex(g_stackHi);
        if (rsp >= g_stackLo && rsp <= g_stackHi) {
            Put(" (");
            Dec((rsp - g_stackLo) / 1024);
            Put(" KB left, ");
            Dec((g_stackHi - rsp) / 1024);
            Put(" KB in use)");
        } else {
            // a stack the game manages itself (its job system; GitHub issue #3): the memory it sits in, how much is
            // committed below rsp (the guard page is under that), and that memory as the bounds for the walk below
            MEMORY_BASIC_INFORMATION m{};
            ULONG_PTR lo = 0, hi = 0;
            if (VirtualQuery(reinterpret_cast<void*>(rsp), &m, sizeof(m))) {
                ULONG_PTR committedLo = ULONG_PTR(m.BaseAddress);
                lo = ULONG_PTR(m.AllocationBase);
                hi = ULONG_PTR(m.BaseAddress) + m.RegionSize;
                for (int i = 0; i < 64 && VirtualQuery(reinterpret_cast<void*>(hi), &m, sizeof(m)) &&
                                m.AllocationBase == reinterpret_cast<void*>(lo); i++)
                    hi = ULONG_PTR(m.BaseAddress) + m.RegionSize;
                Put(" - rsp is NOT on it: on a stack the game manages itself, memory ");
                Hex(lo);
                Put(" - ");
                Hex(hi);
                Put(", ");
                Dec((rsp - committedLo) / 1024);
                Put(" KB committed below rsp");
                g_stackLo = lo;
                g_stackHi = hi;
            } else {
                Put(" (rsp is not on this thread's stack)");
            }
        }
        End();
        Begin();
        Put("rax ");
        Hex(g_ep->ContextRecord->Rax);
        Put(" rcx ");
        Hex(g_ep->ContextRecord->Rcx);
        Put(" rdx ");
        Hex(g_ep->ContextRecord->Rdx);
        Put(" r8 ");
        Hex(g_ep->ContextRecord->R8);
        Put(" r9 ");
        Hex(g_ep->ContextRecord->R9);
        Put(" r10 ");
        Hex(g_ep->ContextRecord->R10);
        Put(" r11 ");
        Hex(g_ep->ContextRecord->R11);
        End();
        memcpy(&g_ctx, g_ep->ContextRecord, sizeof(CONTEXT));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        End();
        return;
    }
    // the call stack: unwind data where the code has it, else a leaf (return address at [rsp])
    Begin();
    Put("call stack (innermost first):");
    End();
    // runs of the same return address (recursion, a stack overflow) are shown once with a count
    ULONG_PTR last = 0;
    int lines = 0, repeats = 0;
    auto flushRepeats = [&]() {
        if (!repeats) return;
        Begin();
        Put("      (the frame above ");
        Dec(repeats);
        Put(repeats == 1 ? " more time)" : " more times)");
        End();
        repeats = 0;
    };
    for (int i = 0; i < 20000 && lines < 40; i++) {
        ULONG_PTR pc = ULONG_PTR(g_ctx.Rip);
        if (!pc) break;
        if (pc == last) {
            repeats++;
        } else {
            flushRepeats();
            Begin();
            Put(" #");
            Dec(i);
            Put(i < 10 ? "  " : " ");
            Where(pc);
            End();
            lines++;
            last = pc;
        }
        bool ok = false;
        __try {
            DWORD64 imageBase = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(DWORD64(pc), &imageBase, nullptr);
            if (f) {
                void* hd = nullptr;
                DWORD64 est = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, DWORD64(pc), f, &g_ctx, &hd, &est, nullptr);
            } else {
                g_ctx.Rip = *reinterpret_cast<DWORD64*>(g_ctx.Rsp);
                g_ctx.Rsp += 8;
            }
            ok = g_ctx.Rsp >= g_stackLo && g_ctx.Rsp <= g_stackHi;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        if (!ok) {
            flushRepeats();
            Begin();
            Put(" (the unwind stopped here)");
            End();
            break;
        }
    }
    flushRepeats();
    // a rough second opinion when the unwind is cut short: return-address-looking values into our DLL near rsp
    ULONG_PTR selfBase;
    if (FindModule(ULONG_PTR(g_self), &selfBase)) {
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(selfBase);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(selfBase + dos->e_lfanew);
        ULONG_PTR selfEnd = selfBase + nt->OptionalHeader.SizeOfImage;
        Begin();
        Put("our DLL on the stack (scan, may include stale values):");
        int found = 0;
        __try {
            ULONG_PTR p = rsp & ~ULONG_PTR(7);
            ULONG_PTR stop = p + 16 * 1024 < g_stackHi ? p + 16 * 1024 : g_stackHi;
            for (; p + 8 <= stop && found < 16; p += 8) {
                ULONG_PTR v = *reinterpret_cast<ULONG_PTR*>(p);
                if (v > selfBase + 0x1000 && v < selfEnd) {
                    Put(" +");
                    Hex(v - selfBase);
                    found++;
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            Put(" (scan stopped)");
        }
        if (!found) Put(" none");
        End();
    }
    StackReport(true);
    if (g_ghCrashExtra) {   // the game's graphics device: a lost GPU ends in a crash too
        __try {
            g_ghCrashExtra();
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    Begin();
    Put("end of crash report (offsets in our DLL: the .map file of this exact build has the functions)");
    End();
}

LONG WINAPI Filter(EXCEPTION_POINTERS* ep)
{
    // a chained filter calling back into ours, or a second thread crashing meanwhile: pass on
    if (InterlockedCompareExchange(&g_busy, 1, 0) != 0) return EXCEPTION_CONTINUE_SEARCH;
    if (InterlockedIncrement(&g_count) <= 3 && g_thread && GetCurrentThreadId() != g_threadId &&
        WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT) {
        g_ep = ep;
        g_tid = GetCurrentThreadId();
        NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
        g_stackLo = *reinterpret_cast<ULONG_PTR*>(reinterpret_cast<char*>(tib) + 0x1478);   // x64 TEB DeallocationStack
        if (!g_stackLo) g_stackLo = ULONG_PTR(tib->StackLimit);
        g_stackHi = ULONG_PTR(tib->StackBase);
        ResetEvent(g_done);
        SetEvent(g_go);
        WaitForSingleObject(g_done, 5000);
    }
    LPTOP_LEVEL_EXCEPTION_FILTER prev = g_prev;
    LONG r = prev ? prev(ep) : EXCEPTION_CONTINUE_SEARCH;
    InterlockedExchange(&g_busy, 0);
    return r;
}

// First-chance crashes (2026-12-04): FH6 catches some crashes itself - its handler suspends every thread and writes a dump
// before any unhandled-exception filter runs, so ours never saw them (a live render size crash froze the game for minutes
// with nothing logged). A vectored handler in front of everything reports a real crash code from game / driver code once,
// then lets it go on as before. Not for our own DLL's addresses (its guarded heap reads may fault on purpose).
LONG WINAPI FirstChance(EXCEPTION_POINTERS* ep)
{
    DWORD c = ep->ExceptionRecord->ExceptionCode;
    if (c != EXCEPTION_ACCESS_VIOLATION && c != 0xC0000409 && c != EXCEPTION_STACK_OVERFLOW && c != 0xC0000374) return EXCEPTION_CONTINUE_SEARCH;
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)ep->ExceptionRecord->ExceptionAddress, &m);
    if (m == g_self) return EXCEPTION_CONTINUE_SEARCH;
    static volatile LONG seen;   // (up to 3: a harmless one the game handles itself should not use up the only report)
    if (InterlockedIncrement(&seen) > 3) return EXCEPTION_CONTINUE_SEARCH;
    Log("crash log: first-chance exception 0x%08lX - reported now, in case the game's own handler takes it", c);
    if (InterlockedCompareExchange(&g_busy, 1, 0) == 0) {
        if (g_thread && GetCurrentThreadId() != g_threadId && WaitForSingleObject(g_thread, 0) == WAIT_TIMEOUT) {
            g_ep = ep;
            g_tid = GetCurrentThreadId();
            NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
            g_stackLo = *reinterpret_cast<ULONG_PTR*>(reinterpret_cast<char*>(tib) + 0x1478);
            if (!g_stackLo) g_stackLo = ULONG_PTR(tib->StackLimit);
            g_stackHi = ULONG_PTR(tib->StackBase);
            ResetEvent(g_done);
            SetEvent(g_go);
            WaitForSingleObject(g_done, 5000);
        }
        InterlockedExchange(&g_busy, 0);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// keeps ours in front: a filter the game sets later gets called after ours
void Rewrap()
{
    LPTOP_LEVEL_EXCEPTION_FILTER was = SetUnhandledExceptionFilter(Filter);
    if (was == Filter) return;
    g_prev = was;
    static int said;
    if (said++ < 3) {
        char m[MAX_PATH];
        Log("crash log: another crash handler was set (%s) - ours runs first, then passes the crash on to it",
            ModuleOf(was, m));
    }
}

DWORD WINAPI Writer(LPVOID)
{
    for (;;) {
        if (WaitForSingleObject(g_go, 2000) == WAIT_OBJECT_0) {
            GhLogFlushNow();   // (the log's buffered lines first - ghlog.inc)
            Write();
            SetEvent(g_done);
        } else {
            Rewrap();
            StackReport(false);
        }
    }
}

int g_test, g_testDelay;
void (*g_ghDeviceTest)();   // crash_test=4, set by the mod (DxRemoveDeviceTest)

__declspec(noinline) void TestAccessViolation(volatile int* p) { *p = 0x5A5A; }

#pragma warning(suppress : 4717)   // recursive on all paths: on purpose
__declspec(noinline) int TestRecurse(int n)
{
    volatile char pad[4096];
    pad[0] = char(n);
    return TestRecurse(n + 1) + pad[0];
}

__declspec(noinline) void TestGuardPage()
{
    void* m = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE | PAGE_GUARD);
    *static_cast<volatile int*>(m) = 1;
}

DWORD WINAPI TestThread(LPVOID)
{
    Sleep(DWORD(g_testDelay) * 1000);
    Log("crash log: crash_test=%d - crashing on purpose now", g_test);
    if (g_test == 4) {
        if (g_ghDeviceTest) g_ghDeviceTest();
        return 0;   // the game notices by itself
    }
    if (g_test == 2) TestRecurse(0);
    else if (g_test == 3) TestGuardPage();
    else TestAccessViolation(nullptr);
    return 0;
}

}   // namespace ghc

namespace ghc {
// the committed parts of game-managed stacks this thread was last seen on (lo, hi): one VirtualQuery per new stack
thread_local ULONG_PTR t_gameStack[4][2];
thread_local unsigned t_gameStackNext;
}

// The stack guard (xrshared.h). Room = from the caller's stack pointer down to the end of the stack: the reserved
// bottom of the thread's own stack (Windows grows it), or the bottom of the committed memory around it on a stack the
// game manages itself (its guard page is under that). Must stay small and must not log: it runs on those stacks.
bool GhStackLow(GhStackSlot& s)
{
    using namespace ghc;
    ULONG_PTR sp = ULONG_PTR(_AddressOfReturnAddress());
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    ULONG_PTR lo = *reinterpret_cast<ULONG_PTR*>(reinterpret_cast<char*>(tib) + 0x1478), hi = ULONG_PTR(tib->StackBase);
    bool own = sp >= lo && sp < hi;
    if (!own) {
        lo = 0;
        for (auto& r : t_gameStack)
            if (sp >= r[0] && sp < r[1]) lo = r[0];
        if (!lo) {
            MEMORY_BASIC_INFORMATION m{};
            auto& r = t_gameStack[t_gameStackNext++ & 3];
            if (VirtualQuery(reinterpret_cast<void*>(sp), &m, sizeof(m)) && m.State == MEM_COMMIT) {
                r[0] = ULONG_PTR(m.BaseAddress);
                r[1] = r[0] + m.RegionSize;
            } else {
                r[0] = sp;   // unknown: no room
                r[1] = sp + 1;
            }
            lo = r[0];
        }
    }
    size_t room = sp - lo;
    if (!s.listed || room < s.minRoom) {
        s.minRoom = room;
        s.foreignAtMin = !own;
        if (!s.listed && InterlockedExchange(&s.listed, 1) == 0) {
            GhStackSlot* head;
            do {
                head = g_slots;
                s.next = head;
            } while (InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&g_slots), &s, head) != head);
        }
    }
    if (room >= s.need) return false;
    InterlockedIncrement(&s.low);
    return true;
}

// self: our DLL; log: the mod's open log; tag: "gh6vr 1.0.4"; ini: the mod's ini (the crash_test switch)
void GhCrashInstall(HMODULE self, FILE* log, const char* tag, const wchar_t* ini)
{
    using namespace ghc;
    g_self = self;
    g_tag = tag;
    if (log) g_file = HANDLE(_get_osfhandle(_fileno(log)));
    if (g_file == INVALID_HANDLE_VALUE) g_file = nullptr;
    g_go = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_thread = CreateThread(nullptr, 256 * 1024, Writer, nullptr, STACK_SIZE_PARAM_IS_A_RESERVATION, &g_threadId);
    if (!g_go || !g_done || !g_thread) return;
    g_prev = SetUnhandledExceptionFilter(Filter);
    if (GetPrivateProfileIntW(L"debug", L"crash_first_chance", 1, ini)) AddVectoredExceptionHandler(1, FirstChance);
    g_test = GetPrivateProfileIntW(L"debug", L"crash_test", 0, ini);
    g_testDelay = GetPrivateProfileIntW(L"debug", L"crash_test_delay", 20, ini);
    char m[MAX_PATH];
    Log("crash log: ready%s%s%s", g_prev ? " (in front of " : "", g_prev ? ModuleOf(g_prev, m) : "", g_prev ? ")" : "");
    if (g_test) {
        Log("crash log: crash_test=%d in the ini: the game will crash ON PURPOSE in %d s", g_test, g_testDelay);
        CloseHandle(CreateThread(nullptr, 0, TestThread, nullptr, 0, nullptr));
    }
}

// The game closing (2026-12-04: FH6 closed by itself minutes after stress tests, with nothing logged and no crash record).
// Called from DllMain's process detach: the exiting thread's own call stack says who called for the exit. A process that
// is killed outright (TerminateProcess - another program, or an anti-tamper) never gets here: then no line at all.
// Written straight to the log's handle (other threads are gone and may have held the log's lock).
void GhExitNote(bool processEnding)
{
    using namespace ghc;
    if (!g_file) return;
    GhLogFlushNow();   // (the log's buffered lines first - ghlog.inc)
    char line[1600];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int n = sprintf_s(line, "%02d:%02d:%02d.%03d game closing (%s), thread %lu - its stack:", t.wHour, t.wMinute, t.wSecond,
                      t.wMilliseconds, processEnding ? "process exit" : "our DLL unloaded", GetCurrentThreadId());
    void* fr[28] = {};
    USHORT nf = CaptureStackBackTrace(1, 28, fr, nullptr);
    for (USHORT i = 0; i < nf && n < int(sizeof(line)) - 80; i++) {
        char m[MAX_PATH];
        n += sprintf_s(line + n, sizeof(line) - n, " %s", ModuleOf(fr[i], m));
    }
    n += sprintf_s(line + n, sizeof(line) - n, "\r\n");
    DWORD w;
    WriteFile(g_file, line, DWORD(n), &w, nullptr);
    FlushFileBuffers(g_file);
}
