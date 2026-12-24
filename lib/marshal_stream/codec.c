#include "codec.h"
#include <string.h>

enum { RAW, ZSTD_FRAME, BLOCKS, ZSTD_BLOCKS };
#define BLOCK_LIMIT 32768u

/* Each changed 16-byte block costs a 16-bit index followed by its bytes.
   Stop scanning on dense changes (e.g. a floor transition). */
uint32_t ms_pack(ZSTD_CCtx *ctx, uint8_t *dst, uint32_t capacity, const void *frame,
                   const void *baseline, uint32_t size)
{
    const uint8_t *a = frame, *b = baseline;
    uint32_t at = 1, i, count;
    uint8_t packed[BLOCK_LIMIT];
    size_t compressed;
    if (!size || size > MS_FRAME_MAX || !capacity) return 0;
    if (b)
    {
        dst[0] = BLOCKS;
        for (i = 0; i < size; i += 16)
        {
            count = size - i < 16 ? size - i : 16;
            if (!memcmp(a+i, b+i, count)) continue;
            if (at + count + 2 > capacity || at + count + 2 > BLOCK_LIMIT || at + count + 2 > size) break;
            dst[at++] = (uint8_t)(i >> 4);
            dst[at++] = (uint8_t)(i >> 12);
            memcpy(dst + at, a+i, count);
            at += count;
        }
        if (i >= size)
        {
            if (!ctx || at < 448) return at;
            compressed = ZSTD_compressCCtx(ctx,packed,at-1,dst+1,at-1,1);
            if (ZSTD_isError(compressed) || compressed >= at-1) return at;
            dst[0] = ZSTD_BLOCKS;
            memcpy(dst+1,packed,compressed);
            return (uint32_t)compressed+1;
        }
    }
    /* A null encoder selects plain keyframes / blocks for ordered WebSockets. */
    compressed = ctx ? ZSTD_compressCCtx(ctx,dst+1, capacity-1, a, size, 1) : size;
    if (!ZSTD_isError(compressed) && compressed < size)
    {
        dst[0] = ZSTD_FRAME;
        return (uint32_t)compressed + 1;
    }
    if (capacity <= size) return 0;
    dst[0] = RAW;
    memcpy(dst+1, a, size);
    return size + 1;
}

int ms_unpack(ZSTD_DCtx *ctx, void *dst, uint32_t size, const void *baseline,
              const uint8_t *src, uint32_t length)
{
    uint8_t unpacked[BLOCK_LIMIT];
    uint32_t at = 1, offset, count, next = 0;
    if (!size || size > MS_FRAME_MAX || !length || length > size+1) return 0;
    if (src[0] == RAW && length == size+1)
    {
        memcpy(dst, src+1, size);
        return 1;
    }
    if (src[0] == ZSTD_FRAME) return ZSTD_decompressDCtx(ctx,dst, size, src+1, length-1) == size;
    if (!baseline) return 0;
    if (src[0] == ZSTD_BLOCKS)
    {
        size_t bytes = ZSTD_decompressDCtx(ctx,unpacked+1,BLOCK_LIMIT-1,src+1,length-1);
        if (ZSTD_isError(bytes) || !bytes || bytes > size) return 0;
        length = (uint32_t)bytes+1;
        src = unpacked;
    }
    else if (src[0] != BLOCKS) return 0;
    memcpy(dst, baseline, size);
    while (at < length)
    {
        if (length-at < 2) return 0;
        offset = ((uint32_t)src[at] | ((uint32_t)src[at+1] << 8)) * 16;
        at += 2;
        if (offset >= size || offset < next) return 0;
        count = size-offset < 16 ? size-offset : 16;
        if (length-at < count) return 0;
        memcpy((uint8_t *)dst + offset, src + at, count);
        at += count;
        next = offset + count;
    }
    return 1;
}

uint32_t ms_encode(uint8_t *dst, uint32_t capacity, const void *frame,
                   const void *baseline, uint32_t size)
{
    ZSTD_CCtx *ctx = ZSTD_createCCtx();
    uint32_t n = ctx ? ms_pack(ctx,dst,capacity,frame,baseline,size) : 0;
    ZSTD_freeCCtx(ctx);
    return n;
}

int ms_decode(void *dst, uint32_t size, const void *baseline,
              const uint8_t *src, uint32_t length)
{
    ZSTD_DCtx *ctx = ZSTD_createDCtx();
    int ok = ctx && ms_unpack(ctx,dst,size,baseline,src,length);
    ZSTD_freeDCtx(ctx);
    return ok;
}
