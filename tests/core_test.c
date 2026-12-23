/* User-mode tests for the store. Includes the implementation directly so the
 * fault-injection tests can damage its internals. */
#include "../core/wram_core.c"
#include <setjmp.h>
#include <stdio.h>

__declspec(thread) uint32_t g_wp_cpu;
static volatile LONG64 g_live;      /* outstanding allocations */
static volatile LONG g_fail_allocs; /* 1: every allocation fails */
static volatile LONG g_expect_fatal, g_fatals;
static jmp_buf *g_jmp;

void *WpAlloc(size_t n)
{
    void *p = g_fail_allocs ? NULL : calloc(1, n);
    if (p) InterlockedIncrement64(&g_live);
    return p;
}
void WpFree(void *p) { if (p) { InterlockedDecrement64(&g_live); free(p); } }
uint32_t WpMaxCpus(void) { return 16; }
void WpFatal(uint64_t why, uint64_t a, uint64_t b)
{
    if (g_expect_fatal) { g_fatals++; longjmp(*g_jmp, 1); }
    printf("FATAL %llu %llx %llx\n", why, a, b);
    exit(3);
}

#define CHECK(x) do { if (!(x)) { printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

static uint64_t rng(uint64_t *s) { *s += 0x9E3779B97F4A7C15ull; return mix(*s); }

/* Reproducible page contents covering every storage kind. */
static void fill(uint8_t *p, uint64_t seed)
{
    uint64_t r = seed;
    uint32_t i, kind = (uint32_t)(rng(&r) % 8);
    switch (kind) {
    case 0: memset(p, 0, WR_PAGE); break;
    case 1: { uint32_t v = (uint32_t)rng(&r); for (i = 0; i < WR_PAGE; i += 4) memcpy(p + i, &v, 4); break; }
    case 2: for (i = 0; i < WR_PAGE; i += 8) { uint64_t v = rng(&r); memcpy(p + i, &v, 8); } break;
    case 3: /* one byte away from a same-filled page */
        memset(p, (int)rng(&r), WR_PAGE); p[rng(&r) % WR_PAGE] ^= 1; break;
    case 4: /* pointer-like */
        for (i = 0; i < WR_PAGE; i += 8) { uint64_t v = 0x7FF600000000ull + (rng(&r) & 0xFFFF0); memcpy(p + i, &v, 8); } break;
    case 5: /* text-like */
        for (i = 0; i < WR_PAGE; i++) p[i] = "etaoin shrdlu\n"[rng(&r) % 14]; break;
    case 6: /* half random, half zero */
        memset(p, 0, WR_PAGE); for (i = 0; i < WR_PAGE / 2; i++) p[i] = (uint8_t)rng(&r); break;
    default: /* runs of random length */
        for (i = 0; i < WR_PAGE;) { uint32_t n = 1 + (uint32_t)(rng(&r) % 700); uint8_t b = (uint8_t)rng(&r);
            while (n-- && i < WR_PAGE) p[i++] = b; } break;
    }
}

static void test_hash(void)
{
    /* Published XXH64 vectors. */
    CHECK(WzHash64("", 0, 0) == 0xEF46DB3751D8E999ull);
    CHECK(WzHash64("a", 1, 0) == 0xD24EC4F1A98C6E5Bull);
    CHECK(WzHash64("abc", 3, 0) == 0x44BC2CF5AD770999ull);
}

static void test_codec(int rounds)
{
    /* Heap blocks of the exact size, so ASan sees a one-byte overrun. */
    uint8_t *src = malloc(WR_PAGE), *out = malloc(WR_PAGE);
    uint16_t *hash = malloc(WZ_HASH_SIZE * 2);
    uint64_t r = 1;
    int k;
    for (k = 0; k < rounds; k++) {
        uint32_t cap = 1 + (uint32_t)(rng(&r) % 4400), len, i;
        uint8_t *enc = malloc(cap);
        fill(src, rng(&r));
        len = WzCompress(src, WR_PAGE, enc, cap, hash);
        CHECK(len <= cap);
        if (len) {
            uint8_t *tight = malloc(len);
            memcpy(tight, enc, len);
            CHECK(WzDecompress(tight, len, out, WR_PAGE) && !memcmp(src, out, WR_PAGE));
            for (i = 0; i < 1 + rng(&r) % 4; i++) tight[rng(&r) % len] ^= (uint8_t)(1u << (rng(&r) % 8));
            WzDecompress(tight, len, out, WR_PAGE); /* must stay in bounds */
            free(tight);
        }
        {   /* pure garbage */
            uint32_t n = (uint32_t)(rng(&r) % 300);
            uint8_t *g = malloc(n ? n : 1);
            for (i = 0; i < n; i++) g[i] = (uint8_t)rng(&r);
            WzDecompress(g, n, out, WR_PAGE);
            free(g);
        }
        free(enc);
    }
    free(src); free(out); free(hash);
}

