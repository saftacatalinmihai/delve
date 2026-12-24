/* Headless Delve host and trusted LAN guests. The socket facing the web is
   never a datagram relay. Each browser can supply only its own Command.
   Built-in mode feeds validated browser commands directly into the same
   authoritative simulation with zero loopback UDP sockets, captures once per
   snapshot into a bounded history ring, and shares encoded deltas among guests
   with the same baseline.

   When a save path is configured in built-in mode, the durable Marshal v4
   world (terrain, floor, inventory, upgrades, progression, enemies, pickups)
   is persisted independently of all transient session, socket, input, and
   replication state using atomic two-generation snapshots (<path> and
   <path>.prev on independent inodes). Interrupted writes are ignored, a
   damaged latest snapshot recovers from <path>.prev after quarantining the
   damaged file, and incompatible or unrecoverable existing saves fail closed
   without overwriting the last good world. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include "game.c"
#include "codec.h"
#include "web_wire.h"

#define ROOM_DEFAULT_LIMIT 16u
#define ROOM_MAX_GUESTS (DELVE_PLAYERS - 1u) /* slot 0 is reserved for the host */
#define ROOM_TILE_LOG 2048u
#define ROOM_TILE_DIFF_MAX 256u
#define ROOM_CELL_ARENA_BYTES (512u * 1024u)
#define ROOM_SAVE_PATH_MAX 460u
#define ROOM_DEFAULT_SAVE_INTERVAL 5.0

typedef struct {
    uint64 sim_ticks;
    uint64 snapshots;
    uint64 frames_sent;
    uint64 keyframes_sent;
    uint64 deltas_sent;
    uint64 slow_resyncs;
    uint64 cache_hits;
    uint64 cache_misses;
    uint64 encode_calls;
    uint32 active_sessions;
    uint32 limit;
    uint32 last_sim_us;
    uint32 last_capture_us;
    uint32 last_encode_us;
    uint32 sim_tick;
    uint32 snap_tick;
    uint64 saves_written;
    uint64 save_failures;
    uint32 recovered_from_prev;
    uint32 last_save_us;
    uint64 bytes_sent;
    uint64 compressed_blobs;
    uint64 chunks_sent;
    uint64 tile_edits_sent;
    uint32 wire_flags;
} RoomStats;

typedef struct {
    /* Built-in direct mode fields */
    uint32 session_id;
    uint32 joined_after_tick;
    uint32 last_tick;
    uint32 epoch_sent;
    uint32 globals_rev_sent;
    uint32 chunk_rev_sent[WW_CHUNK_COUNT];
    uint8  full_world;
    /* Upstream UDP mode fields (allocated only when remote != NULL) */
    MsStream *peer;
    NetFrame *previous;
    /* Shared validated input state */
    Command input;
    double seen;
    uint8 has_input;
} RoomSession;

typedef struct {
    uint32 seq;
    uint32 packed;
    uint16 chunk_id;
} RoomTileEdit;

typedef struct {
    uint32 seed, floor, gold, kills, level, xp, seals, gear, tonics, wardens;
    int32 portal_x, portal_y, max_health;
    float move_speed, jump_speed, gravity, reach, mine_speed;
    uint32 inventory[ITEM_COUNT];
} RoomGlobalsDigest;

typedef struct {
    double now;
} RoomInputCtx;

typedef enum {
    ROOM_LOAD_MISSING,
    ROOM_LOAD_OK,
    ROOM_LOAD_CORRUPT,
    ROOM_LOAD_INCOMPATIBLE
} RoomLoadResult;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t  wake;
    pthread_t       thread;
    int             running;
    int             busy;
    int             quit;
    int             retry_needed;
    uint8          *bytes;
    uint64          capacity;
    uint64          size;
    uint64          checksum_offset;
    uint64          writes_ok;
    uint64          writes_failed;
    uint32          last_save_us;
    char            path[512];
} RoomSaver;

static GameState room;
static GameConfig rules;
static RoomSession sessions[ROOM_MAX_GUESTS];
static NetFrame *snap_frame;
static uint8 (*prev_tiles)[WORLD_WIDTH];
static int prev_tiles_valid;
static uint32 prev_tiles_epoch;
static uint32 chunk_rev[WW_CHUNK_COUNT];
static uint8 chunk_rle_valid[WW_CHUNK_COUNT];
static uint16 chunk_rle_len[WW_CHUNK_COUNT];
static uint8 (*chunk_rle_data)[WW_CHUNK_RLE_MAX];
static RoomTileEdit tile_log[ROOM_TILE_LOG];
static uint32 tile_edit_seq;
static RoomGlobalsDigest prev_globals;
static int prev_globals_valid;
static uint32 globals_rev;

/* Shared per-snapshot spatial index and cell-encoded entity blob arena */
static WwPackedGuest snap_guests[DELVE_PLAYERS];
static WwPackedEnemy snap_enemies[ENEMY_MAX];
static WwPackedPickup snap_pickups[PICKUP_MAX];
static WwPackedBolt snap_bolts[128];
static uint16 cell_guest_head[WW_CHUNK_COUNT];
static uint16 cell_guest_next[DELVE_PLAYERS];
static uint16 cell_enemy_head[WW_CHUNK_COUNT];
static uint16 cell_enemy_next[ENEMY_MAX];
static uint16 cell_pickup_head[WW_CHUNK_COUNT];
static uint16 cell_pickup_next[PICKUP_MAX];
static uint16 cell_bolt_head[WW_CHUNK_COUNT];
static uint16 cell_bolt_next[128];
static uint16 snap_warden_indices[ENEMY_MAX];
static uint32 snap_warden_count;
static uint16 snap_total_players;
static uint8 *cell_arena;
static uint32 cell_arena_used;
static uint8 cell_blob_valid[WW_CHUNK_COUNT + 1u];
static uint32 cell_blob_off[WW_CHUNK_COUNT + 1u];
static uint16 cell_blob_raw_len[WW_CHUNK_COUNT + 1u];
static uint16 cell_blob_wire_len[WW_CHUNK_COUNT + 1u];
static uint8 cell_blob_lz4[WW_CHUNK_COUNT + 1u];
static uint8 blob_raw_scratch[WW_ENTITY_BLOB_MAX];
static uint8 blob_lz4_scratch[WW_ENTITY_BLOB_MAX];

static uint8 packet[WW_PACKET_MAX];
static const char *upstream;
static char address[16];
static uint16_t port;
static unsigned guest_limit = ROOM_DEFAULT_LIMIT;
static uint32 configured_wire_flags = ROOM_WIRE_DEFAULT;
static char configured_save_path[ROOM_SAVE_PATH_MAX + 1u];
static double configured_save_interval = ROOM_DEFAULT_SAVE_INTERVAL;
static int save_enabled;
static int world_dirty;
static int clean_saved;
static double last_save_time;
static unsigned prev_active;
static uint32 prev_floor;
static RoomSaver saver;
static int started;
static int built_in;
static int explicit_snapshots;
static uint32 next_session_id;
static uint32 sim_tick;
static uint32 snap_tick;
static RoomStats stats;

static uint64 room_now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64)ts.tv_sec * 1000000ull + (uint64)(ts.tv_nsec / 1000);
}

static int room_fsync_dir(const char *path)
{
    char dir[512];
    const char *slash = strrchr(path, '/');
    int fd, ok;
    if (!slash)
    {
        snprintf(dir, sizeof dir, ".");
    }
    else if (slash == path)
    {
        snprintf(dir, sizeof dir, "/");
    }
    else
    {
        size_t len = (size_t)(slash - path);
        if (len >= sizeof dir) return 0;
        memcpy(dir, path, len);
        dir[len] = '\0';
    }
    fd = open(dir, O_RDONLY);
    if (fd < 0) return 0;
    ok = (fsync(fd) == 0);
    close(fd);
    return ok;
}

static int room_file_write_fsync(const char *tmp_path, const uint8 *bytes, uint64 size)
{
    uint64 written = 0u;
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int ok;
    if (fd < 0) return 0;
    while (written < size)
    {
        ssize_t n = write(fd, bytes + written, (size_t)(size - written));
        if (n < 0)
        {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        written += (uint64)n;
    }
    ok = (written == size) && (fsync(fd) == 0);
    ok = (close(fd) == 0) && ok;
    if (!ok) unlink(tmp_path);
    return ok;
}

/* Copies src_path onto an independent inode via dst_tmp_path -> dst_path. */
static int room_file_copy_atomic(const char *src_path, const char *dst_path, const char *dst_tmp_path)
{
    uint8 buf[16384];
    int in_fd, out_fd, ok = 1;
    ssize_t n;

    in_fd = open(src_path, O_RDONLY);
    if (in_fd < 0) return 0;
    out_fd = open(dst_tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0)
    {
        close(in_fd);
        return 0;
    }
    for (;;)
    {
        n = read(in_fd, buf, sizeof buf);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (n == 0) break;
        {
            size_t off = 0;
            while (off < (size_t)n)
            {
                ssize_t w = write(out_fd, buf + off, (size_t)n - off);
                if (w < 0)
                {
                    if (errno == EINTR) continue;
                    ok = 0;
                    break;
                }
                if (w == 0) { ok = 0; break; }
                off += (size_t)w;
            }
            if (!ok) break;
        }
    }
    close(in_fd);
    if (ok) ok = (fsync(out_fd) == 0);
    ok = (close(out_fd) == 0) && ok;
    if (!ok || rename(dst_tmp_path, dst_path) != 0)
    {
        unlink(dst_tmp_path);
        return 0;
    }
    return room_fsync_dir(dst_path);
}

/* Two-generation atomic commit:
   1. Write + fsync new snapshot to <path>.tmp.
   2. If rotate_prev and <path> exists, copy <path> onto an independent inode
      at <path>.prev (via <path>.prev.tmp + fsync + rename + dir fsync).
   3. Atomically rename <path>.tmp over <path> + dir fsync.
   If any step fails, existing <path> and <path>.prev remain untouched. */
static int room_save_commit(const char *path, const uint8 *bytes, uint64 size, int rotate_prev)
{
    char tmp_path[512], prev_path[512], prev_tmp_path[512];
    struct stat st;
    if (!path || !path[0] || !bytes || size == 0u || size > SAVE_BUFFER_BYTES) return 0;
    if ((size_t)snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path) >= sizeof tmp_path ||
        (size_t)snprintf(prev_path, sizeof prev_path, "%s.prev", path) >= sizeof prev_path ||
        (size_t)snprintf(prev_tmp_path, sizeof prev_tmp_path, "%s.prev.tmp", path) >= sizeof prev_tmp_path)
        return 0;

    if (!room_file_write_fsync(tmp_path, bytes, size)) return 0;
    if (rotate_prev && stat(path, &st) == 0 && st.st_size > 0)
    {
        if (!room_file_copy_atomic(path, prev_path, prev_tmp_path))
        {
            unlink(tmp_path);
            return 0;
        }
    }
    if (rename(tmp_path, path) != 0)
    {
        unlink(tmp_path);
        return 0;
    }
    return room_fsync_dir(path);
}

