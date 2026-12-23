// Flight recorder for swap tests: finds out what a stalled machine waits for.
//
// Runs as a separate process whose memory is locked and whose buffers are
// allocated up front, so that it can keep working when nothing else can get a
// page. If the test stops making progress it records the state of every kernel
// thread, takes a live kernel dump, and ends the test so the machine recovers.
#include "../tools/wramlib.h"
#include "recorder.h"
#include <cstdarg>

static const int STALL_SECONDS = 60;

struct Sample {
    uint32_t t, progress_k, avail, free, modified, modified_pf, commit, nonpaged, faults, page_reads, page_writes;
    uint32_t wram_mb, wram_disk_mb, wram_nomem, wram_writes, wram_reads, wram_age;
};

struct Thread { // SYSTEM_THREAD_INFORMATION, x64
    int64_t kernel, user, create;
    uint32_t wait_time, pad;
    void *start;
    uint64_t pid, tid;
    int32_t priority, base;
    uint32_t switches, state, reason, pad2;
};
struct Seen { uint64_t tid; int64_t cpu; uint32_t switches; };

// Milliseconds the machine has been awake. Time spent hibernating is not a stall.
static ULONGLONG awake_ms()
{
    ULONGLONG t = 0;
    QueryUnbiasedInterruptTime(&t);
    return t / 10000;
}

static char *g_text;
static size_t g_len;
static const size_t TEXT_MAX = 2 << 20;
static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(g_text + g_len, TEXT_MAX - g_len, fmt, ap);
    va_end(ap);
    if (n > 0) g_len = std::min(g_len + (size_t)n, TEXT_MAX - 1);
}

static void *locked(size_t n)
{
    void *p = VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!p || !VirtualLock(p, n)) die(GetLastError(), L"recorder: cannot lock %zu bytes", n);
    return p;
}

static void privilege(const wchar_t *name)
{
    HANDLE t;
    TOKEN_PRIVILEGES tp = {1, {{{0}, SE_PRIVILEGE_ENABLED}}};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t)) return;
    if (LookupPrivilegeValueW(nullptr, name, &tp.Privileges[0].Luid)) AdjustTokenPrivileges(t, FALSE, &tp, 0, nullptr, nullptr);
    CloseHandle(t);
}

Progress *open_progress()
{
    HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Progress), L"Local\\wramtest");
    auto *p = h ? (Progress *)MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Progress)) : nullptr;
    if (!p || !VirtualLock(p, sizeof(Progress))) die(GetLastError(), L"cannot share progress");
    return p;
}

// ---- asking the driver, on a thread of its own because the question may hang

static WrStats g_wram;
static volatile ULONGLONG g_wram_at;
static DWORD WINAPI ask_driver(void *)
{
    Disk d;
    if (!find_disk(d)) return 0;
    for (;;) {
        WrStats st;
        if (read_stats(d, st)) { g_wram = st; g_wram_at = awake_ms(); }
        Sleep(1000);
    }
}

// ---- kernel threads --------------------------------------------------------

struct Module { void *section, *mapped, *base; uint32_t size, flags; uint16_t order, init, load, name; char path[256]; };
struct Modules { uint32_t count, pad; Module m[1]; };
static Modules *g_modules;

static void where(void *addr, char *buf, size_t n)
{
    for (uint32_t i = 0; g_modules && i < g_modules->count; i++) {
        auto &m = g_modules->m[i];
        if (addr >= m.base && addr < (uint8_t *)m.base + m.size) {
            snprintf(buf, n, "%s+0x%llx", m.path + m.name, (unsigned long long)((uint8_t *)addr - (uint8_t *)m.base));
            return;
        }
    }
    snprintf(buf, n, "%p", addr);
}

static const char *reason_name(uint32_t r)
{
    static const char *n[] = {"Executive", "FreePage", "PageIn", "PoolAllocation", "DelayExecution", "Suspended", "UserRequest",
        "WrExecutive", "WrFreePage", "WrPageIn", "WrPoolAllocation", "WrDelayExecution", "WrSuspended", "WrUserRequest", "WrEventPair",
        "WrQueue", "WrLpcReceive", "WrLpcReply", "WrVirtualMemory", "WrPageOut", "WrRendezvous", "WrKeyedEvent", "WrTerminated",
        "WrProcessInSwap", "WrCpuRateControl", "WrCalloutStack", "WrKernel", "WrResource", "WrPushLock", "WrMutex", "WrQuantumEnd",
        "WrDispatchInt", "WrPreempted", "WrYieldExecution", "WrFastMutex", "WrGuardedMutex", "WrRundown", "WrAlertByThreadId",
        "WrDeferredPreempt", "WrPhysicalFault", "WrIoRing", "WrMdlCache"};
    return r < sizeof(n) / sizeof(n[0]) ? n[r] : "?";
}

