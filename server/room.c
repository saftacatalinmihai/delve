/* The authoritative mine without a window: one world, up to 1024 browsers.
   Validated commands go straight into the native co-op simulation. Every third
   tick the shared WireState (src/wire.h) is stepped and its surprises encoded
   once, for everyone. server.c moves the bytes; tests include this file.

   When a save path is configured in built-in mode, the durable Marshal v4
   world (terrain, floor, inventory, upgrades, progression, enemies, pickups)
   is persisted independently of all transient session, socket, input, and
   replication state using atomic two-generation snapshots (<path> and
   <path>.prev on independent inodes). Interrupted writes are ignored, a
   damaged latest snapshot recovers from <path>.prev after quarantining the
   damaged file, and incompatible or unrecoverable existing saves fail closed
   without overwriting the last good world.

   Where each miner stood is kept apart, in <path>.players, for browsers that
   come back with their token. Losing that file only costs people a walk. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#define MARSHAL_STREAM_IMPLEMENTATION
#define MARSHAL_STREAM_USE_ZSTD
#define MARSHAL_STREAM_USE_UDP
#include "game.c"
#include "wire.h"

#define ROOM_DEFAULT_LIMIT 16u
#define ROOM_MAX_GUESTS (DELVE_PLAYERS - 1u) /* slot 0 is reserved for the host */
#define ROOM_ROCK_EDITS 2048u
#define ROOM_INPUT_SECONDS 0.4               /* a silent client stands still; it normally speaks every 0.1 s */
#define ROOM_SAVE_PATH_MAX 460u
#define ROOM_DEFAULT_SAVE_INTERVAL 5.0
#define ROOM_REMEMBERED 8192u                /* players; a new one replaces the longest unseen */
#define ROOM_PLAYED_TICKS 60u                /* with a button down: from then on somebody is worth remembering */
#define REMEMBERED_VERSION 1u                /* of <path>.players */

typedef struct {
    uint64 sim_ticks;
    uint64 snapshots;
    uint64 snapshot_bytes;
    uint64 keys;
    uint64 key_bytes;
    uint64 saves_written;
    uint64 save_failures;
    uint32 recovered_from_prev;
    uint32 last_save_us;
    uint32 active_sessions;
    uint32 limit;
    uint32 last_sim_us;
    uint32 last_snapshot_us;
    uint32 sim_tick;
} RoomStats;

#define ROOM_QUEUE 4u

/* A miner whose player is away. The token is that player's secret: never log it
   or let anything made from it reach another player. */
typedef struct {
    uint64 token[2];
    uint64 seen;             /* time() */
    uint32 seed, floor;      /* the mine it stood in */
    float x, y;
    int32 health;
    uint8 slot, facing_left, reserved[2];
} Remembered;

static const SaveField REMEMBERED_FIELDS[] = {
    { "token",       MARSHAL_TYPE_UINT64, 2u, offsetof(Remembered, token) },
    { "seen",        MARSHAL_TYPE_UINT64, 1u, offsetof(Remembered, seen) },
    { "seed",        MARSHAL_TYPE_UINT32, 1u, offsetof(Remembered, seed) },
    { "floor",       MARSHAL_TYPE_UINT32, 1u, offsetof(Remembered, floor) },
    { "x",           MARSHAL_TYPE_REAL32, 1u, offsetof(Remembered, x) },
    { "y",           MARSHAL_TYPE_REAL32, 1u, offsetof(Remembered, y) },
    { "health",      MARSHAL_TYPE_INT32,  1u, offsetof(Remembered, health) },
    { "slot",        MARSHAL_TYPE_UINT8,  1u, offsetof(Remembered, slot) },
    { "facing_left", MARSHAL_TYPE_UINT8,  1u, offsetof(Remembered, facing_left) },
    { "reserved",    MARSHAL_TYPE_UINT8,  2u, offsetof(Remembered, reserved) },
};

typedef struct {
    uint32 session_id;       /* built-in room */
    MsStream *peer;          /* or a trusted native host */
    Command input;           /* the one this tick uses */
    Command queue[ROOM_QUEUE];  /* arrived since; the last may still be replaced */
    uint32 queued;
    double seen;
    uint32 held;             /* ticks the input has been repeated since it arrived */
    uint8 has_input, fresh;
    WireSelf self;           /* what this client last heard about itself */
    Remembered me;           /* no token: a newer connection has it, or there never was one */
    uint32 record;           /* where me was last put in remembered */
    uint32 played;           /* ticks with a button down, up to ROOM_PLAYED_TICKS */
    uint8 back;              /* me is from an earlier visit; the next tick puts the miner there. Until then played is 0 */
} RoomSession;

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
    Remembered     *remembered;
    uint32          remembered_count;    /* zero: nothing new to write */
    SignsFile       signs;
    int             signs_new;
} RoomSaver;