/* Random operations against a model that remembers each page's seed. */
static void test_model(int ops)
{
    enum { N = 3000 };
    static uint64_t model[N]; /* 0 = never written or discarded */
    uint8_t a[WR_PAGE], b[WR_PAGE];
    uint64_t r = 2, i;
    WrStore *s;
    WrStats st;
    int k;
    CHECK(WrCreate(&s, N, 64ull << 20, 1 << 20) == WR_OK);
    memset(model, 0, sizeof(model));
    for (k = 0; k < ops; k++) {
        uint64_t p = rng(&r) % N, op = rng(&r) % 16;
        if (op < 8) { model[p] = rng(&r) | 1; fill(a, model[p]); CHECK(WrWrite(s, p, a) == WR_OK); }
        else if (op < 15) {
            if (model[p]) fill(a, model[p]); else memset(a, 0, WR_PAGE);
            CHECK(WrRead(s, p, b) == WR_OK && !memcmp(a, b, WR_PAGE));
        } else {
            uint64_t n = 1 + rng(&r) % 40;
            if (n > N - p) n = N - p;
            CHECK(WrDiscard(s, p, n) == WR_OK);
            for (i = 0; i < n; i++) model[p + i] = 0;
        }
    }
    for (i = 0; i < N; i++) {
        if (model[i]) fill(a, model[i]); else memset(a, 0, WR_PAGE);
        CHECK(WrRead(s, i, b) == WR_OK && !memcmp(a, b, WR_PAGE));
    }
    CHECK(WrWrite(s, N, a) == WR_ERANGE && WrRead(s, N, a) == WR_ERANGE);
    CHECK(WrDiscard(s, N - 1, 2) == WR_ERANGE && WrDiscard(s, 1, ~0ull) == WR_ERANGE);
    CHECK(WrDiscard(s, 0, N) == WR_OK);
    WrGetStats(s, &st);
    CHECK(st.pages_compressed == 0 && st.pages_raw == 0 && st.pages_same == 0 && st.payload_bytes == 0);
    CHECK(st.err_corrupt == 0 && st.err_verify == 0 && st.err_nomem == 0);
    CHECK(s->empty_count == s->slab_count); /* nothing leaked */
    WrDestroy(s);
    CHECK(g_live == 0);
}

/* Running out of memory must fail the write and nothing else. */
static void test_exhaustion(void)
{
    enum { N = 4096 };
    static uint64_t model[N];
    uint8_t a[WR_PAGE], b[WR_PAGE];
    uint64_t r = 3, i;
    int pass, refused = 0;
    WrStore *s;
    CHECK(WrCreate(&s, N, 4ull << 20, 1 << 20) == WR_OK);
    memset(model, 0, sizeof(model));
    for (pass = 0; pass < 6; pass++) {
        g_fail_allocs = pass & 1; /* odd passes: the OS refuses everything */
        for (i = 0; i < N; i++) {
            uint64_t seed = rng(&r) | 1;
            WrStatus w;
            fill(a, seed);
            w = WrWrite(s, i, a);
            CHECK(w == WR_OK || w == WR_ENOMEM);
            if (w == WR_OK) model[i] = seed; else refused++;
        }
        for (i = 0; i < N; i++) {
            if (model[i]) fill(a, model[i]); else memset(a, 0, WR_PAGE);
            CHECK(WrRead(s, i, b) == WR_OK && !memcmp(a, b, WR_PAGE));
        }
    }
    g_fail_allocs = 0;
    CHECK(refused > 0);
    CHECK((uint64_t)s->slab_count <= s->slab_max);
    WrDestroy(s);
    g_fail_allocs = 1;
    CHECK(WrCreate(&s, N, 4ull << 20, 1 << 20) == WR_ENOMEM);
    g_fail_allocs = 0;
    CHECK(g_live == 0);
}