// Lists the threads that matter: everything running or ready, everything waiting
// for memory, and all of the kernel's own threads that are not simply idle.
static void threads(uint8_t *buf, ULONG size, Seen *seen, size_t &count, size_t max, bool print)
{
    NTSTATUS st = NtQuerySystemInformation(SystemProcessInformation, buf, size, nullptr);
    if (st < 0) { out("thread query failed: 0x%08lx\n", st); return; }
    size_t before = count, now = 0;
    static Seen *fresh = (Seen *)locked(max * sizeof(Seen));
    for (auto *p = (SYSTEM_PROCESS_INFORMATION *)buf;; p = (SYSTEM_PROCESS_INFORMATION *)((uint8_t *)p + p->NextEntryOffset)) {
        auto *t = (Thread *)((uint8_t *)p + 0x100);
        uint64_t pid = (uint64_t)p->UniqueProcessId;
        for (ULONG i = 0; pid && i < p->NumberOfThreads; i++) {
            const Seen *old = nullptr;
            for (size_t k = 0; k < before; k++) if (seen[k].tid == t[i].tid) { old = &seen[k]; break; }
            int64_t cpu = t[i].kernel + t[i].user, used = old ? (cpu - old->cpu) / 10000 : 0;
            uint32_t sw = old ? t[i].switches - old->switches : 0, r = t[i].reason;
            bool waiting = t[i].state == 5;
            bool memory = waiting && (r == 1 || r == 2 || r == 3 || r == 8 || r == 9 || r == 10 || r == 18 || r == 19 || r == 39);
            bool blocked = waiting && (r == 27 || r == 28 || r == 29 || r == 34 || r == 35);
            if (print && (!waiting || memory || blocked || used > 20 || (pid == 4 && sw > 0))) {
                char at[300];
                where(t[i].start, at, sizeof(at));
                out("  %-18.*ls pid %-5llu tid %-5llu prio %-2d %-9s %-16s cpu +%lld ms, switches +%u, %s\n",
                    p->ImageName.Length / 2, p->ImageName.Buffer ? p->ImageName.Buffer : L"", pid, t[i].tid, t[i].priority,
                    t[i].state == 2 ? "RUNNING" : waiting ? "waiting" : t[i].state == 1 ? "ready" : "other",
                    waiting ? reason_name(r) : "", used, sw, pid == 4 ? at : "");
            }
            if (now < max) fresh[now++] = {t[i].tid, cpu, t[i].switches};
        }
        if (!p->NextEntryOffset) break;
    }
    memcpy(seen, fresh, now * sizeof(Seen));
    count = now;
}

// ---- live kernel dump --------------------------------------------------------

struct DumpJob { HANDLE file; volatile LONG done; NTSTATUS status; };
static DWORD WINAPI take_dump(void *arg)
{
    auto *j = (DumpJob *)arg;
    struct { ULONG version, code; ULONG_PTR p[4]; HANDLE file, cancel; ULONG flags, pages; } c = {};
    c.version = 1;
    c.code = 0x161; // LIVE_SYSTEM_DUMP
    c.file = j->file;
    typedef NTSTATUS(NTAPI * Fn)(ULONG, void *, ULONG, void *, ULONG, ULONG *);
    auto fn = (Fn)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSystemDebugControl");
    j->status = fn ? fn(37, &c, sizeof(c), nullptr, 0, nullptr) : (NTSTATUS)0xC0000139;
    j->done = 1;
    return 0;
}

// ---- main loop -----------------------------------------------------------------