static int room_quarantine_file(const char *path, char *out_path, size_t out_cap)
{
    unsigned long long ts = (unsigned long long)time(NULL);
    unsigned attempt;
    for (attempt = 0u; attempt < 100u; attempt++)
    {
        struct stat st;
        int n;
        if (attempt == 0u)
            n = snprintf(out_path, out_cap, "%s.corrupt.%llu", path, ts);
        else
            n = snprintf(out_path, out_cap, "%s.corrupt.%llu.%u", path, ts, attempt);
        if (n < 0 || (size_t)n >= out_cap) return 0;
        if (lstat(out_path, &st) != 0 && errno == ENOENT)
        {
            if (rename(path, out_path) != 0) return 0;
            room_fsync_dir(path);
            return 1;
        }
    }
    return 0;
}

static int room_world_invariants_valid(const GameState *g, char *reason, size_t reason_cap)
{
    const RunState *r = g->run;
    uint32 i;
    const uint8 *tiles = (const uint8 *)g->tiles;
    if (r->frame_open != 0u)
    {
        snprintf(reason, reason_cap, "incomplete frame (frame_open=%u)", (unsigned)r->frame_open);
        return 0;
    }
    if (r->floor < 1u)
    {
        snprintf(reason, reason_cap, "invalid floor %u", r->floor);
        return 0;
    }
    if (r->enemy_count > ENEMY_MAX)
    {
        snprintf(reason, reason_cap, "enemy_count %u exceeds max %u", r->enemy_count, (unsigned)ENEMY_MAX);
        return 0;
    }
    if (r->pickup_count > PICKUP_MAX)
    {
        snprintf(reason, reason_cap, "pickup_count %u exceeds max %u", r->pickup_count, (unsigned)PICKUP_MAX);
        return 0;
    }
    if (r->level < 1u || r->level > LEVEL_CAP)
    {
        snprintf(reason, reason_cap, "invalid level %u", r->level);
        return 0;
    }
    if (r->weapon >= WEAPON_COUNT || r->hotbar_index >= HOTBAR_COUNT)
    {
        snprintf(reason, reason_cap, "invalid weapon/hotbar (%u/%u)", r->weapon, r->hotbar_index);
        return 0;
    }
    if (r->portal_x < 0 || r->portal_x > WORLD_WIDTH - 2 || r->portal_y < 0 || r->portal_y > WORLD_HEIGHT - 3)
    {
        snprintf(reason, reason_cap, "portal out of bounds (%d,%d)", r->portal_x, r->portal_y);
        return 0;
    }
    if (!isfinite(r->run_time) || r->run_time < 0.0f || !isfinite(r->spawn_timer))
    {
        snprintf(reason, reason_cap, "non-finite run timers");
        return 0;
    }
    for (i = 0; i < WORLD_WIDTH; i++)
    {
        if (g->surface_y[i] < 0 || g->surface_y[i] >= WORLD_HEIGHT)
        {
            snprintf(reason, reason_cap, "surface_y[%u]=%d out of bounds", i, g->surface_y[i]);
            return 0;
        }
    }
    for (i = 0; i < (uint32)(WORLD_WIDTH * WORLD_HEIGHT); i++)
    {
        if (tiles[i] >= TK_COUNT)
        {
            snprintf(reason, reason_cap, "invalid tile kind %u at index %u", (unsigned)tiles[i], i);
            return 0;
        }
    }
    for (i = 0; i < r->enemy_count; i++)
    {
        const Enemy *e = &g->enemies[i];
        if (e->kind >= EK_COUNT || !isfinite(e->x) || !isfinite(e->y) || !isfinite(e->vx) || !isfinite(e->vy) ||
            !(fabsf(e->x) < 2000.0f && fabsf(e->y) < 2000.0f))
        {
            snprintf(reason, reason_cap, "invalid enemy[%u] (kind=%u)", i, (unsigned)e->kind);
            return 0;
        }
    }
    for (i = 0; i < r->pickup_count; i++)
    {
        const Pickup *p = &g->pickups[i];
        if (p->item >= ITEM_COUNT || !isfinite(p->x) || !isfinite(p->y) || !isfinite(p->vx) || !isfinite(p->vy) ||
            !(fabsf(p->x) < 2000.0f && fabsf(p->y) < 2000.0f))
        {
            snprintf(reason, reason_cap, "invalid pickup[%u] (item=%u)", i, (unsigned)p->item);
            return 0;
        }
    }
    return 1;
}

static RoomLoadResult room_save_inspect(const char *path, GameState *scratch, uint64 *buf,
                                        uint64 *size_out, char *reason, size_t reason_cap)
{
    FILE *file;
    long length;
    size_t nread = 0;
    MarshalHandleHeader *view;
    MarshalAccessReturnCode ver_code, w_code, h_code;
    uint32 ver, w, h, bad, misaligned = 0u;
    uint8 *found[SA_COUNT];
    uint64 stored, computed;

    *size_out = 0u;
    reason[0] = '\0';
    file = fopen(path, "rb");
    if (!file)
    {
        if (errno == ENOENT)
        {
            snprintf(reason, reason_cap, "missing");
            return ROOM_LOAD_MISSING;
        }
        snprintf(reason, reason_cap, "open failed: %s", strerror(errno));
        return ROOM_LOAD_CORRUPT;
    }
    length = (fseek(file, 0, SEEK_END) == 0) ? ftell(file) : -1;
    if (length <= 0 || (unsigned long)length > SAVE_BUFFER_BYTES || fseek(file, 0, SEEK_SET) != 0)
    {
        fclose(file);
        snprintf(reason, reason_cap, "invalid file length (%ld bytes)", length);
        return ROOM_LOAD_CORRUPT;
    }
    nread = fread(buf, 1, (size_t)length, file);
    fclose(file);
    if (nread != (size_t)length)
    {
        snprintf(reason, reason_cap, "short read (%zu of %ld bytes)", nread, length);
        return ROOM_LOAD_CORRUPT;
    }
    view = marshal_handle_create_static(&scratch->save_view, (uint8 *)buf, (size_t)length, MARSHAL_VL_VERIFY_SILENT);
    if (!view)
    {
        snprintf(reason, reason_cap, "invalid Marshal header or truncated payload");
        return ROOM_LOAD_CORRUPT;
    }
    ver = marshal_uint32_root_get(view, "save_version", 0u, &ver_code);
    w = marshal_uint32_root_get(view, "world_width", 0u, &w_code);
    h = marshal_uint32_root_get(view, "world_height", 0u, &h_code);
    if (ver_code != MARSHAL_ARC_SUCCESS || w_code != MARSHAL_ARC_SUCCESS || h_code != MARSHAL_ARC_SUCCESS)
    {
        snprintf(reason, reason_cap, "missing save metadata root members");
        return ROOM_LOAD_CORRUPT;
    }
    if (ver != SAVE_VERSION)
    {
        snprintf(reason, reason_cap, "incompatible save_version %u (expected %u)", ver, SAVE_VERSION);
        return ROOM_LOAD_INCOMPATIBLE;
    }
    if (w != WORLD_WIDTH || h != WORLD_HEIGHT)
    {
        snprintf(reason, reason_cap, "incompatible world dimensions %ux%u (expected %ux%u)",
                 w, h, (unsigned)WORLD_WIDTH, (unsigned)WORLD_HEIGHT);
        return ROOM_LOAD_INCOMPATIBLE;
    }
    bad = save_view_find(view, found, &misaligned);
    if (bad != SA_COUNT)
    {
        snprintf(reason, reason_cap, "incompatible layout at array '%s' (misaligned=%u)",
                 SAVE_ARRAYS[bad].name, misaligned);
        return ROOM_LOAD_INCOMPATIBLE;
    }
    if (!save_bind(scratch, (uint8 *)buf, (uint64)length))
    {
        snprintf(reason, reason_cap, "save_bind failed");
        return ROOM_LOAD_CORRUPT;
    }
    stored = scratch->run->checksum;
    if (stored == 0u)
    {
        snprintf(reason, reason_cap, "missing snapshot checksum (0)");
        return ROOM_LOAD_CORRUPT;
    }
    scratch->run->checksum = 0u;
    computed = snapshot_checksum((const uint8 *)buf, (uint64)length);
    scratch->run->checksum = stored;
    if (computed != stored)
    {
        snprintf(reason, reason_cap, "checksum mismatch (stored 0x%016llx != computed 0x%016llx)",
                 (unsigned long long)stored, (unsigned long long)computed);
        return ROOM_LOAD_CORRUPT;
    }
    if (!room_world_invariants_valid(scratch, reason, reason_cap))
        return ROOM_LOAD_CORRUPT;
    *size_out = (uint64)length;
    return ROOM_LOAD_OK;
}

static void room_stamp_and_checksum(uint8 *bytes, uint64 size, uint64 run_offset, uint64 checksum_offset, int clean_exit)
{
    uint64 zero = 0u, checksum;
    RunState *r = (RunState *)(bytes + run_offset);
    r->clean_exit = (uint8)(clean_exit ? 1u : 0u);
    r->frame_open = 0u;
    r->mine_x = -1;
    r->mine_y = -1;
    r->mine_progress = 0.0f;
    if (checksum_offset + 8u <= size)
    {
        memcpy(bytes + checksum_offset, &zero, 8u);
        checksum = snapshot_checksum(bytes, size);
        memcpy(bytes + checksum_offset, &checksum, 8u);
    }
}

