/* Page codec (LZ4 block format, specialised to 4 KiB inputs) and XXH64. */
#ifndef WRAM_CODEC_H
#define WRAM_CODEC_H

#include "wram_port.h"

#define WZ_HASH_BITS 11
#define WZ_HASH_SIZE (1u << WZ_HASH_BITS)

/* Compresses n (<= 4096) bytes. Returns the encoded size, or 0 if the result
 * would not fit in cap. Never writes past dst + cap. */
uint32_t WzCompress(const uint8_t *src, uint32_t n, uint8_t *dst, uint32_t cap, uint16_t *hash);

/* Decodes exactly n bytes. Returns 1 on success and 0 for any malformed input.
 * Never reads outside src or writes outside dst, whatever the input holds. */
int WzDecompress(const uint8_t *src, uint32_t srclen, uint8_t *dst, uint32_t n);

uint64_t WzHash64(const void *data, size_t n, uint64_t seed);

#endif