static GameState room;
static GameConfig rules;
/* The rules of the floor everybody is on right now. */
static const GameConfig *room_rules(void)
{
    static GameConfig here;
    here = rules;
    twist_rules(room.run, &here);
    return &here;
}
static RoomSession sessions[ROOM_MAX_GUESTS];
static Remembered remembered[ROOM_REMEMBERED];
static uint32 remembered_count;
static int remembered_changed;

/* What every client knows, and the record of the ticks it has not heard about. */
static WireState shared;
static WireTruth truth;
static uint8 seen_tiles[WORLD_HEIGHT][WORLD_WIDTH];
static uint32 recorded;          /* ticks in truth since the last snapshot */
static uint32 world_serial;      /* changes when only a key can bring clients up to date; zero before the first */
static uint32 known_epoch;
static int must_rekey;
static uint8 snapshot_bytes[WIRE_SNAPSHOT_MAX];

/* A key for the current snapshot, made only if somebody needs it. */
static uint8 key_bytes[WIRE_KEY_MAX];
static uint32 key_length;
static uint8 rock_bytes[WIRE_ROCK_MAX];
static uint32 rock_length, rock_edits[ROOM_ROCK_EDITS], rock_edit_count;

static Talk shared_talk;
static uint8 talk_bytes[WIRE_TALK_MAX];
static uint32 talk_length, talk_told;

static const char *upstream;
static char address[16];
static uint16_t port;
static unsigned guest_limit = ROOM_DEFAULT_LIMIT;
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
static uint32 next_session_id;
static uint32 sim_tick;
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

static int room_file_write_fsync(const char *tmp_path, const uint8 *bytes, uint64 size, mode_t mode)
{
    uint64 written = 0u;
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, mode);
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

static int room_rotate_readable_primary(const char *path, const char *prev_path, const char *prev_tmp_path);

/* Two-generation atomic commit:
   1. Write + fsync new snapshot to <path>.tmp.
   2. If rotate_prev and <path> is readable, copy it onto an independent inode
      at <path>.prev (via <path>.prev.tmp + fsync + rename + dir fsync).
   3. Atomically rename <path>.tmp over <path> + dir fsync.
   Never replace a readable fallback with an unreadable primary. */