static void *room_saver_thread(void *unused)
{
    (void)unused;
    for (;;)
    {
        uint64 t0, elapsed;
        int ok;
        pthread_mutex_lock(&saver.lock);
        while (!saver.busy && !saver.quit) pthread_cond_wait(&saver.wake, &saver.lock);
        if (!saver.busy)
        {
            pthread_mutex_unlock(&saver.lock);
            break;
        }
        pthread_mutex_unlock(&saver.lock);

        t0 = room_now_us();
        ok = room_save_commit(saver.path, saver.bytes, saver.size, 1);
        elapsed = room_now_us() - t0;
        if (!ok)
            fprintf(stderr, "[room] ERROR: failed to persist world snapshot to %s (%s)\n",
                    saver.path, strerror(errno));

        pthread_mutex_lock(&saver.lock);
        if (ok)
        {
            saver.writes_ok++;
            saver.last_save_us = (uint32)elapsed;
        }
        else
        {
            saver.writes_failed++;
            saver.retry_needed = 1;
        }
        saver.busy = 0;
        pthread_cond_broadcast(&saver.wake);
        pthread_mutex_unlock(&saver.lock);
    }
    return NULL;
}

static int room_saver_start(const char *path)
{
    memset(&saver, 0, sizeof saver);
    if (pthread_mutex_init(&saver.lock, NULL) != 0) return 0;
    if (pthread_cond_init(&saver.wake, NULL) != 0)
    {
        pthread_mutex_destroy(&saver.lock);
        return 0;
    }
    saver.bytes = (uint8 *)malloc(SAVE_BUFFER_BYTES);
    if (!saver.bytes)
    {
        pthread_cond_destroy(&saver.wake);
        pthread_mutex_destroy(&saver.lock);
        return 0;
    }
    saver.capacity = SAVE_BUFFER_BYTES;
    snprintf(saver.path, sizeof saver.path, "%s", path);
    if (pthread_create(&saver.thread, NULL, room_saver_thread, NULL) != 0)
    {
        free(saver.bytes);
        saver.bytes = NULL;
        pthread_cond_destroy(&saver.wake);
        pthread_mutex_destroy(&saver.lock);
        return 0;
    }
    saver.running = 1;
    return 1;
}

static int room_saver_queue(int clean_exit)
{
    uint64 run_off, chk_off;
    int accepted = 0;
    if (!save_enabled || !saver.running || !room.save_bytes || !room.save_size || room.save_size > saver.capacity)
        return 0;
    run_off = (uint64)((uint8 *)room.run - room.save_bytes);
    chk_off = (uint64)((uint8 *)&room.run->checksum - room.save_bytes);
    pthread_mutex_lock(&saver.lock);
    if (saver.retry_needed)
    {
        world_dirty = 1;
        saver.retry_needed = 0;
    }
    if (!saver.busy)
    {
        memcpy(saver.bytes, room.save_bytes, (size_t)room.save_size);
        saver.size = room.save_size;
        saver.checksum_offset = chk_off;
        room_stamp_and_checksum(saver.bytes, saver.size, run_off, chk_off, clean_exit);
        saver.busy = 1;
        accepted = 1;
        pthread_cond_signal(&saver.wake);
    }
    pthread_mutex_unlock(&saver.lock);
    return accepted;
}

static int room_save_sync(int clean_exit)
{
    uint64 run_off, chk_off, t0, elapsed;
    int ok;
    if (!save_enabled || !room.save_bytes || !room.save_size) return 0;
    run_off = (uint64)((uint8 *)room.run - room.save_bytes);
    chk_off = (uint64)((uint8 *)&room.run->checksum - room.save_bytes);
    if (saver.running)
    {
        pthread_mutex_lock(&saver.lock);
        while (saver.busy) pthread_cond_wait(&saver.wake, &saver.lock);
        memcpy(saver.bytes, room.save_bytes, (size_t)room.save_size);
        saver.size = room.save_size;
        room_stamp_and_checksum(saver.bytes, saver.size, run_off, chk_off, clean_exit);
        t0 = room_now_us();
        ok = room_save_commit(saver.path, saver.bytes, saver.size, 1);
        elapsed = room_now_us() - t0;
        if (ok)
        {
            saver.writes_ok++;
            saver.last_save_us = (uint32)elapsed;
            saver.retry_needed = 0;
        }
        else
        {
            saver.writes_failed++;
            saver.retry_needed = 1;
        }
        pthread_mutex_unlock(&saver.lock);
    }
    else
    {
        uint8 *buf = (uint8 *)malloc((size_t)room.save_size);
        if (!buf) return 0;
        memcpy(buf, room.save_bytes, (size_t)room.save_size);
        room_stamp_and_checksum(buf, room.save_size, run_off, chk_off, clean_exit);
        t0 = room_now_us();
        ok = room_save_commit(configured_save_path, buf, room.save_size, 0);
        elapsed = room_now_us() - t0;
        free(buf);
        if (ok)
        {
            stats.saves_written++;
            stats.last_save_us = (uint32)elapsed;
        }
        else
        {
            stats.save_failures++;
        }
    }
    if (ok)
    {
        world_dirty = 0;
        if (clean_exit) clean_saved = 1;
    }
    else
    {
        fprintf(stderr, "[room] ERROR: synchronous save to %s failed (%s)\n",
                configured_save_path, strerror(errno));
    }
    return ok;
}

static void room_saver_stop(void)
{
    if (!saver.running) return;
    pthread_mutex_lock(&saver.lock);
    saver.quit = 1;
    pthread_cond_broadcast(&saver.wake);
    pthread_mutex_unlock(&saver.lock);
    pthread_join(saver.thread, NULL);
    stats.saves_written = saver.writes_ok;
    stats.save_failures = saver.writes_failed;
    stats.last_save_us = saver.last_save_us;
    free(saver.bytes);
    saver.bytes = NULL;
    saver.capacity = 0u;
    saver.running = 0;
    pthread_cond_destroy(&saver.wake);
    pthread_mutex_destroy(&saver.lock);
}

static void room_try_checkpoint(double now)
{
    if (!save_enabled || !saver.running) return;
    if (room_saver_queue(0))
    {
        world_dirty = 0;
        clean_saved = 0;
        last_save_time = now;
    }
}

static void room_unlink_if_exists(const char *path, const char *label)
{
    struct stat st;
    if (lstat(path, &st) == 0)
    {
        fprintf(stderr, "[room] removing stale interrupted temp file (%s): %s\n", label, path);
        unlink(path);
    }
}

uint32 room_schema(void) { return DELVE_SCHEMA; }
uint32 room_input_size(void) { return (uint32)sizeof(Command); }
uint32 room_frame_size(void) { return (uint32)sizeof(NetFrame); }
uint32 room_packet_max(void) { return WW_PACKET_MAX; }
uint32 room_limit(void) { return (uint32)guest_limit; }
uint32 room_max_limit(void) { return ROOM_MAX_GUESTS; }
uint32 room_wire_flags(void) { return configured_wire_flags; }

int room_set_limit(unsigned limit)
{
    if (started || limit < 1u || limit > ROOM_MAX_GUESTS) return 0;
    guest_limit = limit;
    return 1;
}

int room_set_wire_flags(uint32 flags)
{
    if (started || (flags & ~(ROOM_WIRE_SPATIAL | ROOM_WIRE_COMPRESS)) != 0u) return 0;
    configured_wire_flags = flags;
    return 1;
}

int room_set_session_full(unsigned i, int full)
{
    if (!started || i >= guest_limit) return 0;
    if (built_in ? !sessions[i].session_id : !sessions[i].peer) return 0;
    sessions[i].full_world = (uint8)(full ? 1u : 0u);
    return 1;
}

int room_decode_packet(void *replica_out, uint32 *slot_out, uint32 *tick_out,
                       uint32 *count_out, uint16 *flags_out, int has_baseline,
                       const void *pkt, uint32 len)
{
    return ww_decode_packet((NetFrame *)replica_out, slot_out, tick_out,
                            count_out, flags_out, has_baseline,
                            (const uint8 *)pkt, len);
}

int room_set_save_path(const char *path)
{
    if (started) return 0;
    if (!path || !path[0])
    {
        configured_save_path[0] = '\0';
        return 1;
    }
    if (strlen(path) > ROOM_SAVE_PATH_MAX) return 0;
    snprintf(configured_save_path, sizeof configured_save_path, "%s", path);
    return 1;
}

int room_set_save_interval(double seconds)
{
    if (started || !isfinite(seconds) || seconds < 0.1 || seconds > 3600.0) return 0;
    configured_save_interval = seconds;
    return 1;
}

int room_save_now(void)
{
    if (!started || !built_in || !save_enabled) return 0;
    return room_save_sync(0);
}

void room_stats(RoomStats *out)
{
    if (!out) return;
    *out = stats;
    if (saver.running)
    {
        pthread_mutex_lock(&saver.lock);
        out->saves_written = saver.writes_ok;
        out->save_failures = saver.writes_failed;
        out->last_save_us = saver.last_save_us;
        pthread_mutex_unlock(&saver.lock);
    }
}

void room_stop(void)
{
    unsigned i;
    if (started && built_in && save_enabled)
    {
        if (saver.running)
        {
            pthread_mutex_lock(&saver.lock);
            while (saver.busy) pthread_cond_wait(&saver.wake, &saver.lock);
            if (saver.retry_needed)
            {
                world_dirty = 1;
                saver.retry_needed = 0;
            }
            pthread_mutex_unlock(&saver.lock);
        }
        if (world_dirty) room_save_sync(1);
    }
    room_saver_stop();
    for (i = 0; i < ROOM_MAX_GUESTS; ++i)
    {
        if (sessions[i].peer) ms_close(sessions[i].peer);
        free(sessions[i].previous);
    }
    memset(sessions, 0, sizeof sessions);
    free(snap_frame);
    snap_frame = NULL;
    free(prev_tiles);
    prev_tiles = NULL;
    free(chunk_rle_data);
    chunk_rle_data = NULL;
    free(cell_arena);
    cell_arena = NULL;
    prev_tiles_valid = 0;
    prev_tiles_epoch = 0u;
    memset(chunk_rev, 0, sizeof chunk_rev);
    memset(chunk_rle_valid, 0, sizeof chunk_rle_valid);
    memset(chunk_rle_len, 0, sizeof chunk_rle_len);
    tile_edit_seq = 0u;
    prev_globals_valid = 0;
    globals_rev = 0u;
    cell_arena_used = 0u;
    memset(cell_blob_valid, 0, sizeof cell_blob_valid);
    snap_warden_count = 0u;
    snap_total_players = 0u;
    upstream = NULL;
    port = 0;
    save_enabled = 0;
    world_dirty = 0;
    clean_saved = 0;
    last_save_time = -1.0;
    prev_active = 0;
    prev_floor = 0;
    started = 0;
    built_in = 0;
    explicit_snapshots = 0;
    sim_tick = 0;
    snap_tick = 0;
    memset(&stats, 0, sizeof stats);
}