/* With an overflow file no write may ever fail, however little RAM there is,
 * and threads may mix RAM and file copies of the same page freely. */
enum { OV_PAGES = 1500 };
static uint8_t (*g_file)[WR_PAGE];
static int file_io(void *ctx, int write, uint64_t page, void *buf)
{
    (void)ctx;
    if (write) memcpy(g_file[page], buf, WR_PAGE); else memcpy(buf, g_file[page], WR_PAGE);
    return 1;
}
static WrStatus put(WrStore *s, uint64_t page, const void *src)
{
    uint8_t buf[WR_PAGE];
    WrStatus r = WrWrite(s, page, src);
    return r == WR_ENOMEM ? WrWriteDisk(s, page, src, buf, file_io, NULL) : r;
}
static WrStatus get(WrStore *s, uint64_t page, void *dst)
{
    uint8_t buf[WR_PAGE];
    WrStatus r;
    do {
        r = WrRead(s, page, dst);
        if (r == WR_ONDISK) r = WrReadDisk(s, page, dst, buf, file_io, NULL);
    } while (r == WR_RETRY);
    return r;
}
static DWORD WINAPI overflow_worker(void *arg);
typedef struct { WrStore *s; uint32_t cpu; int ops; } Worker;
static void test_overflow(int ops)
{
    enum { T = 8 };
    Worker w[T];
    HANDLE h[T];
    uint8_t a[WR_PAGE], b[WR_PAGE];
    WrStore *s;
    WrStats st;
    uint64_t i;
    g_file = calloc(OV_PAGES, WR_PAGE);
    CHECK(WrCreate(&s, OV_PAGES, 1 << 20, 256 << 10) == WR_OK); /* room for about a third */
    for (i = 0; i < T; i++) {
        w[i].s = s; w[i].cpu = (uint32_t)i; w[i].ops = ops;
        h[i] = CreateThread(NULL, 0, overflow_worker, &w[i], 0, NULL);
    }
    WaitForMultipleObjects(T, h, TRUE, INFINITE);
    for (i = 0; i < T; i++) CloseHandle(h[i]);
    WrGetStats(s, &st);
    CHECK(st.disk_writes > 0 && st.disk_reads > 0 && st.err_corrupt == 0 && st.err_disk == 0);

    /* Damage in the file is caught like damage in RAM. */
    for (i = 0; LOC_KIND(s->table[i].loc) != KIND_DISK; i++) ;
    g_file[i][123] ^= 4;
    memset(b, 0x5A, WR_PAGE);
    memcpy(a, b, WR_PAGE);
    CHECK(get(s, i, b) == WR_ECORRUPT && !memcmp(a, b, WR_PAGE));

    CHECK(WrDiscard(s, 0, OV_PAGES) == WR_OK);
    WrGetStats(s, &st);
    CHECK(st.pages_disk == 0 && st.payload_bytes == 0 && s->empty_count == s->slab_count);
    WrDestroy(s);
    CHECK(g_live == 0);
    free(g_file);
}

/* Flip bits in stored data and in the page table. Each must be reported as
 * corrupt (or, for an untouched meaning, still return the right bytes). */
