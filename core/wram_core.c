#include "wram_core.h"
#include "wram_codec.h"

/* Memory comes from the OS in 64 KiB slabs. A slab serves one size class
 * (multiples of 64 bytes). It starts with an array naming the page that owns
 * each slot, so a damaged or misdirected reference is caught on use. */
#define SLAB_BYTES 65536u
#define CLASS_STEP 64u
#define CLASSES (WR_PAGE / CLASS_STEP)
#define NIL 0xFFFFFFFFu
#define STRIPES 1024u /* power of two */
#define DISK_STRIPES 64u /* power of two */
#define CACHE_SLABS 16u /* empty slabs kept beyond the reserve, to damp churn */

/* Page location, packed in 64 bits:
 *   63..61 kind | 60..32 slab | 25..16 slot | 12..0 length
 * KIND_SAME keeps the repeated 32-bit value in the low half instead, and
 * KIND_DISK needs nothing more. */
#define KIND_NONE 0ull
#define KIND_SAME 1ull
#define KIND_DISK 2ull
#define KIND_LZ 3ull /* this kind and up own a slot */
#define KIND_RAW 4ull
#define KIND_SHIFT 61
#define LOC_KIND(l) ((l) >> KIND_SHIFT)
#define LOC_SLAB(l) ((uint32_t)((l) >> 32) & 0x1FFFFFFFu)
#define LOC_SLOT(l) ((uint32_t)((l) >> 16) & 0x3FFu)
#define LOC_LEN(l) ((uint32_t)(l) & 0x1FFFu)

/* check = hash(page contents, seeded with the page index) ^ mix(loc), so it
 * covers the data, the page it belongs to and the reference itself. */
typedef struct { uint64_t loc, check; } Entry;

typedef struct {
    uint8_t *base;
    uint32_t id, prev, next;
    uint32_t cls, slots, free, data_off;
    uint64_t used[16]; /* one bit per slot */
} Slab;

typedef struct { WpLock lock; uint32_t partial; uint8_t pad[48]; } Class;
typedef struct { WpLock lock; uint8_t pad[56]; } Stripe;

typedef struct {
    uint8_t page[WR_PAGE];
    uint8_t blob[WR_PAGE];
    uint8_t check[WR_PAGE];
    uint16_t hash[WZ_HASH_SIZE];
} Scratch;

struct WrStore {
    uint64_t pages;
    Entry *table;
    Stripe *stripes;
    Scratch **scratch;
    uint32_t cpus;

    /* Held across file I/O, so that a page's place in the overflow file is never
     * read while it is being rewritten. Taken before any spin lock. */
    WpMutex disk_lock[DISK_STRIPES];

    Class cls[CLASSES];

    WpLock slab_lock; /* guards everything below */
    Slab **slabs;     /* by id */
    uint32_t *ids;    /* stack of unused ids */
    uint32_t *empty;  /* stack of ids of allocated but unused slabs */
    uint32_t id_count, empty_count, slab_count, slab_max, reserve;

    WrStats st;
};