static int room_load_or_create_persistent(void)
{
    char prev_path[512], tmp_path[512], prev_tmp_path[512], quarantine_path[512];
    char primary_reason[256], prev_reason[256];
    uint64 *load_buf = NULL;
    GameState *scratch = NULL;
    uint64 loaded_size = 0u;
    RoomLoadResult primary_res, prev_res;
    int ok = 0;

    snprintf(prev_path, sizeof prev_path, "%s.prev", configured_save_path);
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", configured_save_path);
    snprintf(prev_tmp_path, sizeof prev_tmp_path, "%s.prev.tmp", configured_save_path);

    load_buf = (uint64 *)calloc(SAVE_BUFFER_BYTES / 8u, sizeof(uint64));
    scratch = (GameState *)calloc(1u, sizeof(GameState));
    if (!load_buf || !scratch) goto cleanup;

    primary_res = room_save_inspect(configured_save_path, scratch, load_buf, &loaded_size,
                                    primary_reason, sizeof primary_reason);
    if (primary_res == ROOM_LOAD_OK)
    {
        memcpy(room.save_buffer, load_buf, (size_t)loaded_size);
        if (!save_bind(&room, (uint8 *)room.save_buffer, loaded_size)) goto cleanup;
        room_unlink_if_exists(tmp_path, "latest .tmp");
        room_unlink_if_exists(prev_tmp_path, "backup .prev.tmp");
        fprintf(stderr, "[room] loaded saved world %s (seed=%u floor=%u gold=%u seals=%u gear=0x%x kills=%u)\n",
                configured_save_path, room.run->run_seed, room.run->floor, room.run->gold,
                room.run->seals, room.run->gear, room.run->kills);
        ok = 1;
        goto cleanup;
    }
    if (primary_res == ROOM_LOAD_INCOMPATIBLE)
    {
        fprintf(stderr,
                "[room] REFUSING TO START: %s is incompatible (%s). "
                "Existing save left untouched; archive or migrate it explicitly.\n",
                configured_save_path, primary_reason);
        goto cleanup;
    }

    /* Primary is either MISSING or CORRUPT: check <path>.prev before deciding. */
    prev_res = room_save_inspect(prev_path, scratch, load_buf, &loaded_size,
                                 prev_reason, sizeof prev_reason);
    if (primary_res == ROOM_LOAD_MISSING && prev_res == ROOM_LOAD_MISSING)
    {
        room_unlink_if_exists(tmp_path, "orphaned .tmp");
        room_unlink_if_exists(prev_tmp_path, "orphaned .prev.tmp");
        if (!save_layout_create(&room, 1)) goto cleanup;
        room.run->rng_state = (uint32)time(NULL) | 1u;
        run_start(&room, &rules);
        room.run->boot_hash = save_boot_hash();
        room.run->clean_exit = 0u;
        room.run->frame_open = 0u;
        save_enabled = 1;
        if (!room_save_sync(0))
        {
            fprintf(stderr, "[room] REFUSING TO START: cannot write initial save %s (%s)\n",
                    configured_save_path, strerror(errno));
            save_enabled = 0;
            goto cleanup;
        }
        fprintf(stderr, "[room] created new persistent world %s (seed=%u floor=%u)\n",
                configured_save_path, room.run->run_seed, room.run->floor);
        ok = 1;
        goto cleanup;
    }
    if (prev_res == ROOM_LOAD_OK)
    {
        if (primary_res == ROOM_LOAD_CORRUPT)
        {
            if (!room_quarantine_file(configured_save_path, quarantine_path, sizeof quarantine_path))
            {
                fprintf(stderr,
                        "[room] REFUSING TO START: latest save %s is damaged (%s) and could not be quarantined (%s)\n",
                        configured_save_path, primary_reason, strerror(errno));
                goto cleanup;
            }
            fprintf(stderr, "[room] WARNING: latest save %s damaged (%s); quarantined to %s\n",
                    configured_save_path, primary_reason, quarantine_path);
        }
        else
        {
            fprintf(stderr, "[room] WARNING: latest save %s missing; recovering from %s\n",
                    configured_save_path, prev_path);
        }
        if (!room_file_copy_atomic(prev_path, configured_save_path, tmp_path))
        {
            fprintf(stderr, "[room] REFUSING TO START: failed to restore %s from %s (%s)\n",
                    configured_save_path, prev_path, strerror(errno));
            goto cleanup;
        }
        room_unlink_if_exists(prev_tmp_path, "stale .prev.tmp");
        memcpy(room.save_buffer, load_buf, (size_t)loaded_size);
        if (!save_bind(&room, (uint8 *)room.save_buffer, loaded_size)) goto cleanup;
        stats.recovered_from_prev = 1u;
        fprintf(stderr, "[room] RECOVERED world from %s (seed=%u floor=%u gold=%u seals=%u gear=0x%x kills=%u)\n",
                prev_path, room.run->run_seed, room.run->floor, room.run->gold,
                room.run->seals, room.run->gear, room.run->kills);
        ok = 1;
        goto cleanup;
    }

    fprintf(stderr,
            "[room] REFUSING TO START: %s (%s) and fallback %s (%s) are unusable. "
            "Existing files left untouched; restore a known-good backup or move them aside explicitly.\n",
            configured_save_path, primary_reason, prev_path, prev_reason);

cleanup:
    free(scratch);
    free(load_buf);
    return ok;
}

int room_start(const char *remote, uint16_t number, int peaceful)
{
    room_stop();
    if (guest_limit < 1u || guest_limit > ROOM_MAX_GUESTS) return 0;
    stats.limit = (uint32)guest_limit;
    stats.wire_flags = configured_wire_flags;
    if (remote)
    {
        if (configured_save_path[0])
        {
            fprintf(stderr, "[room] REFUSING TO START: --save cannot be combined with --upstream (native host owns the save)\n");
            return 0;
        }
        snprintf(address, sizeof address, "%s", remote);
        upstream = address;
        port = number;
        built_in = 0;
        started = 1;
        return 1;
    }
    snap_frame = (NetFrame *)calloc(1u, sizeof(NetFrame));
    prev_tiles = (uint8 (*)[WORLD_WIDTH])calloc((size_t)WORLD_HEIGHT, WORLD_WIDTH);
    chunk_rle_data = (uint8 (*)[WW_CHUNK_RLE_MAX])calloc(WW_CHUNK_COUNT, WW_CHUNK_RLE_MAX);
    cell_arena = (uint8 *)malloc(ROOM_CELL_ARENA_BYTES);
    if (!snap_frame || !prev_tiles || !chunk_rle_data || !cell_arena)
    {
        room_stop();
        return 0;
    }
    MarshalHandleHeader *h = config_create_default();
    if (peaceful) marshal_real32_root_set(h, "enemy_spawn_rate", 0);
    rules = config_read(h);
    marshal_handle_free(h);
    memset(&room, 0, sizeof room);
    game_state_init(&room, &rules);
    if (configured_save_path[0])
    {
        if (!room_load_or_create_persistent())
        {
            room_stop();
            return 0;
        }
        room.run->boot_hash = save_boot_hash();
        room.run->clean_exit = 0u;
        room.run->frame_open = 0u;
        room.run->mode = GM_PLAYING;
        room.run->mine_x = -1;
        room.run->mine_y = -1;
        room.run->mine_progress = 0.0f;
        room.run->show_help = 0u;
        room.bolt_count = 0u;
        room.particle_count = 0u;
        player_reset_at_spawn(&room, room.player, 0u);
        room.player->health = health_limit(room.run, &rules);
        save_enabled = 1;
        if (!room_saver_start(configured_save_path))
        {
            save_enabled = 0;
            room_stop();
            return 0;
        }
        if (stats.saves_written > 0u)
        {
            pthread_mutex_lock(&saver.lock);
            saver.writes_ok = stats.saves_written;
            saver.last_save_us = stats.last_save_us;
            pthread_mutex_unlock(&saver.lock);
        }
    }
    else
    {
        if (!save_layout_create(&room, 1))
        {
            room_stop();
            return 0;
        }
        room.run->rng_state = (uint32)time(NULL) | 1u;
        run_start(&room, &rules);
        save_enabled = 0;
    }
    room.net.stream = NULL;
    room.net.dedicated = 1;
    world_dirty = 0;
    clean_saved = 0;
    last_save_time = -1.0;
    prev_active = 0;
    prev_floor = room.run->floor;
    built_in = 1;
    started = 1;
    return 1;
}

/* Borrowed until the next room call. Capture even when the room is asleep;
   joining a synthetic guest would advance the world being migrated. */
const NetFrame *room_export_frame(void)
{
    if (!started || !built_in) return NULL;
    network_capture_frame(&room, &rules);
    return &room.net.frame;
}

/* Exports a validated NetFrame (e.g. captured from a running legacy gateway)
   into a fresh Marshal v4 world file for zero-reset migration. Never overwrites
   an existing target file or its .prev backup. */
