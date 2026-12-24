/*
 * web_main.c - Delve's host for browsers (desktop and phones), built with Emscripten.
 *
 * The desktop host (host.c) loads the game as a shared library and hot-reloads
 * it. Browsers can't do that, so here game.c is linked in directly and the
 * browser drives the frame loop through emscripten_set_main_loop. Everything
 * else (AppState, the game memory block, app_init/app_frame) is the same.
 *
 * The saved run lives in /save, an IndexedDB-backed folder, so it survives
 * closing the tab. Reading it back is asynchronous: frames wait (drawing
 * nothing) until it is in memory, so the game's first frame finds the save.
 * Where IndexedDB is unavailable (private mode, sandboxed frames) saves stay
 * in memory for the session only.
 */

#include <stdio.h>
#include <stdlib.h>
#include <emscripten/emscripten.h>

#include "game_hot_api.h"

void app_init(AppState *state);
void app_frame(AppState *state);

static AppState web_state;

static void web_frame(void)
{
    if (!EM_ASM_INT({ return Module.delveSaveReady ? 1 : 0; })) return;
    app_frame(&web_state);
}

int main(void)
{
    int width = EM_ASM_INT({ return window.innerWidth; });
    int height = EM_ASM_INT({ return window.innerHeight; });

    /* Resizable: raylib's web backend then follows the browser window (and phone rotation). */
    /* Pixel art is already point-sampled. Multisampling the entire WebGL canvas
       can starve the browser's audio queue on software and mobile GPUs. */
    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(width > 0 ? width : 1280, height > 0 ? height : 720, "Delve");
    SetExitKey(KEY_NULL);

    web_state.config = NULL;
    web_state.sim_time = 0.0f;
    web_state.reload_count = 0;
    web_state.snapshot_write = NULL;   /* no threads here: game.c writes the whole save each time */
    web_state.game_memory = calloc(1, (size_t)GAME_MEMORY_SIZE);    /* zeroed = "no game yet", as on desktop */
    if (web_state.game_memory == NULL)
    {
        fprintf(stderr, "[web] could not allocate game memory\n");
        return 1;
    }

    EM_ASM({
        // Shared runs live on the host. Do not mount or flush a visitor's solo files.
        if (Module.online) { Module.delveSaveReady = 1; return; }
        Module.delveSaveReady = 0;
        try {
            FS.mkdir('/save');
            FS.mount(IDBFS, {}, '/save');
            FS.syncfs(true, function (error) { Module.delveSaveReady = 1; });
        } catch (error) {
            Module.delveSaveReady = 1;
        }
        /* push the latest save when the page is hidden or closed: phones rarely say goodbye */
        var flush = function () { if (Module.delveSaveReady) FS.syncfs(false, function () {}); };
        document.addEventListener('visibilitychange', function () { if (document.visibilityState === 'hidden') flush(); });
        window.addEventListener('pagehide', flush);
    });

    app_init(&web_state);
    emscripten_set_main_loop(web_frame, 0, 1);    /* 0 = the browser's refresh rate; never returns */
    return 0;
}