static void test_bitflips(int rounds)
{
    enum { N = 256 };
    uint8_t a[WR_PAGE], b[WR_PAGE], sentinel[WR_PAGE];
    uint64_t r = 4, i;
    int k, caught = 0;
    WrStore *s;
    CHECK(WrCreate(&s, N, 16ull << 20, 0) == WR_OK);
    for (i = 0; i < N; i++) { fill(a, i + 1); CHECK(WrWrite(s, i, a) == WR_OK); }
    memset(sentinel, 0x5A, WR_PAGE);
    g_file = calloc(N, WR_PAGE);
    for (k = 0; k < rounds; k++) {
        uint64_t p = rng(&r) % N, loc = s->table[p].loc;
        uint8_t *target, bit = (uint8_t)(1u << (rng(&r) % 8));
        WrStatus w;
        if (k % 2 && LOC_KIND(loc) >= KIND_LZ)
            target = slot_ptr(s->slabs[LOC_SLAB(loc)], LOC_SLOT(loc)) + rng(&r) % LOC_LEN(loc);
        else
            target = (uint8_t *)&s->table[p] + rng(&r) % sizeof(Entry);
        *target ^= bit;
        memcpy(b, sentinel, WR_PAGE);
        w = get(s, p, b); /* a flip can also claim that the page is in the file */
        fill(a, p + 1);
        if (w == WR_OK) CHECK(!memcmp(a, b, WR_PAGE));
        else { CHECK(w == WR_ECORRUPT && !memcmp(b, sentinel, WR_PAGE)); caught++; }
        *target ^= bit;
        CHECK(WrRead(s, p, b) == WR_OK && !memcmp(a, b, WR_PAGE));
    }
    printf("  %d of %d flips refused, the rest decoded to correct data\n", caught, rounds);
    CHECK(caught > rounds * 9 / 10);

    /* Two pages whose references get swapped: right data, wrong page. */
    { Entry t = s->table[10]; s->table[10] = s->table[11]; s->table[11] = t;
      CHECK(WrRead(s, 10, b) == WR_ECORRUPT && WrRead(s, 11, b) == WR_ECORRUPT);
      t = s->table[10]; s->table[10] = s->table[11]; s->table[11] = t; }

    /* Overwriting through a damaged reference must stop, not free a stranger. */
    { jmp_buf j; Entry t;
      uint64_t x = 0, y;
      while (LOC_KIND(s->table[x].loc) < KIND_LZ) x++;
      for (y = x + 1; LOC_KIND(s->table[y].loc) < KIND_LZ; y++) ;
      t = s->table[x]; s->table[x].loc = s->table[y].loc;
      g_jmp = &j; g_expect_fatal = 1;
      if (!setjmp(j)) { WrDiscard(s, x, 1); CHECK(!"fatal expected"); }
      g_expect_fatal = 0;
      CHECK(g_fatals == 1);
      (void)t; }
    WrDestroy(s);
    free(g_file);
}

/* The source page changes while it is written: the result must be one readable
 * page, never an error or an overrun. */
static uint8_t g_moving[WR_PAGE];
static volatile LONG g_stop;
static DWORD WINAPI scribbler(void *arg)
{
    uint64_t r = 9;
    (void)arg;
    while (!g_stop) g_moving[rng(&r) % WR_PAGE] = (uint8_t)rng(&r);
    return 0;
}
static void test_moving_source(int rounds)
{
    uint8_t b[WR_PAGE];
    WrStore *s;
    WrStats st;
    HANDLE t;
    int k;
    CHECK(WrCreate(&s, 1, 1 << 20, 0) == WR_OK);
    t = CreateThread(NULL, 0, scribbler, NULL, 0, NULL);
    for (k = 0; k < rounds; k++) CHECK(WrWrite(s, 0, g_moving) == WR_OK && WrRead(s, 0, b) == WR_OK);
    g_stop = 1;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
    WrGetStats(s, &st);
    CHECK(st.err_verify == 0 && st.err_corrupt == 0);
    WrDestroy(s);
}

/* Threads share slabs, stripes and even pages. Each page's first 8 bytes name
 * the seed of the rest, so any mixture of two writes is caught. */