int room_export_save_from_frame(const char *path, const void *frame_bytes, uint32 frame_size)
{
    char prev_path[512];
    struct stat st;
    const NetFrame *f;
    GameState *tmp = NULL;
    GameConfig cfg;
    MarshalHandleHeader *h;
    uint64 run_off, chk_off;
    int ok = 0;

    if (!path || !path[0] || strlen(path) > ROOM_SAVE_PATH_MAX ||
        !frame_bytes || frame_size != (uint32)sizeof(NetFrame))
        return 0;
    f = (const NetFrame *)frame_bytes;
    if (!frame_valid(f)) return 0;

    snprintf(prev_path, sizeof prev_path, "%s.prev", path);
    if (lstat(path, &st) == 0 || lstat(prev_path, &st) == 0)
    {
        fprintf(stderr, "[room] REFUSING TO EXPORT: destination %s (or .prev) already exists\n", path);
        return 0;
    }

    tmp = (GameState *)calloc(1u, sizeof(GameState));
    if (!tmp) return 0;
    h = config_create_default();
    cfg = config_read(h);
    marshal_handle_free(h);
    game_state_init(tmp, &cfg);
    if (!save_layout_create(tmp, 1)) goto cleanup;

    tmp->run->boot_hash = save_boot_hash();
    tmp->run->run_seed = f->seed;
    tmp->run->floor = f->floor;
    tmp->run->rng_state = (f->seed ^ (f->floor * 0x9e3779b9u) ^ f->kills ^ (uint32)(f->run_time * 60.0f)) | 1u;
    tmp->run->gold = f->gold;
    tmp->run->kills = f->kills;
    tmp->run->best_score = 0u;
    tmp->run->hotbar_index = 0u;
    tmp->run->enemy_count = f->enemy_count;
    tmp->run->pickup_count = f->pickup_count;
    memcpy(tmp->run->inventory, f->inventory, sizeof tmp->run->inventory);
    tmp->run->portal_x = f->portal_x;
    tmp->run->portal_y = f->portal_y;
    tmp->run->mine_x = -1;
    tmp->run->mine_y = -1;
    tmp->run->run_time = f->run_time;
    tmp->run->spawn_timer = 2.0f;
    tmp->run->portal_flash = 0.0f;
    tmp->run->mine_progress = 0.0f;
    tmp->run->mode = GM_PLAYING;
    tmp->run->show_help = 0u;
    tmp->run->touch_place = 0u;
    tmp->run->level = f->level;
    tmp->run->xp = f->xp;
    tmp->run->seals = f->seals;
    tmp->run->weapon = BLADE;
    tmp->run->gear = f->gear;
    tmp->run->tonics = f->tonics;
    tmp->run->wardens = f->wardens;
    memcpy(tmp->enemies, f->enemies, (size_t)f->enemy_count * sizeof(Enemy));
    memcpy(tmp->pickups, f->pickups, (size_t)f->pickup_count * sizeof(Pickup));
    memcpy(tmp->surface_y, f->surface_y, sizeof f->surface_y);
    memcpy(tmp->tiles, f->tiles, sizeof f->tiles);
    player_reset_at_spawn(tmp, tmp->player, 0u);
    tmp->player->health = health_limit(tmp->run, &cfg);

    {
        char reason[128];
        if (!room_world_invariants_valid(tmp, reason, sizeof reason))
        {
            fprintf(stderr, "[room] export validation failed: %s\n", reason);
            goto cleanup;
        }
    }
    run_off = (uint64)((uint8 *)tmp->run - tmp->save_bytes);
    chk_off = (uint64)((uint8 *)&tmp->run->checksum - tmp->save_bytes);
    room_stamp_and_checksum(tmp->save_bytes, tmp->save_size, run_off, chk_off, 1);
    ok = room_save_commit(path, tmp->save_bytes, tmp->save_size, 0);

cleanup:
    free(tmp);
    return ok;
}

int room_join(void)
{
    unsigned i;
    if (!started) return -1;
    if (!built_in)
    {
        for (i = 0; i < guest_limit; ++i) if (!sessions[i].peer)
        {
            sessions[i].previous = (NetFrame *)calloc(1, sizeof(NetFrame));
            if (!sessions[i].previous) return -1;
            sessions[i].peer = ms_open(upstream, port, DELVE_SCHEMA, sizeof(NetFrame), sizeof(Command), DELVE_PLAYERS);
            if (!sessions[i].peer)
            {
                free(sessions[i].previous);
                sessions[i].previous = NULL;
                return -1;
            }
            sessions[i].last_tick = 0;
            sessions[i].input = (Command){0};
            sessions[i].seen = 0;
            sessions[i].has_input = 0;
            return (int)i;
        }
        return -1;
    }
    for (i = 0; i < guest_limit; ++i) if (!sessions[i].session_id)
    {
        next_session_id++;
        if (!next_session_id) next_session_id = 1u;
        sessions[i].session_id = next_session_id;
        sessions[i].joined_after_tick = sim_tick;
        sessions[i].last_tick = 0;
        sessions[i].input = (Command){0};
        sessions[i].seen = 0;
        sessions[i].has_input = 0;
        return (int)i;
    }
    return -1;
}

void room_leave(unsigned i)
{
    if (i >= guest_limit) return;
    if (!built_in)
    {
        ms_close(sessions[i].peer);
        free(sessions[i].previous);
    }
    memset(&sessions[i], 0, sizeof sessions[i]);
}

int room_command(unsigned i, const void *data, unsigned length, double now)
{
    Command cmd;
    if (!started || i >= guest_limit || !data || length != sizeof cmd) return 0;
    if (built_in ? !sessions[i].session_id : !sessions[i].peer) return 0;
    memcpy(&cmd, data, sizeof cmd);
    if (!isfinite(cmd.aim.x) || !isfinite(cmd.aim.y) || cmd.use > NET_BOW || cmd.weapon >= WEAPON_COUNT ||
        cmd.recipe > RECIPE_COUNT || cmd.slot >= HOTBAR_COUNT || cmd.actions > 3 || cmd.jump > cmd.sequence ||
        cmd.action_tick > cmd.sequence || (sessions[i].has_input && cmd.sequence < sessions[i].input.sequence)) return 0;
    sessions[i].input = cmd;
    sessions[i].seen = now;
    sessions[i].has_input = 1;
    return 1;
}

static uint32 room_local_input(const void *context, uint32 slot, Command *out)
{
    const RoomInputCtx *ctx = (const RoomInputCtx *)context;
    unsigned i;
    if (!slot || slot > guest_limit) return 0;
    i = slot - 1u;
    if (!sessions[i].session_id) return 0;
    if (sessions[i].has_input && ctx->now >= sessions[i].seen && ctx->now - sessions[i].seen < 0.25)
        *out = sessions[i].input;
    else
        memset(out, 0, sizeof *out);
    return sessions[i].session_id;
}

static void room_globals_digest(RoomGlobalsDigest *out, const NetFrame *f)
{
    out->seed = f->seed;
    out->floor = f->floor;
    out->gold = f->gold;
    out->kills = f->kills;
    out->level = f->level;
    out->xp = f->xp;
    out->seals = f->seals;
    out->gear = f->gear;
    out->tonics = f->tonics;
    out->wardens = f->wardens;
    out->portal_x = f->portal_x;
    out->portal_y = f->portal_y;
    out->max_health = f->max_health;
    out->move_speed = f->move_speed;
    out->jump_speed = f->jump_speed;
    out->gravity = f->gravity;
    out->reach = f->reach;
    out->mine_speed = f->mine_speed;
    memcpy(out->inventory, f->inventory, sizeof out->inventory);
}

static void room_snapshot_capture(void)
{
    uint64 t0;
    uint32 i, c;
    RoomGlobalsDigest cur_globals;

    if (!started || !built_in || !sim_tick || sim_tick == snap_tick) return;
    t0 = room_now_us();
    network_capture_frame(&room, &rules);
    memcpy(snap_frame, &room.net.frame, sizeof(NetFrame));
    snap_tick = sim_tick;

    /* 1. Globals digest (send 136-byte globals block only when values change). */
    room_globals_digest(&cur_globals, snap_frame);
    if (!prev_globals_valid || memcmp(&cur_globals, &prev_globals, sizeof cur_globals) != 0)
    {
        prev_globals = cur_globals;
        prev_globals_valid = 1;
        globals_rev++;
        if (!globals_rev) globals_rev = 1u;
    }

    /* 2. Terrain diff ONCE per snapshot (~16 us via 64-bit word scan). */
    if (!prev_tiles_valid || prev_tiles_epoch != snap_frame->epoch)
    {
        memcpy(prev_tiles, snap_frame->tiles, (size_t)WORLD_HEIGHT * WORLD_WIDTH);
        prev_tiles_valid = 1;
        prev_tiles_epoch = snap_frame->epoch;
        tile_edit_seq = 1u;
        for (c = 0u; c < WW_CHUNK_COUNT; c++)
        {
            chunk_rev[c] = 1u;
            chunk_rle_valid[c] = 0u;
        }
    }
    else
    {
        const uint8 *cur_p = (const uint8 *)snap_frame->tiles;
        uint8 *prv_p = (uint8 *)prev_tiles;
        uint32 total = (uint32)(WORLD_HEIGHT * WORLD_WIDTH);
        uint32 off;
        for (off = 0u; off + 8u <= total; off += 8u)
        {
            uint64 w_cur, w_prv;
            memcpy(&w_cur, cur_p + off, 8u);
            memcpy(&w_prv, prv_p + off, 8u);
            if (w_cur == w_prv) continue;
            {
                uint32 b;
                for (b = 0u; b < 8u; b++)
                {
                    uint32 idx = off + b;
                    uint8 kind = cur_p[idx];
                    if (kind == prv_p[idx]) continue;
                    prv_p[idx] = kind;
                    {
                        uint32 tx = idx % (uint32)WORLD_WIDTH;
                        uint32 ty = idx / (uint32)WORLD_WIDTH;
                        uint32 cid = ww_chunk_index((int32)tx, (int32)ty);
                        tile_edit_seq++;
                        if (tile_edit_seq < 2u) tile_edit_seq = 2u;
                        tile_log[tile_edit_seq % ROOM_TILE_LOG].seq = tile_edit_seq;
                        tile_log[tile_edit_seq % ROOM_TILE_LOG].packed = (idx << 4) | (uint32)(kind & 0x0Fu);
                        tile_log[tile_edit_seq % ROOM_TILE_LOG].chunk_id = (uint16)cid;
                        chunk_rev[cid] = tile_edit_seq;
                        chunk_rle_valid[cid] = 0u;
                    }
                }
            }
        }
    }

    /* 3. Build 32x32 spatial index and pre-pack entities ONCE (O(N+E+P+B)). */
    for (c = 0u; c < WW_CHUNK_COUNT; c++)
    {
        cell_guest_head[c] = 0xFFFFu;
        cell_enemy_head[c] = 0xFFFFu;
        cell_pickup_head[c] = 0xFFFFu;
        cell_bolt_head[c] = 0xFFFFu;
    }
    snap_total_players = 0u;
    for (i = 0u; i <= guest_limit && i < DELVE_PLAYERS; i++)
    {
        const Guest *g = &snap_frame->guests[i];
        if (!g->id) continue;
        snap_total_players++;
        ww_pack_guest(&snap_guests[i], (uint16)i, g);
        c = ww_chunk_index((int32)floorf(g->body.x), (int32)floorf(g->body.y));
        cell_guest_next[i] = cell_guest_head[c];
        cell_guest_head[c] = (uint16)i;
    }
    snap_warden_count = 0u;
    for (i = 0u; i < snap_frame->enemy_count && i < ENEMY_MAX; i++)
    {
        const Enemy *e = &snap_frame->enemies[i];
        ww_pack_enemy(&snap_enemies[i], e);
        c = ww_chunk_index((int32)floorf(e->x), (int32)floorf(e->y));
        cell_enemy_next[i] = cell_enemy_head[c];
        cell_enemy_head[c] = (uint16)i;
        if (e->kind == EK_WARDEN) snap_warden_indices[snap_warden_count++] = (uint16)i;
    }
    for (i = 0u; i < snap_frame->pickup_count && i < PICKUP_MAX; i++)
    {
        const Pickup *p = &snap_frame->pickups[i];
        ww_pack_pickup(&snap_pickups[i], p);
        c = ww_chunk_index((int32)floorf(p->x), (int32)floorf(p->y));
        cell_pickup_next[i] = cell_pickup_head[c];
        cell_pickup_head[c] = (uint16)i;
    }
    for (i = 0u; i < snap_frame->bolt_count && i < ARRAY_COUNT(snap_frame->bolts); i++)
    {
        const Bolt *b = &snap_frame->bolts[i];
        ww_pack_bolt(&snap_bolts[i], b);
        c = ww_chunk_index((int32)floorf(b->at.x), (int32)floorf(b->at.y));
        cell_bolt_next[i] = cell_bolt_head[c];
        cell_bolt_head[c] = (uint16)i;
    }

    /* 4. Reset per-snapshot shared cell entity blob arena. */
    cell_arena_used = 0u;
    memset(cell_blob_valid, 0, sizeof cell_blob_valid);

    stats.last_capture_us = (uint32)(room_now_us() - t0);
    stats.last_encode_us = 0u;
    stats.snapshots++;
    stats.snap_tick = snap_tick;
}

