/* WRam store: a compressed, checksummed array of 4 KiB pages held in RAM.
 *
 * Integrity contract (see docs/INTEGRITY.md):
 *   - WrWrite returns WR_OK only after the stored copy was decoded again and
 *     compared byte for byte with the data being written.
 *   - WrRead returns WR_OK only if the decoded page matches the 64-bit checksum
 *     taken at write time. On a mismatch the destination is left untouched.
 *   - A failed write leaves the previous contents of the page in place.
 */
#ifndef WRAM_CORE_H
#define WRAM_CORE_H

#include "wram_port.h"

#define WR_PAGE 4096u

typedef enum {
    WR_OK = 0,
    WR_ENOMEM,   /* memory limit reached, or the OS refused an allocation */
    WR_ECORRUPT, /* stored data failed verification */
    WR_ERANGE    /* page index outside the store */
} WrStatus;

/* Shared with user mode through the stats ioctl: fixed-width fields only. */
typedef struct {
    int64_t disk_pages;
    int64_t limit_bytes;
    int64_t mem_bytes;        /* RAM held in slabs, including the reserve */
    int64_t meta_bytes;       /* page table and other fixed overhead */
    int64_t pages_compressed;
    int64_t pages_raw;        /* incompressible, kept as is */
    int64_t pages_same;       /* one repeated 32-bit value, takes no slab space */
    int64_t payload_bytes;    /* compressed bytes stored, before slab rounding */
    int64_t reads;
    int64_t writes;
    int64_t discards;
    int64_t err_nomem;        /* writes refused because memory ran out */
    int64_t err_corrupt;      /* reads refused because verification failed */
    int64_t err_verify;       /* encodings rejected by the write-time check */
} WrStats;

typedef struct WrStore WrStore;

WrStatus WrCreate(WrStore **out, uint64_t pages, uint64_t limit_bytes, uint64_t reserve_bytes);
void WrDestroy(WrStore *s);
WrStatus WrWrite(WrStore *s, uint64_t page, const void *src);
WrStatus WrRead(WrStore *s, uint64_t page, void *dst);
WrStatus WrDiscard(WrStore *s, uint64_t page, uint64_t count);
void WrGetStats(WrStore *s, WrStats *out);

#endif
