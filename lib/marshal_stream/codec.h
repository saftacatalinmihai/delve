/* Private codec entry points let long-lived streams reuse Zstd workspaces. */
#include "marshal_stream.h"
#include <zstd.h>

uint32_t ms_pack(ZSTD_CCtx *ctx, uint8_t *dst, uint32_t capacity,
                 const void *frame, const void *baseline, uint32_t size);
int ms_unpack(ZSTD_DCtx *ctx, void *dst, uint32_t size, const void *baseline,
              const uint8_t *src, uint32_t length);