void room_snapshot(void)
{
    explicit_snapshots = 1;
    room_snapshot_capture();
}

void room_tick(double now)
{
    Command idle = {0};
    unsigned i, active = 0;
    if (!started) return;
    if (!built_in)
    {
        for (i = 0; i < guest_limit; ++i) if (sessions[i].peer)
        {
            active++;
            ms_poll(sessions[i].peer, now);
            ms_send(sessions[i].peer, sessions[i].has_input && now >= sessions[i].seen && now - sessions[i].seen < 0.25
                    ? &sessions[i].input : &idle);
        }
        stats.active_sessions = active;
        return;
    }
    for (i = 0; i < guest_limit; ++i) if (sessions[i].session_id) active++;
    stats.active_sessions = active;
    if (!active)
    {
        stats.last_sim_us = 0;
        if (save_enabled)
        {
            if (saver.running)
            {
                pthread_mutex_lock(&saver.lock);
                if (saver.retry_needed) { world_dirty = 1; saver.retry_needed = 0; }
                pthread_mutex_unlock(&saver.lock);
            }
            if (world_dirty && (prev_active > 0u || last_save_time < 0.0 || now - last_save_time >= configured_save_interval))
                room_try_checkpoint(now);
        }
        prev_active = 0u;
        return;
    }
    {
        RoomInputCtx ctx = { now };
        uint64 t0 = room_now_us();
        network_host_step(&room, &rules, idle, guest_limit + 1u, room_local_input, &ctx);
        room.particle_count = 0;
        sim_tick++;
        stats.last_sim_us = (uint32)(room_now_us() - t0);
        stats.sim_ticks++;
        stats.sim_tick = sim_tick;
        world_dirty = 1;
        clean_saved = 0;
    }
    if (save_enabled)
    {
        if (last_save_time < 0.0) last_save_time = now;
        if (room.run->floor != prev_floor)
        {
            prev_floor = room.run->floor;
            room_try_checkpoint(now);
        }
        else if (now >= last_save_time && now - last_save_time >= configured_save_interval)
        {
            room_try_checkpoint(now);
        }
    }
    prev_active = active;
}

static const uint8 *room_chunk_rle_get(uint32 cid, uint16 *len_out)
{
    if (!chunk_rle_valid[cid])
    {
        uint32 n = ww_rle_encode_chunk(chunk_rle_data[cid], WW_CHUNK_RLE_MAX, snap_frame->tiles, cid);
        chunk_rle_len[cid] = (uint16)n;
        chunk_rle_valid[cid] = (uint8)(n > 0u);
    }
    *len_out = chunk_rle_len[cid];
    return chunk_rle_data[cid];
}

/* Obtain shared SoA (+ selective LZ4) entity+guest blob for an AOI cell (or full world). */
static const uint8 *room_entity_blob_get(uint32 center_cell, int full_world,
                                         uint16 *raw_len_out, uint16 *wire_len_out, int *lz4_out)
{
    uint32 key = full_world ? WW_CHUNK_COUNT : center_cell;
    uint64 t0;
    static WwPackedGuest g_list[DELVE_PLAYERS];
    static WwPackedEnemy e_list[ENEMY_MAX];
    static WwPackedPickup p_list[PICKUP_MAX];
    static WwPackedBolt b_list[128];
    uint32 gn = 0u, en = 0u, pn = 0u, bn = 0u;
    uint32 raw_len, wire_len;
    int is_lz4 = 0;
    const uint8 *src_ptr;

    if (cell_blob_valid[key])
    {
        stats.cache_hits++;
        *raw_len_out = cell_blob_raw_len[key];
        *wire_len_out = cell_blob_wire_len[key];
        *lz4_out = (int)cell_blob_lz4[key];
        return cell_arena + cell_blob_off[key];
    }

    t0 = room_now_us();
    stats.cache_misses++;
    stats.encode_calls++;

    if (full_world)
    {
        uint32 i;
        for (i = 0u; i <= guest_limit && i < DELVE_PLAYERS; i++)
            if (snap_frame->guests[i].id) g_list[gn++] = snap_guests[i];
        for (i = 0u; i < snap_frame->enemy_count && i < ENEMY_MAX; i++)
            e_list[en++] = snap_enemies[i];
        for (i = 0u; i < snap_frame->pickup_count && i < PICKUP_MAX; i++)
            p_list[pn++] = snap_pickups[i];
        for (i = 0u; i < snap_frame->bolt_count && i < ARRAY_COUNT(snap_frame->bolts); i++)
            b_list[bn++] = snap_bolts[i];
    }
    else
    {
        int32 pcx = (int32)(center_cell % WW_CHUNK_COLS);
        int32 pcy = (int32)(center_cell / WW_CHUNK_COLS);
        int32 cx0 = pcx - WW_AOI_RX, cx1 = pcx + WW_AOI_RX;
        int32 cy0 = pcy - WW_AOI_RY, cy1 = pcy + WW_AOI_RY;
        int32 cx, cy;
        uint8 enemy_seen[ENEMY_MAX];
        uint32 wi;

        if (cx0 < 0) cx0 = 0;
        if (cx1 >= (int32)WW_CHUNK_COLS) cx1 = (int32)WW_CHUNK_COLS - 1;
        if (cy0 < 0) cy0 = 0;
        if (cy1 >= (int32)WW_CHUNK_ROWS) cy1 = (int32)WW_CHUNK_ROWS - 1;
        if (snap_warden_count) memset(enemy_seen, 0, sizeof enemy_seen);

        for (cy = cy0; cy <= cy1; cy++)
        {
            for (cx = cx0; cx <= cx1; cx++)
            {
                uint32 cid = (uint32)cy * WW_CHUNK_COLS + (uint32)cx;
                uint16 idx;
                for (idx = cell_guest_head[cid]; idx != 0xFFFFu; idx = cell_guest_next[idx])
                    g_list[gn++] = snap_guests[idx];
                for (idx = cell_enemy_head[cid]; idx != 0xFFFFu; idx = cell_enemy_next[idx])
                {
                    e_list[en++] = snap_enemies[idx];
                    if (snap_warden_count) enemy_seen[idx] = 1u;
                }
                for (idx = cell_pickup_head[cid]; idx != 0xFFFFu; idx = cell_pickup_next[idx])
                    p_list[pn++] = snap_pickups[idx];
                for (idx = cell_bolt_head[cid]; idx != 0xFFFFu; idx = cell_bolt_next[idx])
                    b_list[bn++] = snap_bolts[idx];
            }
        }
        /* Hollow Warden boss is always replicated worldwide for compass & boss bar. */
        for (wi = 0u; wi < snap_warden_count; wi++)
        {
            uint16 idx = snap_warden_indices[wi];
            if (!enemy_seen[idx] && en < ENEMY_MAX) e_list[en++] = snap_enemies[idx];
        }
    }

    raw_len = ww_write_entities_soa(blob_raw_scratch, WW_ENTITY_BLOB_MAX,
                                    g_list, gn, e_list, en, p_list, pn, b_list, bn);
    if (!raw_len) return NULL;
    wire_len = raw_len;
    src_ptr = blob_raw_scratch;

    if ((configured_wire_flags & ROOM_WIRE_COMPRESS) && raw_len >= WW_COMPRESS_MIN)
    {
        uint32 lz = ww_lz4_compress(blob_lz4_scratch, raw_len, blob_raw_scratch, raw_len);
        if (lz > 0u && lz + 8u < raw_len)
        {
            wire_len = lz;
            src_ptr = blob_lz4_scratch;
            is_lz4 = 1;
        }
    }

    if (cell_arena_used + wire_len <= ROOM_CELL_ARENA_BYTES)
    {
        uint32 off = cell_arena_used;
        memcpy(cell_arena + off, src_ptr, wire_len);
        cell_arena_used += wire_len;
        cell_blob_off[key] = off;
        cell_blob_raw_len[key] = (uint16)raw_len;
        cell_blob_wire_len[key] = (uint16)wire_len;
        cell_blob_lz4[key] = (uint8)is_lz4;
        cell_blob_valid[key] = 1u;
        src_ptr = cell_arena + off;
    }

    stats.last_encode_us += (uint32)(room_now_us() - t0);
    *raw_len_out = (uint16)raw_len;
    *wire_len_out = (uint16)wire_len;
    *lz4_out = is_lz4;
    return src_ptr;
}

