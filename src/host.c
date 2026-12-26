#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>

#include "game_hot_api.h"
#define MARSHAL_STREAM_IMPLEMENTATION
#define MARSHAL_STREAM_USE_ZSTD
#define MARSHAL_STREAM_USE_UDP
#include "marshal_stream.h"

#define APP_SO_NAME "libgame.so"

typedef struct {
    void         *dl;
    char          live_path[512];
    long          mtime;
    AppInitFn     init;
    AppFrameFn    frame;
    AppShutdownFn shutdown;
} HotModule;

/* ---- save snapshots: one writer thread, one pending snapshot at a time ---- */

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    pthread_t       thread;
    int             busy;            /* a snapshot is copied in and not yet on disk */
    int             quit;
    uint8          *bytes;
    uint64          capacity;
    uint64          size;
    uint64          checksum_offset;
    char            path[512];
} SnapshotWriter;

static SnapshotWriter snapshot_writer;

static int snapshot_file_write(const char *path, const uint8 *bytes, uint64 size)
{
    char temporary_path[520], folder_path[512];
    uint64 written = 0u;
    ssize_t result;
    int file, folder, ok;

    snprintf(temporary_path, sizeof(temporary_path), "%s.tmp", path);
    file = open(temporary_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file < 0) return 0;
    while (written < size)
    {
        result = write(file, bytes + written, (size_t)(size - written));
        if (result <= 0) break;
        written += (uint64)result;
    }
    ok = (written == size) && fsync(file) == 0;     /* the data is on disk before the name points at it */
    ok = (close(file) == 0) && ok;
    if (!ok || rename(temporary_path, path) != 0) return 0;
    snprintf(folder_path, sizeof(folder_path), "%s", path);
    folder = open(dirname(folder_path), O_RDONLY);  /* and the rename itself is on disk */
    if (folder >= 0)
    {
        fsync(folder);
        close(folder);
    }
    return 1;
}

static void *snapshot_thread(void *unused)
{
    SnapshotWriter *writer = &snapshot_writer;
    uint64 zero = 0u, checksum;
    (void)unused;
    for (;;)
    {
        pthread_mutex_lock(&writer->lock);
        while (!writer->busy && !writer->quit) pthread_cond_wait(&writer->wake, &writer->lock);
        if (!writer->busy)
        {
            pthread_mutex_unlock(&writer->lock);
            break;
        }
        pthread_mutex_unlock(&writer->lock);

        /* bytes, size and path stay untouched while busy is set */
        if (writer->checksum_offset + 8u <= writer->size)
        {
            memcpy(writer->bytes + writer->checksum_offset, &zero, 8u);
            checksum = snapshot_checksum(writer->bytes, writer->size);
            memcpy(writer->bytes + writer->checksum_offset, &checksum, 8u);
        }
        if (!snapshot_file_write(writer->path, writer->bytes, writer->size))
            fprintf(stderr, "[host] could not write snapshot %s\n", writer->path);

        pthread_mutex_lock(&writer->lock);
        writer->busy = 0;
        pthread_mutex_unlock(&writer->lock);
    }
    return NULL;
}

static int host_snapshot_write(const char *path, const void *bytes, uint64 size, uint64 checksum_offset)
{
    SnapshotWriter *writer = &snapshot_writer;
    int accepted = 0;
    pthread_mutex_lock(&writer->lock);
    if (!writer->busy)
    {
        if (size > writer->capacity)
        {
            uint8 *grown = (uint8 *)realloc(writer->bytes, (size_t)size);
            if (grown != NULL)
            {
                writer->bytes = grown;
                writer->capacity = size;
            }
        }
        if (size <= writer->capacity)
        {
            memcpy(writer->bytes, bytes, (size_t)size);
            writer->size = size;
            writer->checksum_offset = checksum_offset;
            snprintf(writer->path, sizeof(writer->path), "%s", path);
            writer->busy = 1;
            accepted = 1;
            pthread_cond_signal(&writer->wake);
        }
    }
    pthread_mutex_unlock(&writer->lock);
    return accepted;
}