static int room_save_commit(const char *path, const uint8 *bytes, uint64 size, int rotate_prev)
{
    char tmp_path[512], prev_path[512], prev_tmp_path[512];
    struct stat st;
    if (!path || !path[0] || !bytes || size == 0u || size > SAVE_BUFFER_BYTES) return 0;
    if ((size_t)snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path) >= sizeof tmp_path ||
        (size_t)snprintf(prev_path, sizeof prev_path, "%s.prev", path) >= sizeof prev_path ||
        (size_t)snprintf(prev_tmp_path, sizeof prev_tmp_path, "%s.prev.tmp", path) >= sizeof prev_tmp_path)
        return 0;

    if (!room_file_write_fsync(tmp_path, bytes, size, 0644)) return 0;
    if (rotate_prev && stat(path, &st) == 0 && st.st_size > 0)
    {
        if (!room_rotate_readable_primary(path, prev_path, prev_tmp_path))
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

/* Inspect the exact bytes that would become the fallback, not just file size.
   The room reader's layout, checksum and world invariants all apply here. */
static int room_rotate_readable_primary(const char *path, const char *prev_path, const char *prev_tmp_path)
{
    GameState *scratch = (GameState *)calloc(1u, sizeof *scratch);
    uint64 size;
    char reason[256];
    RoomLoadResult result;
    int ok = 0;
    if (!scratch) return 0;
    result = room_save_inspect(path, scratch, scratch->save_buffer, &size, reason, sizeof reason);
    if (result == ROOM_LOAD_OK)
    {
        ok = room_file_write_fsync(prev_tmp_path, (const uint8 *)scratch->save_buffer, size, 0644);
        if (ok && rename(prev_tmp_path, prev_path) != 0)
        {
            unlink(prev_tmp_path);
            ok = 0;
        }
        if (ok) ok = room_fsync_dir(prev_path);
    }
    else if (result == ROOM_LOAD_CORRUPT || result == ROOM_LOAD_MISSING)
    {
        fprintf(stderr, "[room] WARNING: not rotating unreadable world %s (%s); retaining fallback\n", path, reason);
        ok = 1;
    }
    else errno = EINVAL; /* do not silently replace an incompatible world */
    free(scratch);
    return ok;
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

/* ---- players who come back ----
   Their browser keeps a random token in a cookie (server.c). Here is what goes
   with it, and only while the mine and the floor stay the same: most players
   are back within seconds, after a refresh or a restart of the server. */
static int token_same(const uint64 *a, const uint64 *b) { return a[0] == b[0] && a[1] == b[1]; }

/* remembered_count if there is nobody by that token. */
static uint32 remembered_find(const uint64 token[2])
{
    uint32 i;
    for (i = 0; i < remembered_count; i++) if (token_same(remembered[i].token, token)) break;
    return i;
}

static void room_remember(unsigned guest)
{
    RoomSession *s = &sessions[guest];
    const Player *body = &room.net.frame.guests[guest + 1u].body;
    uint32 at = s->record, i;
    if (!(s->me.token[0] | s->me.token[1]) || s->played < ROOM_PLAYED_TICKS) return;
    s->me.seen = (uint64)time(NULL);
    s->me.seed = room.run->run_seed;
    s->me.floor = room.run->floor;
    s->me.x = body->x;
    s->me.y = body->y;
    s->me.health = body->health;
    s->me.facing_left = body->facing_left;
    if (at >= remembered_count || !token_same(remembered[at].token, s->me.token)) at = remembered_find(s->me.token);
    if (at == ROOM_REMEMBERED) for (at = 0, i = 1; i < ROOM_REMEMBERED; i++) if (remembered[i].seen < remembered[at].seen) at = i;
    if (at == remembered_count) remembered_count++;
    remembered[at] = s->me;
    s->record = at;
    remembered_changed = world_dirty = 1;
}

static void room_remember_everyone(void)
{
    uint32 i;
    for (i = 0; i < guest_limit; i++) room_remember(i);
}

/* The miner has just been spawned like any other. Put it back where it stood,
   unless the others went deeper or filled the place. Hurt stays hurt. */
static void room_return(unsigned guest)
{
    RoomSession *s = &sessions[guest];
    Player *body = &room.net.frame.guests[guest + 1u].body;
    s->back = 0;
    s->played = ROOM_PLAYED_TICKS;
    if (s->me.seed != room.run->run_seed || s->me.floor != room.run->floor || s->me.health <= 0) return;
    if (s->me.health < body->health) body->health = s->me.health;
    if (!(s->me.x >= 0 && s->me.x <= WORLD_WIDTH - PLAYER_WIDTH && s->me.y >= -20 && s->me.y <= WORLD_HEIGHT - PLAYER_HEIGHT) ||
        world_box_overlaps_solid(&room, s->me.x, s->me.y, PLAYER_WIDTH, PLAYER_HEIGHT)) return;
    body->x = s->me.x;
    body->y = s->me.y;
    body->vx = body->vy = 0;
    body->on_ground = 0;
    body->facing_left = s->me.facing_left != 0;
}

/* A Marshal handle and a checksum of all its bytes. */
static int remembered_write(const char *path, const Remembered *list, uint32 count)
{
    char tmp_path[512];
    MarshalStructMember members[ARRAY_COUNT(REMEMBERED_FIELDS)];
    /* A full list, times four, for any count: Marshal gives the data a quarter of this, and it must never need more.
       Asked for 65,537 to 87,380 bytes it hands out more than it has, and a block it adds later can be too small,
       because it forgets that block's own header. */
    MarshalHandleHeader *h = marshal_handle_create_root(4u * (sizeof remembered + 4096u), "DelvePlayers", MARSHAL_STRUCT_UNIT_NONE,
                                                        "Where the players who are away left their miners. Tokens are secrets.");
    MarshalTypeID type;
    MarshalAllocationID id;
    uint8 *bytes = NULL, *data;
    uint64 size, checksum;
    uint32 i;
    int ok;
    if (!h) return 0;
    for (i = 0; i < (uint32)ARRAY_COUNT(REMEMBERED_FIELDS); i++)
        save_member_make(&members[i], REMEMBERED_FIELDS[i].type, REMEMBERED_FIELDS[i].vector, REMEMBERED_FIELDS[i].name);
    marshal_uint32_root_set_create(h, "players_version", REMEMBERED_VERSION);
    type = marshal_struct_allocate(h, "Remembered", NULL, MARSHAL_STRUCT_UNIT_NONE, ARRAY_COUNT(REMEMBERED_FIELDS), members);
    /* The pointer comes before the players. A root that grows with more than 1 KB behind it
       sends Marshal astray: marshal_handle_parse_grow_all then steps by the new size, not the old. */
    id = MARSHAL_ALLOCATION_NULL;
    ok = save_pointer_set(h, "players", type, id);
    data = ok ? marshal_allocation_allocate(h, count, type, &id, NULL, 0, FALSE) : NULL;
    if (data) memcpy(data, list, count * sizeof *list);
    ok = data && save_pointer_set(h, "players", type, id);
    size = (uint64)marshal_handle_write_buffer_size(h);
    if (ok) bytes = (uint8 *)malloc((size_t)size + sizeof checksum);
    if (bytes)
    {
        marshal_handle_write_buffer(h, bytes);
        checksum = snapshot_checksum(bytes, size);
        memcpy(bytes + size, &checksum, sizeof checksum);
        size += sizeof checksum;
    }
    marshal_handle_free(h);
    ok = bytes && (size_t)snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path) < sizeof tmp_path &&
         room_file_write_fsync(tmp_path, bytes, size, 0600) && rename(tmp_path, path) == 0 && room_fsync_dir(path);
    free(bytes);
    return ok;
}

/* After the mine, on whichever thread writes it. What fails stays in line for the next time. */
static void room_saver_write_remembered(void)
{
    char path[512], tmp_path[520];
    if (saver.signs_new)
    {
        snprintf(path, sizeof path, "%s.signs", configured_save_path);
        snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path);
        if (room_file_write_fsync(tmp_path, (const uint8 *)&saver.signs, sizeof saver.signs, 0644) && rename(tmp_path, path) == 0) saver.signs_new = 0;
        else fprintf(stderr, "[room] ERROR: failed to write %s (%s). The mine itself is not affected.\n", path, strerror(errno));
    }
    if (!saver.remembered_count) return;
    snprintf(path, sizeof path, "%s.players", configured_save_path);
    if (remembered_write(path, saver.remembered, saver.remembered_count)) saver.remembered_count = 0;
    else fprintf(stderr, "[room] ERROR: failed to write %s (%s). The mine itself is not affected.\n", path, strerror(errno));
}

