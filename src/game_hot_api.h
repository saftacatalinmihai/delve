#ifndef GAME_HOT_API_H
#define GAME_HOT_API_H

/* Shared between the host executable and the hot-reloadable game module.
   Everything in AppState is owned by the host and survives a reload, so it
   must never point into the module (string literals, functions, statics). */

#include <string.h>
#include "marshal_raylib_ui.h"

/* The host allocates this much, zeroed, once; the game lays out GameState in it. */
#define GAME_MEMORY_SIZE ((uint64)64 * 1024 * 1024)

/* Checksum of a save snapshot: 64-bit FNV-1a over 8-byte words (then the
   tail bytes). The host computes it when it writes a snapshot, the game when
   it loads one; both see the checksum field itself as zero. */
static uint64 snapshot_checksum(const uint8 *bytes, uint64 size)
{
    uint64 hash = 14695981039346656037ull, word, i;
    for (i = 0; i + 8u <= size; i += 8u)
    {
        memcpy(&word, bytes + i, 8u);
        hash = (hash ^ word) * 1099511628211ull;
    }
    for (; i < size; i++) hash = (hash ^ bytes[i]) * 1099511628211ull;
    return hash;
}

/* Host service: copies bytes[0, size) now (the caller may change them right
   after), then on a host thread stores the snapshot checksum in the copy's 8
   bytes at checksum_offset and writes it to path atomically: path.tmp, fsync,
   rename, fsync of the folder. Returns 0, copying nothing, while the previous
   snapshot is still being written. The thread lives in the host because a
   hot reload unloads the game module. */
typedef int (*SnapshotWriteFn)(const char *path, const void *bytes, uint64 size, uint64 checksum_offset);

typedef struct {
    MarshalHandleHeader *config;           /* live tuning values (Marshal schema) */
    MarshalUiState       ui;
    float                sim_time;
    int                  reload_count;
    void                *game_memory;      /* GAME_MEMORY_SIZE bytes from the host, zeroed at startup */
    struct MsStream     *stream;           /* owned across module reloads */
    unsigned             slots;            /* includes the host */
    unsigned short       port;             /* zero for solo */
    const char          *server;           /* argv string, NULL on host */
    SnapshotWriteFn      snapshot_write;   /* host service; NULL in browsers (no threads), where saves are written whole */
} AppState;

typedef void (*AppInitFn)(AppState *state);
typedef void (*AppFrameFn)(AppState *state);
typedef void (*AppShutdownFn)(AppState *state);

#endif /* GAME_HOT_API_H */