static void room_add_chunk_unique(uint16 *list, uint32 *count, uint8 *seen, uint32 cid)
{
    if (cid >= WW_CHUNK_COUNT || seen[cid]) return;
    seen[cid] = 1u;
    list[(*count)++] = (uint16)cid;
}

/* Upstream UDP mode encoder: emits the exact same web_wire v3 packet from a native host NetFrame. */
static int room_frame_upstream(unsigned i, const void **out)
{
    MsStats st;
    const NetFrame *f;
    RoomSession *sess = &sessions[i];
    int need_reset, need_globals, full_world, is_lz4 = 0;
    uint16 flags = 0u, total_players = 0u;
    uint32 slot, k, gn = 0u, en = 0u, pn = 0u, bn = 0u, raw_len, wire_len;
    uint32 cand_count = 0u, chunk_count = 0u, edit_count = 0u, actual_chunks = 0u;
    uint16 cand_chunks[WW_CHUNK_COUNT];
    uint8 cand_seen[WW_CHUNK_COUNT];
    uint16 emit_chunks[WW_CHUNK_COUNT];
    uint32 emit_edits[256];
    static WwPackedGuest ug[DELVE_PLAYERS];
    static WwPackedEnemy ue[ENEMY_MAX];
    static WwPackedPickup up[PICKUP_MAX];
    static WwPackedBolt ub[128];
    const uint8 *blob_ptr;
    WwWriter w;
    int32 pcx, pcy;

    if (!sess->peer) return 0;
    st = ms_stats(sess->peer);
    f = ms_latest(sess->peer);
    if (st.full) return -1;
    if (!f || !st.slot || st.tick == sess->last_tick || !f->guests[st.slot].id) return 0;

    slot = st.slot;
    need_reset = (sess->last_tick == 0u) || (sess->epoch_sent != f->epoch);
    full_world = (sess->full_world != 0u) || ((configured_wire_flags & ROOM_WIRE_SPATIAL) == 0u);
    if (need_reset)
    {
        memset(sess->chunk_rev_sent, 0, sizeof sess->chunk_rev_sent);
        need_globals = 1;
    }
    else
    {
        RoomGlobalsDigest g0, g1;
        room_globals_digest(&g0, sess->previous);
        room_globals_digest(&g1, f);
        need_globals = (memcmp(&g0, &g1, sizeof g0) != 0);
    }

    pcx = clamp_int32((int32)floorf(f->guests[slot].body.x) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_COLS - 1);
    pcy = clamp_int32((int32)floorf(f->guests[slot].body.y) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_ROWS - 1);

    for (k = 0u; k < DELVE_PLAYERS; k++)
    {
        if (!f->guests[k].id) continue;
        total_players++;
        if (!full_world)
        {
            int32 gcx = clamp_int32((int32)floorf(f->guests[k].body.x) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_COLS - 1);
            int32 gcy = clamp_int32((int32)floorf(f->guests[k].body.y) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_ROWS - 1);
            if (abs(gcx - pcx) > WW_AOI_RX || abs(gcy - pcy) > WW_AOI_RY) continue;
        }
        ww_pack_guest(&ug[gn++], (uint16)k, &f->guests[k]);
    }
    for (k = 0u; k < f->enemy_count && k < ENEMY_MAX; k++)
    {
        const Enemy *e = &f->enemies[k];
        if (!full_world && e->kind != EK_WARDEN)
        {
            int32 ecx = clamp_int32((int32)floorf(e->x) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_COLS - 1);
            int32 ecy = clamp_int32((int32)floorf(e->y) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_ROWS - 1);
            if (abs(ecx - pcx) > WW_AOI_RX || abs(ecy - pcy) > WW_AOI_RY) continue;
        }
        ww_pack_enemy(&ue[en++], e);
    }
    for (k = 0u; k < f->pickup_count && k < PICKUP_MAX; k++)
    {
        const Pickup *p = &f->pickups[k];
        if (!full_world)
        {
            int32 xcx = clamp_int32((int32)floorf(p->x) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_COLS - 1);
            int32 xcy = clamp_int32((int32)floorf(p->y) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_ROWS - 1);
            if (abs(xcx - pcx) > WW_AOI_RX || abs(xcy - pcy) > WW_AOI_RY) continue;
        }
        ww_pack_pickup(&up[pn++], p);
    }
    for (k = 0u; k < f->bolt_count && k < ARRAY_COUNT(f->bolts); k++)
    {
        const Bolt *b = &f->bolts[k];
        if (!full_world)
        {
            int32 bcx = clamp_int32((int32)floorf(b->at.x) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_COLS - 1);
            int32 bcy = clamp_int32((int32)floorf(b->at.y) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_ROWS - 1);
            if (abs(bcx - pcx) > WW_AOI_RX || abs(bcy - pcy) > WW_AOI_RY) continue;
        }
        ww_pack_bolt(&ub[bn++], b);
    }

    raw_len = ww_write_entities_soa(blob_raw_scratch, WW_ENTITY_BLOB_MAX, ug, gn, ue, en, up, pn, ub, bn);
    if (!raw_len) return 0;
    wire_len = raw_len;
    blob_ptr = blob_raw_scratch;
    if ((configured_wire_flags & ROOM_WIRE_COMPRESS) && raw_len >= WW_COMPRESS_MIN)
    {
        uint32 lz = ww_lz4_compress(blob_lz4_scratch, raw_len, blob_raw_scratch, raw_len);
        if (lz > 0u && lz + 8u < raw_len)
        {
            wire_len = lz;
            blob_ptr = blob_lz4_scratch;
            is_lz4 = 1;
        }
    }

    memset(cand_seen, 0, sizeof cand_seen);
    if (full_world)
    {
        for (k = 0u; k < WW_CHUNK_COUNT; k++) cand_chunks[cand_count++] = (uint16)k;
    }
    else
    {
        int32 cx, cy;
        for (cy = pcy - WW_AOI_RY; cy <= pcy + WW_AOI_RY; cy++)
            for (cx = pcx - WW_AOI_RX; cx <= pcx + WW_AOI_RX; cx++)
                if (cx >= 0 && cx < (int32)WW_CHUNK_COLS && cy >= 0 && cy < (int32)WW_CHUNK_ROWS)
                    room_add_chunk_unique(cand_chunks, &cand_count, cand_seen, (uint32)cy * WW_CHUNK_COLS + (uint32)cx);
        room_add_chunk_unique(cand_chunks, &cand_count, cand_seen, ww_chunk_index(f->portal_x, f->portal_y));
    }

    for (k = 0u; k < cand_count; k++)
    {
        uint16 cid = cand_chunks[k];
        if (!sess->chunk_rev_sent[cid])
        {
            emit_chunks[chunk_count++] = cid;
        }
        else
        {
            uint32 cx = cid % WW_CHUNK_COLS, cy = cid / WW_CHUNK_COLS;
            uint32 x0 = cx * WW_CHUNK_SIZE, y0 = cy * WW_CHUNK_SIZE;
            uint32 x1 = x0 + WW_CHUNK_SIZE > WORLD_WIDTH ? WORLD_WIDTH : x0 + WW_CHUNK_SIZE;
            uint32 y1 = y0 + WW_CHUNK_SIZE > WORLD_HEIGHT ? WORLD_HEIGHT : y0 + WW_CHUNK_SIZE;
            uint32 ty, tx, local_edits = 0u;
            uint32 tmp_edits[16];
            for (ty = y0; ty < y1 && local_edits <= 16u; ty++)
                for (tx = x0; tx < x1 && local_edits <= 16u; tx++)
                    if (f->tiles[ty][tx] != sess->previous->tiles[ty][tx])
                    {
                        if (local_edits < 16u)
                            tmp_edits[local_edits] = ((ty * (uint32)WORLD_WIDTH + tx) << 4) | (uint32)(f->tiles[ty][tx] & 0x0Fu);
                        local_edits++;
                    }
            if (local_edits > 16u || edit_count + local_edits > ARRAY_COUNT(emit_edits))
                emit_chunks[chunk_count++] = cid;
            else if (local_edits > 0u)
            {
                memcpy(emit_edits + edit_count, tmp_edits, local_edits * sizeof(uint32));
                edit_count += local_edits;
            }
        }
    }

    if (need_reset) flags |= WW_FLAG_RESET;
    if (need_globals) flags |= WW_FLAG_GLOBALS;
    if (is_lz4) flags |= WW_FLAG_ENT_LZ4;
    ww_writer_init(&w, packet, WW_PACKET_MAX);
    ww_put_u32(&w, DELVE_SCHEMA);
    ww_put_u16(&w, (uint16)slot);
    ww_put_u16(&w, flags);
    ww_put_u32(&w, st.tick);
    ww_put_u32(&w, f->epoch);
    ww_put_u16(&w, total_players);
    ww_put_f32(&w, f->run_time);
    if (need_globals) ww_write_globals(&w, f);
    if (need_reset) ww_write_surface(&w, f->surface_y);
    ww_write_self(&w, &f->guests[slot]);

    {
        uint32 reserve = 2u + edit_count * 4u + 4u + wire_len;
        uint32 cc_pos = w.pos;
        uint8 rle_tmp[WW_CHUNK_RLE_MAX];
        ww_put_u16(&w, 0u);
        for (k = 0u; k < chunk_count; k++)
        {
            uint16 cid = emit_chunks[k];
            uint32 rlen = ww_rle_encode_chunk(rle_tmp, sizeof rle_tmp, f->tiles, cid);
            if (!rlen || w.pos + 4u + rlen + reserve > WW_PACKET_MAX) break;
            ww_put_u16(&w, cid);
            ww_put_u16(&w, (uint16)rlen);
            ww_put_bytes(&w, rle_tmp, rlen);
            actual_chunks++;
        }
        packet[cc_pos] = (uint8)(actual_chunks & 0xFFu);
        packet[cc_pos + 1u] = (uint8)(actual_chunks >> 8);
    }
    ww_put_u16(&w, (uint16)edit_count);
    for (k = 0u; k < edit_count; k++) ww_put_u32(&w, emit_edits[k]);
    ww_put_u16(&w, (uint16)raw_len);
    ww_put_u16(&w, (uint16)wire_len);
    ww_put_bytes(&w, blob_ptr, wire_len);
    if (w.overflow) return 0;

    if (full_world && actual_chunks == chunk_count) packet[6] |= WW_FLAG_FULL_WORLD;
    sess->last_tick = st.tick;
    sess->epoch_sent = f->epoch;
    /* Only advance terrain that reached this client. Other chunks may have
       changed outside the AOI or been deferred by the packet budget. */
    if (need_globals)
        memcpy(sess->previous, f, offsetof(NetFrame, surface_y));
    for (k = 0; k < actual_chunks; k++)
    {
        uint16 cid = emit_chunks[k];
        uint32 x = (cid % WW_CHUNK_COLS) * WW_CHUNK_SIZE;
        uint32 y = (cid / WW_CHUNK_COLS) * WW_CHUNK_SIZE;
        uint32 end = y + WW_CHUNK_SIZE;
        uint32 width = x + WW_CHUNK_SIZE > WORLD_WIDTH ? WORLD_WIDTH - x : WW_CHUNK_SIZE;
        for (; y < end && y < WORLD_HEIGHT; y++)
            memcpy(&sess->previous->tiles[y][x], &f->tiles[y][x], width);
        sess->chunk_rev_sent[cid] = 1u;
    }
    for (k = 0; k < edit_count; k++)
    {
        uint32 index = emit_edits[k] >> 4;
        sess->previous->tiles[index / WORLD_WIDTH][index % WORLD_WIDTH] = (uint8)(emit_edits[k] & 15u);
    }
    *out = packet;
    return (int)w.pos;
}