/* With the writer idle: hand it everything that is new. */
static void room_saver_take_remembered(void)
{
    if (signs_serial(&room.talk) != room.signs_saved)
    {
        signs_pack(&saver.signs, &room.talk, room.run->run_seed, room.run->floor);
        saver.signs_new = 1;
        room.signs_saved = signs_serial(&room.talk);
    }
    if (!remembered_changed) return;
    memcpy(saver.remembered, remembered, remembered_count * sizeof *remembered);
    saver.remembered_count = remembered_count;
    remembered_changed = 0;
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
        room_saver_write_remembered();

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
    saver.bytes = (uint8 *)malloc(SAVE_BUFFER_BYTES + sizeof remembered);
    if (!saver.bytes)
    {
        pthread_cond_destroy(&saver.wake);
        pthread_mutex_destroy(&saver.lock);
        return 0;
    }
    saver.capacity = SAVE_BUFFER_BYTES;
    saver.remembered = (Remembered *)(saver.bytes + SAVE_BUFFER_BYTES);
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
        room_saver_take_remembered();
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
    room_remember_everyone();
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
    if (saver.running)       /* and idle: this thread is the one that gives it work */
    {
        room_saver_take_remembered();
        room_saver_write_remembered();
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
    room_remember_everyone();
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
uint32 room_frame_size(void) { return (uint32)sizeof(NetFrame); }
uint32 room_limit(void) { return (uint32)guest_limit; }
uint32 room_max_limit(void) { return ROOM_MAX_GUESTS; }

int room_set_limit(unsigned limit)
{
    if (started || limit < 1u || limit > ROOM_MAX_GUESTS) return 0;
    guest_limit = limit;
    return 1;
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
            if (saver.retry_needed || saver.remembered_count || saver.signs_new)
            {
                world_dirty = 1;
                saver.retry_needed = 0;
            }
            pthread_mutex_unlock(&saver.lock);
        }
        if (world_dirty) room_save_sync(1);
    }
    room_saver_stop();
    for (i = 0; i < ROOM_MAX_GUESTS; ++i) if (sessions[i].peer) ms_close(sessions[i].peer);
    memset(sessions, 0, sizeof sessions);
    remembered_count = 0;
    remembered_changed = 0;
    recorded = world_serial = known_epoch = 0u;
    must_rekey = 0;
    key_length = rock_length = rock_edit_count = 0u;
    memset(&shared_talk, 0, sizeof shared_talk);
    talk_length = talk_told = 0u;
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
    sim_tick = 0;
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

static int remembered_read(const char *path, char *reason, size_t reason_cap)
{
    const size_t cap = sizeof remembered + 65536u;
    uint8 *bytes = (uint8 *)malloc(cap);
    FILE *file = bytes ? fopen(path, "rb") : NULL;
    MarshalHandleHeader header, *view;
    MarshalAccessReturnCode version_code = MARSHAL_ARC_SUCCESS, code = MARSHAL_ARC_SUCCESS;
    MarshalAllocationID id;
    MarshalTypeID type;
    uint32 dimensions[MARSHAL_LIMIT_ALLOCATION_DIMENSIONS_FOLD_MAX], version;
    uint dimension_count;
    uint8 *data = NULL;
    uint64 checksum;
    size_t length = 0, size = 0;
    int ok = 0;
    if (file)
    {
        length = fread(bytes, 1, cap, file);
        fclose(file);
    }
    /* This instead of Marshal's own check, which lets some damage through that later crashes, and
       refuses good files: after the root it reads on inside the players, where a token is random. */
    if (length > sizeof checksum)
    {
        length -= sizeof checksum;
        memcpy(&checksum, bytes + length, sizeof checksum);
        if (checksum != snapshot_checksum(bytes, length)) length = 0;
    }
    else length = 0;
    if (!length)
    {
        free(bytes);
        snprintf(reason, reason_cap, "damaged");
        return 0;
    }
    view = marshal_handle_create_static(&header, bytes, length, MARSHAL_VL_NONE);
    if ((version = marshal_uint32_root_get(view, "players_version", 0u, &version_code)) != REMEMBERED_VERSION || version_code != MARSHAL_ARC_SUCCESS)
        snprintf(reason, reason_cap, "players_version %u (expected %u)", version, REMEMBERED_VERSION);
    else
    {
        id = marshal_pointer_root_get(view, "players", &code);
        if (code == MARSHAL_ARC_SUCCESS && id != MARSHAL_ALLOCATION_NULL) data = marshal_allocation_get(view, id, &size, &type, dimensions, &dimension_count);
        if (!data || size % sizeof *remembered || size > sizeof remembered || !save_fields_match(view, type, REMEMBERED_FIELDS, ARRAY_COUNT(REMEMBERED_FIELDS)))
            snprintf(reason, reason_cap, "another layout");
        else
        {
            memcpy(remembered, data, size);
            ok = 1;
        }
    }
    free(bytes);
    remembered_count = ok ? (uint32)(size / sizeof *remembered) : 0u;
    return ok;
}

/* Whatever is wrong with this file, the mine opens. */
static void room_load_remembered(void)
{
    char path[512], aside[512], reason[128];
    struct stat st;
    snprintf(path, sizeof path, "%s.players", configured_save_path);
    if (lstat(path, &st) != 0) return;
    if (remembered_read(path, reason, sizeof reason)) fprintf(stderr, "[room] %u players may come back to where they were\n", remembered_count);
    else if (room_quarantine_file(path, aside, sizeof aside)) fprintf(stderr, "[room] WARNING: %s: %s; moved to %s, everybody starts at the ledge\n", path, reason, aside);
    else fprintf(stderr, "[room] WARNING: %s: %s; it will be replaced, everybody starts at the ledge\n", path, reason);
}

int room_start(const char *remote, uint16_t number, int peaceful)
{
    room_stop();
    if (guest_limit < 1u || guest_limit > ROOM_MAX_GUESTS) return 0;
    stats.limit = (uint32)guest_limit;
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
        room_load_remembered();
        {
            char path[512];
            snprintf(path, sizeof path, "%s.signs", configured_save_path);
            signs_read(&room.talk, path, room.run->run_seed, room.run->floor);
            room.signs_saved = signs_serial(&room.talk);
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
    network_capture_frame(&room, room_rules());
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
    tmp->run->reserved[RESERVED_FORM] = (uint8)f->form;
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
    for (i = 0; i < guest_limit; ++i) if (!sessions[i].session_id && !sessions[i].peer)
    {
        memset(&sessions[i], 0, sizeof sessions[i]);
        if (!built_in)
        {
            sessions[i].peer = ms_open(upstream, port, DELVE_SCHEMA, sizeof(NetFrame), sizeof(Command), MS_SLOTS);
            return sessions[i].peer ? (int)i : -1;
        }
        next_session_id++;
        if (!next_session_id) next_session_id = 1u;
        sessions[i].session_id = next_session_id;
        return (int)i;
    }
    return -1;
}

int room_token_known(const uint64 token[2])
{
    uint32 i;
    if (!(token[0] | token[1])) return 0;
    for (i = 0; i < guest_limit; i++) if (token_same(sessions[i].me.token, token)) return 1;
    return remembered_find(token) < remembered_count;
}

/* After room_join: this visitor holds that token. After a refresh the old
   connection is often still here. The new one starts from its miner and is the
   one to be remembered from now on. The old one plays on, but it may be a second
   tab: throwing it out would make two tabs reconnect against each other forever. */
void room_resume(unsigned i, const uint64 token[2])
{
    RoomSession *s;
    uint32 j, at;
    if (!built_in || i >= guest_limit || !sessions[i].session_id || !(token[0] | token[1])) return;
    s = &sessions[i];
    for (j = 0; j < guest_limit; j++)
    {
        if (!token_same(sessions[j].me.token, token)) continue;
        room_remember(j);
        sessions[j].me.token[0] = sessions[j].me.token[1] = 0;
    }
    at = remembered_find(token);
    if (at < remembered_count)
    {
        s->me = remembered[at];
        s->me.slot %= HOTBAR_COUNT;
        s->record = at;
        s->back = 1;
    }
    memcpy(s->me.token, token, sizeof s->me.token);
}

void room_leave(unsigned i)
{
    if (i >= guest_limit) return;
    room_remember(i);
    if (sessions[i].peer) ms_close(sessions[i].peer);
    memset(&sessions[i], 0, sizeof sessions[i]);
}

static const Command *room_command_latest(const RoomSession *s)
{
    return s->queued ? &s->queue[s->queued - 1u] : &s->input;
}

/* Would replacing b by c lose a press that a did not have yet? */
static int room_command_news(const Command *a, const Command *b, const Command *c)
{
    return (b->use && b->use != c->use) || (b->jump != a->jump && b->jump != c->jump) ||
           (b->action_tick != a->action_tick && b->action_tick != c->action_tick) ||
           (b->say_tick != a->say_tick && b->say_tick != c->say_tick);
}

/* A burst from the network is worth one tick: the newest command wins. Only
   when that would lose a click, a jump or an order does it take a tick more. */
int room_command(unsigned i, const Command *command, double now)
{
    RoomSession *s;
    Command cmd = *command;
    if (!started || i >= guest_limit || (!sessions[i].session_id && !sessions[i].peer)) return 0;
    if (!isfinite(cmd.aim.x) || !isfinite(cmd.aim.y) || cmd.use > NET_BUILD || cmd.weapon >= WEAPON_COUNT ||
        cmd.recipe > RECIPE_COUNT || cmd.slot >= HOTBAR_COUNT || cmd.actions > 3 || cmd.say_kind > TALK_SIGN || cmd.say_tick > cmd.sequence || cmd.jump > cmd.sequence ||
        cmd.action_tick > cmd.sequence || (sessions[i].has_input && cmd.sequence < room_command_latest(&sessions[i])->sequence)) return 0;
    s = &sessions[i];
    if (!s->queued || (s->queued < ROOM_QUEUE &&
        room_command_news(s->queued > 1u ? &s->queue[s->queued - 2u] : &s->input, &s->queue[s->queued - 1u], &cmd))) s->queued++;
    s->queue[s->queued - 1u] = cmd;
    s->seen = now;
    s->has_input = 1;
    return 1;
}

/* The browser's form: only what changed since its previous command. */
int room_command_bytes(unsigned i, const uint8 *bytes, uint32 length, double now)
{
    Command cmd;
    if (!started || i >= guest_limit) return 0;
    cmd = *room_command_latest(&sessions[i]);
    return wire_command_read(&cmd, bytes, length) && room_command(i, &cmd, now);
}

static void room_command_next(RoomSession *s)
{
    if (!s->queued) return;
    s->input = s->queue[0];
    s->queued--;
    memmove(s->queue, s->queue + 1, s->queued * sizeof s->queue[0]);
    s->fresh = 1;
    s->me.slot = s->input.slot;
}

static int room_input_live(const RoomSession *s, double now)
{
    return s->has_input && now >= s->seen && now - s->seen < ROOM_INPUT_SECONDS;
}

static uint32 room_local_input(const void *context, uint32 slot, Command *out)
{
    const RoomInputCtx *ctx = (const RoomInputCtx *)context;
    const RoomSession *s;
    if (!slot || slot > guest_limit) return 0;
    s = &sessions[slot - 1u];
    if (!s->session_id) return 0;
    if (room_input_live(s, ctx->now)) *out = s->input;
    else
    {
        memset(out, 0, sizeof *out);
        out->slot = s->me.slot;
    }
    return s->session_id;
}

/* Compare a tick's rock with the last one. A row at a time: most never differ. */
static void room_record_edits(const uint8 (*tiles)[WORLD_WIDTH], uint32 tick)
{
    uint32 x, y, n = 0;
    for (y = 0; y < WORLD_HEIGHT; y++)
    {
        if (!memcmp(tiles[y], seen_tiles[y], WORLD_WIDTH)) continue;
        for (x = 0; x < WORLD_WIDTH; x++)
        {
            if (tiles[y][x] == seen_tiles[y][x]) continue;
            if (n == WIRE_EDITS_MAX) { must_rekey = 1; break; }
            truth.edits[tick][n++] = (y * WORLD_WIDTH + x) << WIRE_KIND_BITS | tiles[y][x];
        }
        memcpy(seen_tiles[y], tiles[y], WORLD_WIDTH);
    }
    truth.edit_count[tick] = n;
}

/* Everyone starts over from here: a first snapshot, a new floor. */
static void room_share_everything(const NetFrame *f)
{
    uint32 i, class;
    memset(&shared, 0, sizeof shared);
    wire_models_reset(&shared.models, sizeof shared.models);
    shared.tick = stats.sim_tick;
    shared.epoch = f->epoch;
    shared.run_time = f->run_time;
    shared.end = 1u;
    wire_globals_pack(shared.globals, f);
    memcpy(shared.surface_y, f->surface_y, sizeof shared.surface_y);
    memcpy(shared.tiles, f->tiles, sizeof shared.tiles);
    memcpy(seen_tiles, f->tiles, sizeof seen_tiles);
    for (i = 0; i < DELVE_PLAYERS; i++)
    {
        const Guest *g = &f->guests[i];
        WireGuest *s = &shared.guests[i];
        if (!g->id) continue;
        s->m = (Motion){ g->body.x, g->body.y, g->body.vx, g->body.vy, g->body.coyote_timer, g->body.jump_buffer_timer,
                         g->dash_time, g->dash_cooldown, 0, g->body.on_ground != 0, g->body.facing_left != 0, g->jumped != 0, 0 };
        s->id = (uint8)(g->id % 255u + 1u);
        s->held = 1;
        shared.end = i + 1u;
    }
    shared.body_count[0] = f->enemy_count;
    shared.body_count[1] = f->pickup_count;
    shared.body_count[2] = f->bolt_count;
    for (class = 0; class < 3u; class++)
        for (i = 0; i < shared.body_count[class]; i++) wire_body_pack(&shared.bodies[WIRE_BODY_FIRST[class] + i], class, f, i);
    memset(&truth, 0, sizeof truth);
    known_epoch = f->epoch;
    must_rekey = 0;
    rock_length = 0;
    world_serial++;
    if (!world_serial) world_serial = 1u;
}

/* The upstream host's latest world, seen through any guest already inside it. */
static const NetFrame *room_upstream_frame(void)
{
    uint32 i;
    for (i = 0; i < guest_limit; i++)
        if (sessions[i].peer && ms_latest(sessions[i].peer) && ms_stats(sessions[i].peer).slot) return (const NetFrame *)ms_latest(sessions[i].peer);
    return NULL;
}

void room_tick(double now)
{
    static const Command idle = {0};
    unsigned i, active = 0;
    if (!started) return;
    for (i = 0; i < guest_limit; ++i) if (sessions[i].session_id || sessions[i].peer) active++;
    stats.active_sessions = active;
    for (i = 0; i < guest_limit; ++i) room_command_next(&sessions[i]);
    if (!built_in)
    {
        for (i = 0; i < guest_limit; ++i) if (sessions[i].peer)
        {
            ms_poll(sessions[i].peer, now);
            ms_send(sessions[i].peer, room_input_live(&sessions[i], now) ? &sessions[i].input : &idle);
        }
        stats.sim_tick++;
        recorded++;
        return;
    }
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
        network_host_step(&room, room_rules(), idle, guest_limit + 1u, room_local_input, &ctx);
        room.particle_count = 0;
        for (i = 0; i < guest_limit; i++)
        {
            RoomSession *s = &sessions[i];
            if (s->fresh) { s->fresh = 0; s->held = 0; }
            else if (room_input_live(s, now)) s->held++;
            if (s->back) room_return(i);
            else if (s->played < ROOM_PLAYED_TICKS && room_input_live(s, now) && (s->input.left | s->input.right | s->input.held | s->input.use))
            {
                /* Find a place now, or a thousand newcomers would all search the list at the same save. */
                if (++s->played == ROOM_PLAYED_TICKS) room_remember(i);
            }
        }
        if (recorded == WIRE_TICKS) must_rekey = 1;      /* nobody asked for the last snapshot */
        else if (world_serial)
        {
            memcpy(truth.input[recorded], room.net.motion, sizeof truth.input[0]);
            if (room.net.frame.epoch != known_epoch) must_rekey = 1;
            else room_record_edits((const uint8 (*)[WORLD_WIDTH])room.tiles, recorded);
        }
        if (recorded < WIRE_TICKS) recorded++;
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

/* Call after every tick. Steps the shared state and returns nonzero once
   WIRE_TICKS have passed. bytes receives the snapshot for clients that were up
   to date, or NULL when all of them need a key (their world serial no longer
   matches). Valid until the next call. */
int room_share(const uint8 **bytes, uint32 *length)
{
    WireCoder c;
    const NetFrame *f;
    uint64 t0;
    uint32 i;
    *bytes = NULL;
    *length = 0;
    if (!started || recorded < WIRE_TICKS) return 0;
    recorded = 0;
    t0 = room_now_us();
    if (built_in)
    {
        network_capture_frame(&room, room_rules());
        f = &room.net.frame;
    }
    else
    {
        f = room_upstream_frame();
        if (!f) return 0;
        memset(truth.input, 0, sizeof truth.input);
        truth.edit_count[0] = truth.edit_count[1] = 0;
        if (f->epoch != known_epoch) must_rekey = 1;
        else if (world_serial) room_record_edits(f->tiles, WIRE_TICKS - 1u);
        /* A native host does not say which buttons were pressed; guess them from the motion. */
        for (i = 0; i < DELVE_PLAYERS; i++)
        {
            float vx = f->guests[i].body.vx;
            MotionInput in = { vx > 1 ? 1.0f : vx < -1 ? -1.0f : 0.0f, 0, 1, 0, 0 };
            uint32 t;
            for (t = 0; t < WIRE_TICKS; t++) truth.input[t][i] = in;
        }
    }
    key_length = 0;
    if (shared_talk.serial != f->talk.serial) { shared_talk = f->talk; talk_length = 0; }
    stats.snapshots++;
    if (!world_serial || must_rekey)
    {
        room_share_everything(f);
        return 1;
    }
    truth.frame = f;
    if (rock_length)
    {
        uint32 t;
        for (t = 0; t < WIRE_TICKS && rock_length; t++)
        {
            if (rock_edit_count + truth.edit_count[t] > ROOM_ROCK_EDITS) { rock_length = 0; break; }
            memcpy(rock_edits + rock_edit_count, truth.edits[t], truth.edit_count[t] * sizeof(uint32));
            rock_edit_count += truth.edit_count[t];
        }
    }
    wire_encode_begin(&c, snapshot_bytes, sizeof snapshot_bytes);
    wire_snapshot(&shared, &c, &truth);
    *length = wire_encode_end(&c);
    stats.last_snapshot_us = (uint32)(room_now_us() - t0);
    if (c.error)
    {
        /* Too much happened to describe as changes. */
        room_share_everything(f);
        *length = 0;
        return 1;
    }
    stats.snapshot_bytes += *length;
    *bytes = snapshot_bytes;
    return 1;
}

/* For the operator: kill -USR1. Nobody has to leave. */
void room_signs_clear(void) { signs_clear(&room.talk); world_dirty = 1; }

uint32 room_world_serial(void) { return world_serial; }

/* What was said and written, as of the last snapshot. A client that has heard
   up to another serial gets room_talk(that serial), valid until the next call. */
uint32 room_talk_serial(void) { return shared_talk.serial; }

const uint8 *room_talk(uint32 told, uint32 *length)
{
    if (told > shared_talk.serial) told = 0;               /* another host took over */
    if (!talk_length || talk_told != told)
    {
        talk_length = wire_talk_write(talk_bytes, &shared_talk, told);
        talk_told = told;
    }
    *length = talk_length;
    return talk_bytes;
}

/* The whole shared state as of the last snapshot. Valid until the next one. */
const uint8 *room_key(uint32 *length)
{
    static union { WireRock rock; WireKeyModels key; } scratch;
    WireCoder c;
    uint32 schema = DELVE_SCHEMA, i;
    uint8 *p = key_bytes + WIRE_KEY_HEAD;
    *length = 0;
    if (!world_serial) return NULL;
    if (!key_length)
    {
        if (!rock_length)
        {
            wire_encode_begin(&c, rock_bytes, sizeof rock_bytes);
            wire_rock(&c, shared.tiles, &scratch.rock);
            rock_length = wire_encode_end(&c);
            rock_edit_count = 0;
            if (c.error) { rock_length = 0; return NULL; }
        }
        memcpy(key_bytes, &schema, 4);
        memcpy(key_bytes + 4, &rock_length, 4);
        memcpy(key_bytes + 8, &rock_edit_count, 4);
        memcpy(p, rock_bytes, rock_length);
        p += rock_length;
        for (i = 0; i < rock_edit_count; i++, p += 3)
        {
            p[0] = (uint8)rock_edits[i];
            p[1] = (uint8)(rock_edits[i] >> 8);
            p[2] = (uint8)(rock_edits[i] >> 16);
        }
        wire_encode_begin(&c, p, (uint32)(key_bytes + sizeof key_bytes - p));
        wire_key_state(&shared, &c, &scratch.key);
        key_length = (uint32)(p - key_bytes) + wire_encode_end(&c);
        if (c.error) { key_length = 0; return NULL; }
        stats.keys++;
        stats.key_bytes += key_length;
    }
    *length = key_length;
    return key_bytes;
}

/* The private part that goes with a snapshot or a key. Zero while the shared
   state does not contain this miner yet; negative if a native host is full. */
int room_self(unsigned i, uint8 *out)
{
    RoomSession *s = &sessions[i];
    const Guest *g;
    uint32 slot = i + 1u, processed;
    if (!started || i >= guest_limit || !world_serial) return 0;
    if (s->peer)
    {
        MsStats st = ms_stats(s->peer);
        const NetFrame *f = (const NetFrame *)ms_latest(s->peer);
        if (st.full) return -1;
        if (!f || !st.slot) return 0;
        slot = st.slot;
        g = &f->guests[slot];
        processed = g->processed;
    }
    else
    {
        if (!s->session_id || room.net.sessions[slot] != s->session_id) return 0;
        g = &room.net.frame.guests[slot];
        /* Between commands the last one keeps applying, one tick at a time. Those
           still in the queue arrived together and count as done, or the browser
           would replay the whole burst on top of an old position. */
        processed = g->processed ? room_command_latest(s)->sequence + s->held : 0u;
    }
    if (!g->id || shared.guests[slot].id != (uint8)(g->id % 255u + 1u)) return 0;
    return (int)wire_self_write(out, &s->self, slot, g, processed, &shared.guests[slot]);
}

/* After a key the client knows nothing about itself. */
void room_self_reset(unsigned i)
{
    if (i < guest_limit) memset(&sessions[i].self, 0, sizeof sessions[i].self);
}
