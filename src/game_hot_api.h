#ifndef GAME_HOT_API_H
#define GAME_HOT_API_H

/* Shared between the host executable and the hot-reloadable game module.
   Everything in AppState is owned by the host and survives a reload, so it
   must never point into the module (string literals, functions, statics). */

#include "marshal_raylib_ui.h"

/* The host allocates this much, zeroed, once; the game lays out GameState in it. */
#define GAME_MEMORY_SIZE ((uint64)64 * 1024 * 1024)

typedef struct {
    MarshalHandleHeader *config;           /* live tuning values (Marshal schema) */
    MarshalUiState       ui;
    float                sim_time;
    int                  reload_count;
    void                *game_memory;      /* GAME_MEMORY_SIZE bytes from the host, zeroed at startup */
} AppState;

typedef void (*AppInitFn)(AppState *state);
typedef void (*AppFrameFn)(AppState *state);
typedef void (*AppShutdownFn)(AppState *state);

#endif /* GAME_HOT_API_H */