static int snapshot_writer_start(void)
{
    SnapshotWriter *writer = &snapshot_writer;
    pthread_mutex_init(&writer->lock, NULL);
    pthread_cond_init(&writer->wake, NULL);
    writer->busy = 0;
    writer->quit = 0;
    writer->bytes = NULL;
    writer->capacity = 0u;
    writer->size = 0u;
    writer->checksum_offset = 0u;
    writer->path[0] = '\0';
    return pthread_create(&writer->thread, NULL, snapshot_thread, NULL) == 0;
}

/* Finishes the pending snapshot, if any, then stops the thread. */
static void snapshot_writer_stop(void)
{
    SnapshotWriter *writer = &snapshot_writer;
    pthread_mutex_lock(&writer->lock);
    writer->quit = 1;
    pthread_cond_signal(&writer->wake);
    pthread_mutex_unlock(&writer->lock);
    pthread_join(writer->thread, NULL);
}

static bool copy_file_bytes(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    if (!in) return false;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }

    unsigned char buf[16384];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
    {
        if (fwrite(buf, 1, n, out) != n)
        {
            fclose(in);
            fclose(out);
            return false;
        }
    }
    fclose(in);
    fclose(out);
    return true;
}

static void hot_unload(HotModule *mod)
{
    if (mod->dl)
    {
        dlclose(mod->dl);
        mod->dl = NULL;
    }
    if (mod->live_path[0] != '\0')
    {
        unlink(mod->live_path);
        mod->live_path[0] = '\0';
    }
    mod->init = NULL;
    mod->frame = NULL;
    mod->shutdown = NULL;
}

static bool hot_load(HotModule *mod, const char *so_path, int gen)
{
    char tmp_path[512];
    snprintf(tmp_path, sizeof(tmp_path), "%s.libgame_live_%d_%d.so",
             GetApplicationDirectory(), (int)getpid(), gen);

    if (!copy_file_bytes(so_path, tmp_path))
    {
        fprintf(stderr, "[hot] failed to copy %s -> %s\n", so_path, tmp_path);
        return false;
    }

    void *dl = dlopen(tmp_path, RTLD_NOW | RTLD_LOCAL);
    if (!dl)
    {
        fprintf(stderr, "[hot] dlopen failed: %s\n", dlerror());
        unlink(tmp_path);
        return false;
    }

    AppInitFn     init_fn     = (AppInitFn)dlsym(dl, "app_init");
    AppFrameFn    frame_fn    = (AppFrameFn)dlsym(dl, "app_frame");
    AppShutdownFn shutdown_fn = (AppShutdownFn)dlsym(dl, "app_shutdown");

    if (!init_fn || !frame_fn || !shutdown_fn)
    {
        fprintf(stderr, "[hot] missing app_init/app_frame/app_shutdown symbols\n");
        dlclose(dl);
        unlink(tmp_path);
        return false;
    }

    hot_unload(mod);
    mod->dl = dl;
    snprintf(mod->live_path, sizeof(mod->live_path), "%s", tmp_path);
    mod->mtime    = GetFileModTime(so_path);
    mod->init     = init_fn;
    mod->frame    = frame_fn;
    mod->shutdown = shutdown_fn;
    return true;
}