/* The gateway calls this only when the previous send has drained. Ordered
   delivery means every accepted packet advances the client's terrain chunk
   revisions and global digest cleanly without baseline drift. */
int room_frame(unsigned i, const void **out)
{
    RoomSession *sess;
    uint32 wire_slot, center_cell, cand_count = 0u, chunk_count = 0u, edit_count = 0u, k;
    int need_reset, need_globals, full_world, is_lz4 = 0;
    uint16 flags = 0u, raw_len = 0u, wire_len = 0u;
    uint16 cand_chunks[WW_CHUNK_COUNT];
    uint8 cand_seen[WW_CHUNK_COUNT];
    uint16 emit_chunks[WW_CHUNK_COUNT];
    uint32 emit_edits[512];
    const uint8 *blob_ptr;
    WwWriter w;

    if (!started || i >= guest_limit || !out) return 0;
    if (!built_in) return room_frame_upstream(i, out);

    sess = &sessions[i];
    if (!sess->session_id) return 0;
    if (!explicit_snapshots && sim_tick > snap_tick) room_snapshot_capture();
    if (!snap_tick || snap_tick <= sess->joined_after_tick || snap_tick == sess->last_tick) return 0;

    wire_slot = i + 1u;
    if (!snap_frame->guests[wire_slot].id) return 0;

    need_reset = (sess->last_tick == 0u) || (sess->epoch_sent != snap_frame->epoch);
    full_world = (sess->full_world != 0u) || ((configured_wire_flags & ROOM_WIRE_SPATIAL) == 0u);
    if (need_reset)
    {
        memset(sess->chunk_rev_sent, 0, sizeof sess->chunk_rev_sent);
        need_globals = 1;
    }
    else
    {
        need_globals = (sess->globals_rev_sent != globals_rev);
    }

    center_cell = ww_chunk_index((int32)floorf(snap_frame->guests[wire_slot].body.x),
                                 (int32)floorf(snap_frame->guests[wire_slot].body.y));
    blob_ptr = room_entity_blob_get(center_cell, full_world, &raw_len, &wire_len, &is_lz4);
    if (!blob_ptr) return 0;

    /* Select candidate terrain chunks: either entire world or 7x5 AOI + 3 shrines + portal. */
    memset(cand_seen, 0, sizeof cand_seen);
    if (full_world)
    {
        for (k = 0u; k < WW_CHUNK_COUNT; k++) cand_chunks[cand_count++] = (uint16)k;
    }
    else
    {
        int32 pcx = (int32)(center_cell % WW_CHUNK_COLS);
        int32 pcy = (int32)(center_cell / WW_CHUNK_COLS);
        int32 cx, cy;
        uint32 s;
        for (cy = pcy - WW_AOI_RY; cy <= pcy + WW_AOI_RY; cy++)
        {
            if (cy < 0 || cy >= (int32)WW_CHUNK_ROWS) continue;
            for (cx = pcx - WW_AOI_RX; cx <= pcx + WW_AOI_RX; cx++)
            {
                if (cx < 0 || cx >= (int32)WW_CHUNK_COLS) continue;
                room_add_chunk_unique(cand_chunks, &cand_count, cand_seen, (uint32)cy * WW_CHUNK_COLS + (uint32)cx);
            }
        }
        /* Always keep shrine chests and portal chunks synced for objective compass. */
        for (s = 0u; s < 3u; s++)
        {
            Vector2 sh = shrine(&room, s);
            room_add_chunk_unique(cand_chunks, &cand_count, cand_seen, ww_chunk_index((int32)sh.x, (int32)sh.y));
        }
        room_add_chunk_unique(cand_chunks, &cand_count, cand_seen,
                              ww_chunk_index(snap_frame->portal_x, snap_frame->portal_y));
    }

    /* Decide per candidate chunk: skip (0 B), 4-byte tile edits, or shared cached RLE chunk. */
    for (k = 0u; k < cand_count; k++)
    {
        uint16 cid = cand_chunks[k];
        uint32 cur_rev = chunk_rev[cid];
        uint32 sent_rev = sess->chunk_rev_sent[cid];
        if (sent_rev == cur_rev) continue;
        if (sent_rev == 0u || tile_edit_seq < sent_rev || tile_edit_seq - sent_rev > ROOM_TILE_DIFF_MAX)
        {
            emit_chunks[chunk_count++] = cid;
            if (sent_rev != 0u) stats.slow_resyncs++;
        }
        else
        {
            uint32 seq;
            uint32 local_edits[16];
            uint32 local_n = 0u;
            int too_many = 0;
            for (seq = sent_rev + 1u; seq <= tile_edit_seq; seq++)
            {
                const RoomTileEdit *ed = &tile_log[seq % ROOM_TILE_LOG];
                if (ed->seq != seq) { too_many = 1; break; }
                if (ed->chunk_id != cid) continue;
                if (local_n >= 16u || edit_count + local_n >= ARRAY_COUNT(emit_edits))
                {
                    too_many = 1;
                    break;
                }
                local_edits[local_n++] = ed->packed;
            }
            if (too_many)
            {
                emit_chunks[chunk_count++] = cid;
                stats.slow_resyncs++;
            }
            else
            {
                if (local_n)
                {
                    memcpy(emit_edits + edit_count, local_edits, local_n * sizeof(uint32));
                    edit_count += local_n;
                }
                sess->chunk_rev_sent[cid] = cur_rev;
            }
        }
    }

    if (need_reset) flags |= WW_FLAG_RESET;
    if (need_globals) flags |= WW_FLAG_GLOBALS;
    if (is_lz4) flags |= WW_FLAG_ENT_LZ4;
    ww_writer_init(&w, packet, WW_PACKET_MAX);
    ww_put_u32(&w, DELVE_SCHEMA);
    ww_put_u16(&w, (uint16)wire_slot);
    ww_put_u16(&w, flags);
    ww_put_u32(&w, snap_tick);
    ww_put_u32(&w, snap_frame->epoch);
    ww_put_u16(&w, snap_total_players);
    ww_put_f32(&w, snap_frame->run_time);
    if (need_globals) ww_write_globals(&w, snap_frame);
    if (need_reset) ww_write_surface(&w, snap_frame->surface_y);
    ww_write_self(&w, &snap_frame->guests[wire_slot]);

    /* Write as many RLE chunks as fit while reserving space for edits + entity blob. */
    {
        uint32 reserve = 2u + edit_count * 4u + 4u + (uint32)wire_len;
        uint32 cc_pos = w.pos;
        uint32 actual_chunks = 0u;
        ww_put_u16(&w, 0u);
        for (k = 0u; k < chunk_count; k++)
        {
            uint16 cid = emit_chunks[k];
            uint16 rlen = 0u;
            const uint8 *rbytes = room_chunk_rle_get(cid, &rlen);
            if (!rlen || w.pos + 4u + (uint32)rlen + reserve > WW_PACKET_MAX) break;
            ww_put_u16(&w, cid);
            ww_put_u16(&w, rlen);
            ww_put_bytes(&w, rbytes, rlen);
            sess->chunk_rev_sent[cid] = chunk_rev[cid];
            actual_chunks++;
        }
        packet[cc_pos] = (uint8)(actual_chunks & 0xFFu);
        packet[cc_pos + 1u] = (uint8)(actual_chunks >> 8);
        if (full_world && actual_chunks == chunk_count) packet[6] |= WW_FLAG_FULL_WORLD;
        stats.chunks_sent += actual_chunks;
    }

    ww_put_u16(&w, (uint16)edit_count);
    for (k = 0u; k < edit_count; k++) ww_put_u32(&w, emit_edits[k]);
    stats.tile_edits_sent += edit_count;

    ww_put_u16(&w, raw_len);
    ww_put_u16(&w, wire_len);
    ww_put_bytes(&w, blob_ptr, wire_len);
    if (w.overflow) return 0;

    sess->last_tick = snap_tick;
    sess->epoch_sent = snap_frame->epoch;
    if (need_globals) sess->globals_rev_sent = globals_rev;

    stats.frames_sent++;
    if (need_reset) stats.keyframes_sent++;
    else stats.deltas_sent++;
    if (is_lz4) stats.compressed_blobs++;
    stats.bytes_sent += w.pos;

    *out = packet;
    return (int)w.pos;
}
