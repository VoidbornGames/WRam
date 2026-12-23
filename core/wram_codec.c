#include "wram_codec.h"

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

/* ---- compressor -------------------------------------------------------- */

#define MIN_MATCH 4u
#define LAST_LITERALS 5u /* LZ4 block rule: the block ends in 5+ literals */
#define MF_LIMIT 12u     /* LZ4 block rule: no match starts in the last 12 bytes */

static uint32_t hash4(uint32_t v) { return (v * 2654435761u) >> (32 - WZ_HASH_BITS); }

/* Bytes needed after the token to extend a 4-bit length field. */
static uint32_t ext_size(uint32_t len) { return len < 15 ? 0 : (len - 15) / 255 + 1; }

static uint8_t *put_ext(uint8_t *op, uint32_t len)
{
    if (len < 15) return op;
    for (len -= 15; len >= 255; len -= 255) *op++ = 255;
    *op++ = (uint8_t)len;
    return op;
}

uint32_t WzCompress(const uint8_t *src, uint32_t n, uint8_t *dst, uint32_t cap, uint16_t *hash)
{
    uint32_t ip = 0, anchor = 0, lits;
    uint8_t *op = dst, *const oend = dst + cap;

    if (n > 4096) return 0;
    memset(hash, 0, WZ_HASH_SIZE * sizeof(*hash));

    if (n > MF_LIMIT) {
        const uint32_t mflimit = n - MF_LIMIT, matchlimit = n - LAST_LITERALS;
        ip = 1;
        while (ip <= mflimit) {
            uint32_t v = rd32(src + ip), h = hash4(v), ref = hash[h], mlen;
            hash[h] = (uint16_t)ip;
            /* A stale or empty slot is harmless: the bytes are compared. */
            if (ref >= ip || rd32(src + ref) != v) {
                ip += 1 + ((ip - anchor) >> 6);
                continue;
            }
            while (ip > anchor && ref > 0 && src[ip - 1] == src[ref - 1]) { ip--; ref--; }
            mlen = MIN_MATCH;
            while (ip + mlen < matchlimit && src[ip + mlen] == src[ref + mlen]) mlen++;

            lits = ip - anchor;
            if ((uint32_t)(oend - op) < 1 + ext_size(lits) + lits + 2 + ext_size(mlen - MIN_MATCH))
                return 0;
            *op++ = (uint8_t)(((lits < 15 ? lits : 15) << 4) |
                              (mlen - MIN_MATCH < 15 ? mlen - MIN_MATCH : 15));
            op = put_ext(op, lits);
            memcpy(op, src + anchor, lits);
            op += lits;
            *op++ = (uint8_t)(ip - ref);
            *op++ = (uint8_t)((ip - ref) >> 8);
            op = put_ext(op, mlen - MIN_MATCH);

            ip += mlen;
            anchor = ip;
            if (ip <= mflimit) hash[hash4(rd32(src + ip - 2))] = (uint16_t)(ip - 2);
        }
    }

    lits = n - anchor;
    if ((uint32_t)(oend - op) < 1 + ext_size(lits) + lits) return 0;
    *op++ = (uint8_t)((lits < 15 ? lits : 15) << 4);
    op = put_ext(op, lits);
    memcpy(op, src + anchor, lits);
    op += lits;
    return (uint32_t)(op - dst);
}

/* ---- decompressor ------------------------------------------------------ */

/* Positions are 32-bit offsets and every length is capped by n, so none of the
 * comparisons below can wrap. */
static int get_ext(const uint8_t *src, uint32_t srclen, uint32_t *ip, uint32_t *len, uint32_t n)
{
    uint8_t b;
    if (*len != 15) return 1;
    do {
        if (*ip >= srclen) return 0;
        b = src[(*ip)++];
        *len += b;
        if (*len > n) return 0;
    } while (b == 255);
    return 1;
}

int WzDecompress(const uint8_t *src, uint32_t srclen, uint8_t *dst, uint32_t n)
{
    uint32_t ip = 0, op = 0;

    for (;;) {
        uint32_t token, len, off, i;
        if (ip >= srclen) return 0;
        token = src[ip++];

        len = token >> 4;
        if (!get_ext(src, srclen, &ip, &len, n)) return 0;
        if (len > srclen - ip || len > n - op) return 0;
        memcpy(dst + op, src + ip, len);
        ip += len;
        op += len;
        if (ip == srclen) return op == n; /* the last sequence has no match */

        if (srclen - ip < 2) return 0;
        off = src[ip] | ((uint32_t)src[ip + 1] << 8);
        ip += 2;
        if (off == 0 || off > op) return 0;

        len = token & 15;
        if (!get_ext(src, srclen, &ip, &len, n)) return 0;
        len += MIN_MATCH;
        if (len > n - op) return 0;

        i = 0;
        if (off >= 8)
            for (; i + 8 <= len; i += 8) memcpy(dst + op + i, dst + op + i - off, 8);
        for (; i < len; i++) dst[op + i] = dst[op + i - off];
        op += len;
    }
}

/* ---- XXH64 ------------------------------------------------------------- */

#define P1 0x9E3779B185EBCA87ull
#define P2 0xC2B2AE3D27D4EB4Full
#define P3 0x165667B19E3779F9ull
#define P4 0x85EBCA77C2B2AE63ull
#define P5 0x27D4EB2F165667C5ull

static uint64_t rotl(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static uint64_t round64(uint64_t acc, uint64_t in) { return rotl(acc + in * P2, 31) * P1; }
static uint64_t merge(uint64_t h, uint64_t v) { return (h ^ round64(0, v)) * P1 + P4; }

uint64_t WzHash64(const void *data, size_t n, uint64_t seed)
{
    const uint8_t *p = (const uint8_t *)data, *const end = p + n;
    uint64_t h;

    if (n >= 32) {
        uint64_t a = seed + P1 + P2, b = seed + P2, c = seed, d = seed - P1;
        do {
            a = round64(a, rd64(p));
            b = round64(b, rd64(p + 8));
            c = round64(c, rd64(p + 16));
            d = round64(d, rd64(p + 24));
            p += 32;
        } while (end - p >= 32);
        h = rotl(a, 1) + rotl(b, 7) + rotl(c, 12) + rotl(d, 18);
        h = merge(merge(merge(merge(h, a), b), c), d);
    } else {
        h = seed + P5;
    }
    h += (uint64_t)n;
    for (; end - p >= 8; p += 8) h = rotl(h ^ round64(0, rd64(p)), 27) * P1 + P4;
    if (end - p >= 4) { h = rotl(h ^ rd32(p) * P1, 23) * P2 + P3; p += 4; }
    for (; p < end; p++) h = rotl(h ^ *p * P5, 11) * P1;
    h = (h ^ (h >> 33)) * P2;
    h = (h ^ (h >> 29)) * P3;
    return h ^ (h >> 32);
}
