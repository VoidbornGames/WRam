// End-to-end data verification against the running driver.
//   wramtest raw SECONDS       random I/O straight to the WRam disk (which must be blank)
//   wramtest swap MB SECONDS   commit MB of memory, keep rewriting and checking all of it
#include "../tools/wramlib.h"
#include "recorder.h"
#include <atomic>
#include <memory>
#include <thread>

static std::atomic<uint64_t> g_checked{0};

static uint64_t rng(uint64_t &s)
{
    uint64_t x = s += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

// Contents depend on the page and its generation, so stale, misplaced and
// damaged pages all show up. Generation 0 is a page of zeros.
static void fill(uint64_t *p, uint64_t page, uint32_t gen)
{
    if (!gen) { memset(p, 0, 4096); return; }
    uint64_t s = page * 0x100000001B3ull + gen, kind = rng(s) % 8;
    for (int i = 0; i < 512; i++) {
        if (kind == 0) p[i] = rng(s);                                   // incompressible
        else if (kind < 5) p[i] = i % 4 ? 0x7FF700000000ull + (page << 4) : rng(s); // pointers and values
        else p[i] = (i & 31) == 0 ? rng(s) & 0xFFFF : 0;                // mostly zeros
    }
    p[0] = page;
    p[511] = gen;
}

static void check(const uint64_t *got, uint64_t page, uint32_t gen, const char *where)
{
    alignas(8) uint64_t want[512];
    fill(want, page, gen);
    if (!memcmp(got, want, 4096)) { g_checked++; return; }
    int i = 0;
    while (got[i] == want[i]) i++;
    printf("DATA CORRUPTION (%s): page %llu gen %u word %d: got %016llx want %016llx\n", where, page, gen, i, got[i], want[i]);
    fflush(stdout);
    ExitProcess(99);
}

static void raw_worker(Disk d, uint64_t first, uint64_t count, ULONGLONG until, uint64_t seed)
{
    Handle h = open_disk(d, FILE_FLAG_NO_BUFFERING);
    if (!h) die(GetLastError(), L"cannot open the disk");
    std::vector<uint32_t> gen(count);
    auto *buf = (uint8_t *)VirtualAlloc(nullptr, 1 << 20, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    uint32_t next = 1;
    auto io = [&](bool write, uint64_t page, uint32_t n) {
        OVERLAPPED ov = {};
        uint64_t off = page * 4096;
        ov.Offset = (DWORD)off;
        ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        BOOL ok = write ? WriteFile(h, buf, n * 4096, &got, &ov) : ReadFile(h, buf, n * 4096, &got, &ov);
        if (!ok || got != n * 4096) die(GetLastError(), L"%ls of %u pages at %llu", write ? L"write" : L"read", n, page);
    };
    while (GetTickCount64() < until) {
        uint32_t n = 1 + (uint32_t)(rng(seed) % (rng(seed) % 4 ? 16 : 256));
        uint64_t at = rng(seed) % (count - n), op = rng(seed) % 20;
        if (op < 9) {
            for (uint32_t i = 0; i < n; i++) { gen[at + i] = next++; fill((uint64_t *)(buf + i * 4096), first + at + i, gen[at + i]); }
            io(true, first + at, n);
        } else if (op < 19) {
            io(false, first + at, n);
            for (uint32_t i = 0; i < n; i++) check((uint64_t *)(buf + i * 4096), first + at + i, gen[at + i], "raw");
        } else {
            struct { DEVICE_MANAGE_DATA_SET_ATTRIBUTES a; DEVICE_DATA_SET_RANGE r; } t = {};
            t.a.Size = sizeof(t.a);
            t.a.Action = DeviceDsmAction_Trim;
            t.a.DataSetRangesOffset = offsetof(decltype(t), r);
            t.a.DataSetRangesLength = sizeof(t.r);
            t.r.StartingOffset = (LONGLONG)((first + at) * 4096);
            t.r.LengthInBytes = n * 4096ull;
            DWORD got;
            if (!DeviceIoControl(h, IOCTL_STORAGE_MANAGE_DATA_SET_ATTRIBUTES, &t, sizeof(t), nullptr, 0, &got, nullptr))
                die(GetLastError(), L"trim");
            for (uint32_t i = 0; i < n; i++) gen[at + i] = 0;
        }
    }
    // Check everything once more, then leave the disk blank.
    for (uint64_t p = 0; p < count; p += 256) {
        uint32_t n = (uint32_t)(count - p < 256 ? count - p : 256);
        io(false, first + p, n);
        for (uint32_t i = 0; i < n; i++) check((uint64_t *)(buf + i * 4096), first + p + i, gen[p + i], "raw final");
        memset(buf, 0, n * 4096);
        io(true, first + p, n);
    }
}

static int raw(int seconds)
{
    Disk d;
    if (!find_disk(d)) die(0, L"no WRam disk");
    if (!find_volume(d).empty()) die(0, L"the WRam disk has a volume on it; refusing to overwrite it");
    unsigned n = 8;
    uint64_t pages = d.bytes / 4096, each = pages / n;
    std::vector<std::thread> t;
    for (unsigned i = 0; i < n; i++)
        t.emplace_back(raw_worker, d, i * each, i == n - 1 ? pages - i * each : each, GetTickCount64() + seconds * 1000ull, i + 1);
    for (auto &x : t) x.join();
    printf("raw: %llu pages verified, no corruption\n", g_checked.load());
    print_status();
    return 0;
}

static int swap_test(uint64_t mb, int seconds, const char *dump_path)
{
    start_recorder(dump_path);
    Progress *progress = open_progress();
    uint64_t pages = mb * 256;
    auto *mem = (uint64_t *)VirtualAlloc(nullptr, pages * 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) die(GetLastError(), L"cannot commit %llu MB", mb);
    MEMORYSTATUSEX m = {sizeof(m)};
    GlobalMemoryStatusEx(&m);
    printf("swap: committed %llu MB on a machine with %llu MB of RAM\n", mb, m.ullTotalPhys >> 20);
    fflush(stdout);
    std::vector<uint32_t> gen(pages);
    unsigned n = std::thread::hardware_concurrency();
    uint64_t each = pages / n;
    std::atomic<ULONGLONG> until{0};
    std::atomic<unsigned> filled{0};
    // Shows whether the machine is slow or stuck, and where.
    static std::atomic<uint64_t> written{0};
    std::thread([=] {
        for (;;) {
            bool filling = written < pages;
            Sleep(filling ? 5000 : 30000);
            MEMORYSTATUSEX now = {sizeof(now)};
            GlobalMemoryStatusEx(&now);
            printf("--- %llu of %llu MB filled, %llu checks, %llu MB RAM free\n", written.load() / 256, mb, g_checked.load(), now.ullAvailPhys >> 20);
            print_status();
        }
    }).detach();
    std::vector<std::thread> t;
    for (unsigned w = 0; w < n; w++)
        t.emplace_back([&, w] {
            uint64_t first = w * each, count = w == n - 1 ? pages - first : each, s = w + 77;
            for (uint64_t i = first; i < first + count; i++) { gen[i] = 1; fill(mem + i * 512, i, 1); written++; InterlockedIncrement64(&progress->pages); }
            if (++filled == n) { until = GetTickCount64() + seconds * 1000ull; printf("swap: filled\n"); print_status(); }
            while (!until) Sleep(10);
            while (GetTickCount64() < until) { // random runs: verify, and rewrite a third
                uint64_t at = first + rng(s) % count;
                for (uint64_t i = at; i < at + 64 && i < first + count; i++) {
                    check(mem + i * 512, i, gen[i], "swap");
                    InterlockedIncrement64(&progress->pages);
                    if (rng(s) % 3 == 0) fill(mem + i * 512, i, ++gen[i]);
                }
            }
            for (uint64_t i = first; i < first + count; i++) { check(mem + i * 512, i, gen[i], "swap final"); InterlockedIncrement64(&progress->pages); }
        });
    for (auto &x : t) x.join();
    printf("swap: %llu page checks, no corruption\n", g_checked.load());
    print_status();
    return 0;
}

// Adds an ordinary pagefile next to the existing one, for a run without WRam.
static int add_pagefile(uint64_t mb)
{
    auto files = page_files();
    if (files.empty() || files[0].name.size() < 7) die(0, L"no pagefile to copy the drive from");
    std::wstring path = files[0].name.substr(0, 6) + L"\\wramtest-pagefile.sys";

    HANDLE t;
    TOKEN_PRIVILEGES tp = {1, {{{0}, SE_PRIVILEGE_ENABLED}}};
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &t) ||
        !LookupPrivilegeValueW(nullptr, L"SeCreatePagefilePrivilege", &tp.Privileges[0].Luid) ||
        !AdjustTokenPrivileges(t, FALSE, &tp, 0, nullptr, nullptr)) die(GetLastError(), L"privilege");
    CloseHandle(t);

    typedef NTSTATUS(NTAPI * Create)(UNICODE_STRING *, LARGE_INTEGER *, LARGE_INTEGER *, ULONG);
    auto fn = (Create)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreatePagingFile");
    if (!fn) die(0, L"NtCreatePagingFile not found");
    UNICODE_STRING us;
    RtlInitUnicodeString(&us, path.c_str());
    LARGE_INTEGER size, max;
    size.QuadPart = (LONGLONG)(mb << 20);
    max = size;
    NTSTATUS st = fn(&us, &size, &max, 0);
    if (st < 0) die(RtlNtStatusToDosError(st), L"cannot create %ls", path.c_str());
    print_status();
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "pagefile")) return add_pagefile(strtoull(argv[2], nullptr, 10));
    if (argc == 3 && !strcmp(argv[1], "raw")) return raw(atoi(argv[2]));
    if (argc >= 4 && !strcmp(argv[1], "swap")) return swap_test(strtoull(argv[2], nullptr, 10), atoi(argv[3]), argc > 4 ? argv[4] : nullptr);
    if (argc >= 3 && !strcmp(argv[1], "recorder")) return recorder(strtoul(argv[2], nullptr, 10), argc > 3 ? argv[3] : nullptr);
    printf("usage: wramtest raw SECONDS | swap MB SECONDS\n");
    return 2;
}
