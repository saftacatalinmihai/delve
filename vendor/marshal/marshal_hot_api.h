#ifndef MARSHAL_HOT_API_H
#define MARSHAL_HOT_API_H

#include "marshal_raylib_ui.h"

typedef struct {
    MarshalHandleHeader *config;
    MarshalUiState       ui;
    float                sim_time;
    int                  reload_count;
} AppState;

typedef void (*AppInitFn)(AppState *state);
typedef void (*AppFrameFn)(AppState *state);
typedef void (*AppShutdownFn)(AppState *state);

#endif /* MARSHAL_HOT_API_H */