static void stamp(uint8_t *p, uint64_t seed) { fill(p, seed); memcpy(p, &seed, 8); }
static DWORD WINAPI worker(void *arg)
{
    Worker *w = arg;
    uint64_t r = 100 + w->cpu, seed;
    uint8_t a[WR_PAGE], b[WR_PAGE];
    int k;
    g_wp_cpu = w->cpu;
    for (k = 0; k < w->ops; k++) {
        uint64_t p = rng(&r) % 700, op = rng(&r) % 16;
        if (op < 7) { stamp(a, rng(&r) | 1); CHECK(WrWrite(w->s, p, a) == WR_OK); }
        else if (op < 15) {
            CHECK(WrRead(w->s, p, b) == WR_OK);
            memcpy(&seed, b, 8);
            if (seed) stamp(a, seed); else memset(a, 0, WR_PAGE);
            CHECK(!memcmp(a, b, WR_PAGE));
        } else CHECK(WrDiscard(w->s, p, 1) == WR_OK);
    }
    return 0;
}
static DWORD WINAPI overflow_worker(void *arg)
{
    Worker *w = arg;
    uint64_t r = 900 + w->cpu, seed;
    uint8_t a[WR_PAGE], b[WR_PAGE];
    int k;
    g_wp_cpu = w->cpu;
    for (k = 0; k < w->ops; k++) {
        /* half the traffic on a few pages, to force collisions */
        uint64_t p = rng(&r) % (rng(&r) % 2 ? OV_PAGES : 20), op = rng(&r) % 32;
        if (op < 15) { stamp(a, rng(&r) | 1); CHECK(put(w->s, p, a) == WR_OK); }
        else if (op < 31) {
            CHECK(get(w->s, p, b) == WR_OK);
            memcpy(&seed, b, 8);
            if (seed) stamp(a, seed); else memset(a, 0, WR_PAGE);
            CHECK(!memcmp(a, b, WR_PAGE));
        } else CHECK(WrDiscard(w->s, p, 1) == WR_OK);
    }
    return 0;
}
static void test_threads(int ops)
{
    enum { T = 8 };
    Worker w[T];
    HANDLE h[T];
    WrStore *s;
    WrStats st;
    int i;
    CHECK(WrCreate(&s, 700, 64ull << 20, 1 << 20) == WR_OK);
    for (i = 0; i < T; i++) {
        w[i].s = s; w[i].cpu = (uint32_t)i; w[i].ops = ops;
        h[i] = CreateThread(NULL, 0, worker, &w[i], 0, NULL);
    }
    WaitForMultipleObjects(T, h, TRUE, INFINITE);
    for (i = 0; i < T; i++) CloseHandle(h[i]);
    CHECK(WrDiscard(s, 0, 700) == WR_OK);
    WrGetStats(s, &st);
    CHECK(st.pages_compressed == 0 && st.pages_raw == 0 && st.pages_same == 0 && st.payload_bytes == 0);
    CHECK(st.err_corrupt == 0 && st.err_verify == 0);
    CHECK(s->empty_count == s->slab_count);
    WrDestroy(s);
    CHECK(g_live == 0);
}

static void bench(void)
{
    enum { N = 65536 };
    LARGE_INTEGER f, t0, t1, t2;
    uint8_t *src = malloc(64 * WR_PAGE), b[WR_PAGE];
    WrStore *s;
    WrStats st;
    uint32_t i;
    for (i = 0; i < 64; i++) fill(src + i * WR_PAGE, i * 7919 + 1);
    CHECK(WrCreate(&s, N, 512ull << 20, 0) == WR_OK);
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (i = 0; i < N; i++) CHECK(WrWrite(s, i, src + (i & 63) * WR_PAGE) == WR_OK);
    QueryPerformanceCounter(&t1);
    for (i = 0; i < N; i++) CHECK(WrRead(s, i, b) == WR_OK);
    QueryPerformanceCounter(&t2);
    WrGetStats(s, &st);
    printf("bench (1 thread, synthetic mix): write %.2f us/page, read %.2f us/page, %.2f:1\n",
           (double)(t1.QuadPart - t0.QuadPart) * 1e6 / f.QuadPart / N,
           (double)(t2.QuadPart - t1.QuadPart) * 1e6 / f.QuadPart / N,
           (double)N * WR_PAGE / (double)st.mem_bytes);
    WrDestroy(s);
    free(src);
}

int main(int argc, char **argv)
{
    int scale = argc > 1 ? atoi(argv[1]) : 1;
#define RUN(x) do { printf("%s\n", #x); fflush(stdout); x; } while (0)
    RUN(test_hash());
    RUN(test_codec(20000 * scale));
    RUN(test_model(100000 * scale));
    RUN(test_exhaustion());
    RUN(test_bitflips(20000 * scale));
    RUN(test_moving_source(50000 * scale));
    RUN(test_threads(50000 * scale));
    RUN(test_overflow(50000 * scale));
    RUN(bench());
    printf("all core tests passed\n");
    return 0;
}