int main(int argc, char **argv)
{
    AppState state = { 0 };
    if (argc != 1)
    {
        char *end, *port = NULL;
        long value;
        state.slots = MS_SLOTS;
        if ((argc == 3 || argc == 4) && !strcmp(argv[1], "--host"))
        {
            long slots = argc == 4 ? strtol(argv[3], &end, 10) : 32;
            if (slots >= 2 && slots <= MS_SLOTS && (argc == 3 || !*end))
            {
                port = argv[2];
                state.slots = (unsigned)slots;
            }
        }
        if (argc == 3 && !strcmp(argv[1], "--join"))
        {
            port = strrchr(argv[2], ':');
            if (port)
            {
                *port++ = 0;
                state.server = argv[2];
            }
        }
        value = port ? strtol(port, &end, 10) : 0;
        if (value < 1 || value > 65535 || *end)
        {
            fprintf(stderr, "Usage: %s [--host PORT [2..%u] | --join IPv4:PORT]\n",argv[0],MS_SLOTS);
            return 1;
        }
        state.port = (unsigned short)value;
    }

    SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_MSAA_4X_HINT | (state.port ? FLAG_WINDOW_ALWAYS_RUN : 0));
    InitWindow(1280, 780, "Delve // handmade roguelike platformer [hot reload]");
    SetExitKey(KEY_NULL);
    {
        /* at least 120 fps, or the monitor's rate when it is higher */
        int refresh_rate = GetMonitorRefreshRate(GetCurrentMonitor());
        SetTargetFPS((refresh_rate > 120) ? refresh_rate : 120);
    }

    char so_path[512];
    snprintf(so_path, sizeof(so_path), "%s%s", GetApplicationDirectory(), APP_SO_NAME);

    HotModule mod = { 0 };

    /* One block for the whole game state, allocated once up front. The game
       module owns its layout and initializes it; it outlives every reload. */
    state.game_memory = calloc(1, (size_t)GAME_MEMORY_SIZE);    /* zeroed = "no game yet"; the module initializes it */
    if (state.game_memory == NULL)
    {
        fprintf(stderr, "[host] could not allocate %llu bytes of game memory\n", (unsigned long long)GAME_MEMORY_SIZE);
        CloseWindow();
        return 1;
    }

    state.snapshot_write = !state.server && snapshot_writer_start() ? host_snapshot_write : NULL;

    /* Test hook: DELVE_AUTOSHOT=file.png saves one screenshot after 180 frames (3 s at 60 fps). */
    const char *autoshot_path = getenv("DELVE_AUTOSHOT");
    int frame_index = 0;

    if (!hot_load(&mod, so_path, 0))
    {
        fprintf(stderr, "[hot] initial load of %s failed\n", so_path);
        CloseWindow();
        return 1;
    }

    mod.init(&state);
    if (state.port && !state.stream)
    {
        if (state.snapshot_write) snapshot_writer_stop();
        hot_unload(&mod);
        CloseWindow();
        return 1;
    }

    double last_poll = GetTime();

    while (!WindowShouldClose())
    {
        /* F6: trigger an in-place rebuild of libgame.so from the repo root */
        if (IsKeyPressed(KEY_F6) && state.ui.active_text_member == -1)
        {
            char cmd[640];
            snprintf(cmd, sizeof(cmd), "make -C \"%s..\" hot", GetApplicationDirectory());
            int rc = system(cmd);
            if (rc != 0)
            {
                snprintf(state.ui.status_msg, sizeof(state.ui.status_msg), "Hot rebuild failed (see terminal)");
                state.ui.status_timer = 3.0f;
            }
            last_poll = 0.0; /* force immediate reload check */
        }

        /* Poll libgame.so mtime every 0.2s */
        double now = GetTime();
        if (now - last_poll >= 0.20)
        {
            last_poll = now;
            long cur_mtime = GetFileModTime(so_path);
            if (cur_mtime != 0 && cur_mtime != mod.mtime)
            {
                int next_gen = state.reload_count + 1;
                if (hot_load(&mod, so_path, next_gen))
                {
                    state.reload_count = next_gen;
                    snprintf(state.ui.status_msg, sizeof(state.ui.status_msg), "Hot reloaded #%d", state.reload_count);
                    state.ui.status_timer = 2.5f;
                    printf("[hot] reloaded #%d\n", state.reload_count);
                }
            }
        }

        mod.frame(&state);

        frame_index++;
        if (autoshot_path != NULL && frame_index == 180)
        {
            TakeScreenshot(autoshot_path);
            fprintf(stderr, "[host] frame %.2f ms\n", GetFrameTime() * 1000.0f);
        }
    }

    mod.shutdown(&state);
    ms_close(state.stream);
    if (state.snapshot_write != NULL) snapshot_writer_stop();

    hot_unload(&mod);
    CloseWindow();
    return 0;
}