static uint64_t mix(uint64_t x)
{
    x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27; x *= 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

static uint64_t none_check(uint64_t page) { return mix(page + 0x9E3779B97F4A7C15ull); }

static uint32_t *owners(Slab *sl) { return (uint32_t *)sl->base; }
static uint8_t *slot_ptr(Slab *sl, uint32_t slot)
{
    return sl->base + sl->data_off + (size_t)slot * ((sl->cls + 1) * CLASS_STEP);
}

/* ---- slabs ------------------------------------------------------------- */

static Slab *slab_new(WrStore *s)
{
    Slab *sl;
    uint32_t id = NIL;

    WpAcquire(&s->slab_lock);
    if (s->empty_count > s->reserve) {
        sl = s->slabs[s->empty[--s->empty_count]];
        WpRelease(&s->slab_lock);
        return sl;
    }
    if (s->id_count) { id = s->ids[--s->id_count]; s->slab_count++; }
    WpRelease(&s->slab_lock);

    if (id != NIL) {
        sl = (Slab *)WpAlloc(sizeof(*sl));
        if (sl) sl->base = (uint8_t *)WpAlloc(SLAB_BYTES);
        if (sl && sl->base) {
            sl->id = id;
            s->slabs[id] = sl;
            return sl;
        }
        WpFree(sl);
        WpAcquire(&s->slab_lock);
        s->ids[s->id_count++] = id;
        s->slab_count--;
        WpRelease(&s->slab_lock);
    }

    /* At the limit, or the OS is out of memory: this is what the reserve is for. */
    sl = NULL;
    WpAcquire(&s->slab_lock);
    if (s->empty_count) sl = s->slabs[s->empty[--s->empty_count]];
    WpRelease(&s->slab_lock);
    return sl;
}

static void slab_release(WrStore *s, Slab *sl)
{
    WpAcquire(&s->slab_lock);
    if (s->empty_count < s->reserve + CACHE_SLABS) {
        s->empty[s->empty_count++] = sl->id;
        sl = NULL;
    } else {
        s->slabs[sl->id] = NULL;
        s->ids[s->id_count++] = sl->id;
        s->slab_count--;
    }
    WpRelease(&s->slab_lock);
    if (sl) { WpFree(sl->base); WpFree(sl); }
}

static void partial_push(WrStore *s, Class *c, Slab *sl)
{
    sl->prev = NIL;
    sl->next = c->partial;
    if (c->partial != NIL) s->slabs[c->partial]->prev = sl->id;
    c->partial = sl->id;
}

static void partial_remove(WrStore *s, Class *c, Slab *sl)
{
    if (sl->prev != NIL) s->slabs[sl->prev]->next = sl->next; else c->partial = sl->next;
    if (sl->next != NIL) s->slabs[sl->next]->prev = sl->prev;
}

/* Class lock held and sl->free > 0. */
static uint32_t slot_take(Slab *sl, uint32_t owner)
{
    uint32_t i;
    for (i = 0; i < sl->slots; i++) {
        if ((i & 63) == 0 && sl->used[i >> 6] == ~0ull) { i += 63; continue; }
        if (!(sl->used[i >> 6] >> (i & 63) & 1)) {
            sl->used[i >> 6] |= 1ull << (i & 63);
            sl->free--;
            owners(sl)[i] = owner;
            return i;
        }
    }
    WpFatal(1, sl->id, sl->free);
    return 0;
}

static Slab *slot_from_partial(WrStore *s, uint32_t cls, uint32_t owner, uint32_t *slot)
{
    Class *c = &s->cls[cls];
    Slab *sl = NULL;
    WpAcquire(&c->lock);
    if (c->partial != NIL) {
        sl = s->slabs[c->partial];
        *slot = slot_take(sl, owner);
        if (sl->free == 0) partial_remove(s, c, sl);
    }
    WpRelease(&c->lock);
    return sl;
}

static Slab *slot_alloc(WrStore *s, uint32_t len, uint32_t owner, uint32_t *slot)
{
    uint32_t cls = (len + CLASS_STEP - 1) / CLASS_STEP - 1, i;
    Slab *sl = slot_from_partial(s, cls, owner, slot);
    if (sl) return sl;

    sl = slab_new(s);
    if (sl) {
        uint32_t size = (cls + 1) * CLASS_STEP, n = SLAB_BYTES / (size + 4);
        while (((n * 4 + 63) & ~63u) + n * size > SLAB_BYTES) n--;
        sl->cls = cls;
        sl->slots = sl->free = n;
        sl->data_off = (n * 4 + 63) & ~63u;
        memset(sl->used, 0, sizeof(sl->used));
        memset(sl->base, 0, sl->data_off);
        WpAcquire(&s->cls[cls].lock);
        *slot = slot_take(sl, owner);
        partial_push(s, &s->cls[cls], sl);
        WpRelease(&s->cls[cls].lock);
        return sl;
    }

    /* No new slab to be had: a roomier free slot still beats failing. */
    for (i = cls + 1; i < CLASSES; i++)
        if ((sl = slot_from_partial(s, i, owner, slot)) != NULL) return sl;
    return NULL;
}

/* Resolves loc, or returns NULL if it does not name a live slot of this page. */
static Slab *slot_lookup(WrStore *s, uint64_t loc, uint32_t owner)
{
    uint32_t id = LOC_SLAB(loc), slot = LOC_SLOT(loc), len = LOC_LEN(loc);
    Slab *sl = id < s->slab_max ? s->slabs[id] : NULL;
    if (!sl || slot >= sl->slots || len == 0 || len > (sl->cls + 1) * CLASS_STEP) return NULL;
    if (owners(sl)[slot] != owner) return NULL;
    return sl;
}

static void slot_free(WrStore *s, uint64_t loc, uint32_t owner)
{
    Slab *sl = slot_lookup(s, loc, owner);
    uint32_t slot = LOC_SLOT(loc);
    uint64_t bit = 1ull << (slot & 63);
    Class *c;
    int empty;

    /* Freeing the wrong slot would let another page be overwritten. Stop. */
    if (!sl) { WpFatal(2, loc, owner); return; }
    c = &s->cls[sl->cls];
    WpAcquire(&c->lock);
    if (!(sl->used[slot >> 6] & bit)) WpFatal(3, loc, owner);
    sl->used[slot >> 6] &= ~bit;
    owners(sl)[slot] = 0;
    if (sl->free++ == 0) partial_push(s, c, sl);
    empty = sl->free == sl->slots;
    if (empty) partial_remove(s, c, sl);
    WpRelease(&c->lock);
    if (empty) slab_release(s, sl);
}

/* ---- page table -------------------------------------------------------- */

static void account(WrStore *s, uint64_t loc, int64_t sign)
{
    switch (LOC_KIND(loc)) {
    case KIND_SAME: WpAdd(&s->st.pages_same, sign); break;
    case KIND_DISK: WpAdd(&s->st.pages_disk, sign); break;
    case KIND_LZ: WpAdd(&s->st.pages_compressed, sign); WpAdd(&s->st.payload_bytes, sign * LOC_LEN(loc)); break;
    case KIND_RAW: WpAdd(&s->st.pages_raw, sign); WpAdd(&s->st.payload_bytes, sign * LOC_LEN(loc)); break;
    default: break;
    }
}

static void replace(WrStore *s, uint64_t page, uint64_t loc, uint64_t check)
{
    WpLock *l = &s->stripes[page & (STRIPES - 1)].lock;
    uint64_t old;
    WpAcquire(l);
    old = s->table[page].loc;
    s->table[page].loc = loc;
    s->table[page].check = check;
    WpRelease(l);
    /* Readers copy the data out under the stripe lock, so nobody can still be
     * looking at the old slot. */
    account(s, loc, 1);
    account(s, old, -1);
    if (LOC_KIND(old) >= KIND_LZ) slot_free(s, old, (uint32_t)page + 1);
}

/* ---- public API -------------------------------------------------------- */

static WrStatus write_page(WrStore *s, uint64_t page, const void *src, Scratch *sc)
{
    uint32_t owner = (uint32_t)page + 1, len, slot = 0, i, v;
    uint64_t hash, loc, kind;
    Slab *sl;
    uint8_t *p;

    /* The caller's buffer can change under us: Windows lets a page be modified
     * while it is being written out. Everything works on one private snapshot. */
    memcpy(sc->page, src, WR_PAGE);
    hash = WzHash64(sc->page, WR_PAGE, page);

    memcpy(&v, sc->page, 4);
    for (i = 4; i < WR_PAGE && !memcmp(sc->page + i, &v, 4); i += 4) ;
    if (i == WR_PAGE) {
        loc = KIND_SAME << KIND_SHIFT | v;
        replace(s, page, loc, hash ^ mix(loc));
        return WR_OK;
    }

    /* Below one class step of savings, raw storage costs the same. */
    len = WzCompress(sc->page, WR_PAGE, sc->blob, WR_PAGE - CLASS_STEP, sc->hash);
    kind = len ? KIND_LZ : KIND_RAW;
    for (;;) {
        if (kind == KIND_RAW) len = WR_PAGE;
        sl = slot_alloc(s, len, owner, &slot);
        if (!sl) { WpAdd(&s->st.err_nomem, 1); return WR_ENOMEM; }
        p = slot_ptr(sl, slot);
        memcpy(p, kind == KIND_LZ ? sc->blob : sc->page, len);
        loc = kind << KIND_SHIFT | (uint64_t)sl->id << 32 | (uint64_t)slot << 16 | len;

        /* Prove the stored bytes turn back into the page before accepting it. */
        if (kind == KIND_LZ
                ? WzDecompress(p, len, sc->check, WR_PAGE) && !memcmp(sc->check, sc->page, WR_PAGE)
                : !memcmp(p, sc->page, WR_PAGE))
            break;
        WpAdd(&s->st.err_verify, 1);
        slot_free(s, loc, owner);
        if (kind == KIND_RAW) return WR_ECORRUPT;
        kind = KIND_RAW;
    }
    replace(s, page, loc, hash ^ mix(loc));
    return WR_OK;
}

static WrStatus read_page(WrStore *s, uint64_t page, void *dst, Scratch *sc)
{
    WpLock *l = &s->stripes[page & (STRIPES - 1)].lock;
    uint32_t len = 0, i, v;
    int ok = 1;
    Entry e;

    WpAcquire(l);
    e = s->table[page];
    if (LOC_KIND(e.loc) >= KIND_LZ) {
        Slab *sl = slot_lookup(s, e.loc, (uint32_t)page + 1);
        len = LOC_LEN(e.loc);
        if (sl) memcpy(sc->blob, slot_ptr(sl, LOC_SLOT(e.loc)), len); else ok = 0;
    }
    WpRelease(l);
    if (!ok) return WR_ECORRUPT;
    if (LOC_KIND(e.loc) == KIND_DISK) return WR_ONDISK;

    switch (LOC_KIND(e.loc)) {
    case KIND_NONE:
        if (e.loc != 0 || e.check != none_check(page)) return WR_ECORRUPT;
        memset(dst, 0, WR_PAGE);
        return WR_OK;
    case KIND_SAME:
        v = (uint32_t)e.loc;
        for (i = 0; i < WR_PAGE; i += 4) memcpy(sc->page + i, &v, 4);
        break;
    case KIND_LZ:
        if (!WzDecompress(sc->blob, len, sc->page, WR_PAGE)) return WR_ECORRUPT;
        break;
    default:
        if (len != WR_PAGE) return WR_ECORRUPT;
        if (LOC_KIND(e.loc) != KIND_RAW) return WR_ECORRUPT;
        memcpy(sc->page, sc->blob, WR_PAGE);
        break;
    }
    if ((WzHash64(sc->page, WR_PAGE, page) ^ mix(e.loc)) != e.check) return WR_ECORRUPT;
    memcpy(dst, sc->page, WR_PAGE);
    return WR_OK;
}

WrStatus WrWrite(WrStore *s, uint64_t page, const void *src)
{
    WrStatus r;
    WpCtx c;
    if (page >= s->pages) return WR_ERANGE;
    c = WpEnter();
    r = write_page(s, page, src, s->scratch[c.cpu]);
    WpLeave(c);
    WpAdd(&s->st.writes, 1);
    return r;
}

WrStatus WrRead(WrStore *s, uint64_t page, void *dst)
{
    WrStatus r;
    WpCtx c;
    if (page >= s->pages) return WR_ERANGE;
    c = WpEnter();
    r = read_page(s, page, dst, s->scratch[c.cpu]);
    WpLeave(c);
    if (r != WR_ONDISK) WpAdd(&s->st.reads, 1);
    if (r == WR_ECORRUPT) WpAdd(&s->st.err_corrupt, 1);
    return r;
}

WrStatus WrWriteDisk(WrStore *s, uint64_t page, const void *src, void *buf, WrDiskIo io, void *ctx)
{
    const uint64_t loc = KIND_DISK << KIND_SHIFT;
    WpMutex *m = &s->disk_lock[page & (DISK_STRIPES - 1)];
    uint64_t hash;
    int ok;

    if (page >= s->pages) return WR_ERANGE;
    memcpy(buf, src, WR_PAGE); /* same reason as in write_page: src can change */
    hash = WzHash64(buf, WR_PAGE, page);
    WpMutexTake(m);
    ok = io(ctx, 1, page, buf);
    /* If the write failed and an older copy was in the file, that copy may be
     * damaged. Its checksum no longer matches then, so it cannot be returned. */
    if (ok) {
        WpCtx c = WpEnter();
        replace(s, page, loc, hash ^ mix(loc));
        WpLeave(c);
    }
    WpMutexGive(m);
    WpAdd(ok ? &s->st.disk_writes : &s->st.err_disk, 1);
    return ok ? WR_OK : WR_EIO;
}

WrStatus WrReadDisk(WrStore *s, uint64_t page, void *dst, void *buf, WrDiskIo io, void *ctx)
{
    WpMutex *m = &s->disk_lock[page & (DISK_STRIPES - 1)];
    WpLock *l = &s->stripes[page & (STRIPES - 1)].lock;
    WrStatus r;
    WpCtx c;
    Entry e;

    if (page >= s->pages) return WR_ERANGE;
    WpMutexTake(m);
    c = WpEnter();
    WpAcquire(l);
    e = s->table[page];
    WpRelease(l);
    WpLeave(c);
    if (LOC_KIND(e.loc) != KIND_DISK) r = WR_RETRY;
    else if (!io(ctx, 0, page, buf)) r = WR_EIO;
    else if ((WzHash64(buf, WR_PAGE, page) ^ mix(e.loc)) != e.check) r = WR_ECORRUPT;
    else r = WR_OK;
    WpMutexGive(m);

    if (r == WR_OK) { memcpy(dst, buf, WR_PAGE); WpAdd(&s->st.disk_reads, 1); }
    if (r == WR_EIO) WpAdd(&s->st.err_disk, 1);
    if (r == WR_ECORRUPT) WpAdd(&s->st.err_corrupt, 1);
    return r;
}

WrStatus WrDiscard(WrStore *s, uint64_t page, uint64_t count)
{
    if (page > s->pages || count > s->pages - page) return WR_ERANGE;
    for (; count; count--, page++) {
        WpCtx c = WpEnter();
        replace(s, page, 0, none_check(page));
        WpLeave(c);
        WpAdd(&s->st.discards, 1);
    }
    return WR_OK;
}

void WrGetStats(WrStore *s, WrStats *out)
{
    *out = s->st;
    out->mem_bytes = (int64_t)s->slab_count * (int64_t)(SLAB_BYTES + sizeof(Slab));
}

/* Requires that no other call is running or will be made. */
void WrDestroy(WrStore *s)
{
    uint32_t i;
    if (!s) return;
    if (s->slabs)
        for (i = 0; i < s->slab_max; i++)
            if (s->slabs[i]) { WpFree(s->slabs[i]->base); WpFree(s->slabs[i]); }
    if (s->scratch)
        for (i = 0; i < s->cpus; i++) WpFree(s->scratch[i]);
    WpFree(s->scratch);
    WpFree(s->slabs);
    WpFree(s->ids);
    WpFree(s->empty);
    WpFree(s->stripes);
    WpFree(s->table);
    WpFree(s);
}

WrStatus WrCreate(WrStore **out, uint64_t pages, uint64_t limit_bytes, uint64_t reserve_bytes)
{
    WrStore *s;
    uint64_t i, slabs = limit_bytes / SLAB_BYTES;
    uint32_t reserve;

    *out = NULL;
    if (reserve_bytes > limit_bytes) reserve_bytes = limit_bytes;
    /* Page numbers are kept in 32 bits (owner tags) and slab ids in 29. */
    if (pages == 0 || pages >= NIL || slabs == 0 || slabs >= 0x1FFFFFFFu) return WR_ERANGE;
    s = (WrStore *)WpAlloc(sizeof(*s));
    if (!s) return WR_ENOMEM;

    s->pages = pages;
    s->slab_max = (uint32_t)slabs;
    s->cpus = WpMaxCpus();
    s->table = (Entry *)WpAlloc((size_t)pages * sizeof(Entry));
    s->stripes = (Stripe *)WpAlloc(STRIPES * sizeof(Stripe));
    s->slabs = (Slab **)WpAlloc((size_t)slabs * sizeof(Slab *));
    s->ids = (uint32_t *)WpAlloc((size_t)slabs * 4);
    s->empty = (uint32_t *)WpAlloc((size_t)slabs * 4);
    s->scratch = (Scratch **)WpAlloc(s->cpus * sizeof(Scratch *));
    if (!s->table || !s->stripes || !s->slabs || !s->ids || !s->empty || !s->scratch) goto nomem;
    for (i = 0; i < s->cpus; i++)
        if ((s->scratch[i] = (Scratch *)WpAlloc(sizeof(Scratch))) == NULL) goto nomem;

    for (i = 0; i < pages; i++) s->table[i].check = none_check(i);
    for (i = 0; i < STRIPES; i++) WpLockInit(&s->stripes[i].lock);
    for (i = 0; i < CLASSES; i++) { WpLockInit(&s->cls[i].lock); s->cls[i].partial = NIL; }
    for (i = 0; i < DISK_STRIPES; i++) WpMutexInit(&s->disk_lock[i]);
    WpLockInit(&s->slab_lock);
    for (i = 0; i < slabs; i++) s->ids[i] = (uint32_t)(slabs - 1 - i);
    s->id_count = (uint32_t)slabs;

    /* Fill the reserve now, while memory is plentiful. */
    reserve = (uint32_t)(reserve_bytes / SLAB_BYTES);
    while (s->empty_count < reserve) {
        WpCtx c = WpEnter();
        Slab *sl = slab_new(s);
        if (sl) s->empty[s->empty_count++] = sl->id;
        WpLeave(c);
        /* No growth means slab_new fell back to a slab we already had. */
        if (s->empty_count == s->reserve) goto nomem;
        s->reserve = s->empty_count;
    }

    s->st.disk_pages = (int64_t)pages;
    s->st.limit_bytes = (int64_t)(slabs * SLAB_BYTES);
    s->st.meta_bytes = (int64_t)(sizeof(*s) + pages * sizeof(Entry) + STRIPES * sizeof(Stripe) +
                                 slabs * (sizeof(Slab *) + 8) + (uint64_t)s->cpus * sizeof(Scratch));
    *out = s;
    return WR_OK;
nomem:
    WrDestroy(s);
    return WR_ENOMEM;
}