int recorder(DWORD pid, const char *dump_path)
{
    SetPriorityClass(GetCurrentProcess(), REALTIME_PRIORITY_CLASS);
    privilege(L"SeDebugPrivilege");
    privilege(L"SeProfileSingleProcessPrivilege");
    privilege(L"SeIncreaseWorkingSetPrivilege");
    if (!SetProcessWorkingSetSizeEx(GetCurrentProcess(), 96 << 20, 192 << 20, QUOTA_LIMITS_HARDWS_MIN_ENABLE))
        die(GetLastError(), L"recorder: working set");

    const int MAX = 1200;
    const size_t THREADS = 16384;
    const ULONG BUF = 8 << 20;
    auto *s = (Sample *)locked(MAX * sizeof(Sample));
    auto *buf = (uint8_t *)locked(BUF);
    auto *seen = (Seen *)locked(THREADS * sizeof(Seen));
    g_text = (char *)locked(TEXT_MAX);
    g_modules = (Modules *)locked(1 << 20);
    if (NtQuerySystemInformation((SYSTEM_INFORMATION_CLASS)11, g_modules, 1 << 20, nullptr) < 0) g_modules->count = 0;
    Progress *pr = open_progress();
    Handle test(OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid));
    if (!test) die(GetLastError(), L"recorder: cannot open the test");
    static DumpJob job;
    Handle dump;
    if (dump_path) {
        dump = Handle(CreateFileA(dump_path, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr));
        job.file = dump;
    }
    CloseHandle(CreateThread(nullptr, 0, ask_driver, nullptr, 0, nullptr));

    // Rehearse, so that every code path is already in memory when it counts.
    size_t count = 0;
    threads(buf, BUF, seen, count, THREADS, true);
    g_len = 0;
    pr->recorder_ready = 1;

    ULONGLONG t0 = awake_ms(), moved = t0;
    LONG64 last = -1;
    int n = 0;
    bool stalled = false;
    while (WaitForSingleObject(test, 1000) == WAIT_TIMEOUT) {
        ULONGLONG now = awake_ms();
        uint32_t perf[256] = {};
        uint64_t list[32] = {};
        NtQuerySystemInformation((SYSTEM_INFORMATION_CLASS)2, perf, sizeof(perf), nullptr);
        NtQuerySystemInformation((SYSTEM_INFORMATION_CLASS)80, list, 22 * 8, nullptr);
        LONG64 p = pr->pages;
        if (p != last) { last = p; moved = now; }
        Sample &x = s[n < MAX ? n++ : MAX - 1];
        x = {(uint32_t)((now - t0) / 1000), (uint32_t)(p / 1000), perf[11] / 256, (uint32_t)((list[0] + list[1]) / 256),
             (uint32_t)(list[2] / 256), (uint32_t)(list[21] / 256), perf[12] / 256, perf[29] / 256, perf[15], perf[20], perf[24],
             (uint32_t)(g_wram.mem_bytes >> 20), (uint32_t)(g_wram.pages_disk / 256), (uint32_t)g_wram.err_nomem,
             (uint32_t)(g_wram.writes + g_wram.disk_writes), (uint32_t)(g_wram.reads + g_wram.disk_reads),
             g_wram_at ? (uint32_t)((now - g_wram_at) / 1000) : 9999};
        if (now - moved < STALL_SECONDS * 1000ull) continue;

        stalled = true;
        threads(buf, BUF, seen, count, THREADS, false);
        Sleep(5000);
        out("=== kernel threads during the stall (activity over 5 s)\n");
        threads(buf, BUF, seen, count, THREADS, true);
        if (dump) {
            CloseHandle(CreateThread(nullptr, 0, take_dump, &job, 0, nullptr));
            for (int i = 0; i < 180 && !job.done; i++) Sleep(1000);
        }
        TerminateProcess(test, 98);
        break;
    }
    ULONGLONG killed = awake_ms();
    WaitForSingleObject(test, 120000);
    if (!stalled) { printf("recorder: no stall in %d s\n", n); return 0; }

    printf("RECORDER: no progress for %d s; test ended, machine back after %llu s\n", STALL_SECONDS, (awake_ms() - killed) / 1000);
    if (dump) printf("live dump: %s, status 0x%08lx\n", job.done ? "finished" : "still running", job.done ? job.status : 0);
    fwrite(g_text, 1, g_len, stdout);
    printf("=== timeline, MB unless noted (every second near the stall)\n"
           " sec  Kpages  avail   free   modif modifPF  commit nonpgd | faults  pgReads pgWrites | wramRAM wramSSD noRAM    writes     reads age(s)\n");
    int stop = 0;
    for (int i = 0; i < n; i++) if (i && s[i].progress_k != s[i - 1].progress_k) stop = i;
    for (int i = 0; i < n; i++) {
        if (i % 5 && (i < stop - 15 || i > stop + 15)) continue;
        const Sample &x = s[i], &y = s[i ? i - 1 : 0];
        printf("%4u %7u %6u %6u %7u %7u %7u %6u | %6u %8u %8u | %7u %7u %5u %9u %9u %u\n", x.t, x.progress_k, x.avail, x.free, x.modified,
               x.modified_pf, x.commit, x.nonpaged, x.faults - y.faults, x.page_reads - y.page_reads, x.page_writes - y.page_writes,
               x.wram_mb, x.wram_disk_mb, x.wram_nomem, x.wram_writes, x.wram_reads, x.wram_age);
    }
    fflush(stdout);
    return 0;
}

void start_recorder(const char *dump_path)
{
    Progress *p = open_progress();
    p->recorder_ready = 0;
    char self[MAX_PATH], cmd[2 * MAX_PATH + 64];
    GetModuleFileNameA(nullptr, self, MAX_PATH);
    snprintf(cmd, sizeof(cmd), "\"%s\" recorder %lu %s", self, GetCurrentProcessId(), dump_path ? dump_path : "");
    STARTUPINFOA si = {sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(si.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessA(nullptr, cmd, nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi)) die(GetLastError(), L"cannot start the recorder");
    CloseHandle(pi.hThread);
    while (!p->recorder_ready && WaitForSingleObject(pi.hProcess, 50) == WAIT_TIMEOUT) {}
    if (!p->recorder_ready) die(0, L"the recorder ended early");
    CloseHandle(pi.hProcess);
}
