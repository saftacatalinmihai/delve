/* Tests for the direct built-in room (no loopback UDP) and --upstream mode. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../server/room.c"

static int count_open_fds(int *sockets_out)
{
    DIR *dir = opendir("/proc/self/fd");
    struct dirent *ent;
    int total = 0, sockets = 0;
    assert(dir != NULL);
    while ((ent = readdir(dir)) != NULL)
    {
        char path[300], target[128];
        ssize_t n;
        if (ent->d_name[0] == '.') continue;
        total++;
        snprintf(path, sizeof path, "/proc/self/fd/%s", ent->d_name);
        n = readlink(path, target, sizeof target - 1);
        if (n > 0)
        {
            target[n] = '\0';
            if (!strncmp(target, "socket:", 7)) sockets++;
        }
    }
    closedir(dir);
    if (sockets_out) *sockets_out = sockets;
    return total;
}

static int apply_web_packet(NetFrame *replica, uint32 *slot_out, uint32 *tick_out,
                            uint8 *fmt_out, const void *packet_bytes, int length)
{
    uint32 header[4];
    const uint8 *bytes = (const uint8 *)packet_bytes;
    assert(length >= 17 && length <= (int)sizeof(NetFrame) + 17);
    memcpy(header, bytes, sizeof header);
    assert(header[0] == DELVE_SCHEMA);
    assert(header[1] >= 1 && header[1] < DELVE_PLAYERS);
    assert(header[2] > 0);
    assert(header[3] == sizeof(NetFrame));
    if (slot_out) *slot_out = header[1];
    if (tick_out) *tick_out = header[2];
    if (fmt_out) *fmt_out = bytes[16];
    if (bytes[16] == 0)
    {
        assert(length == (int)sizeof(NetFrame) + 17);
        memcpy(replica, bytes + 17, sizeof(NetFrame));
        return 1;
    }
    if (bytes[16] == 2)
    {
        int i = 17;
        uint32 end = 0;
        uint8 *dst = (uint8 *)replica;
        while (i < length)
        {
            uint32 at, n;
            assert(i + 2 <= length);
            at = ((uint32)bytes[i] | ((uint32)bytes[i + 1] << 8)) * 16u;
            i += 2;
            assert(at < sizeof(NetFrame) && at >= end);
            n = sizeof(NetFrame) - at < 16u ? (uint32)(sizeof(NetFrame) - at) : 16u;
            assert(i + (int)n <= length);
            memcpy(dst + at, bytes + i, n);
            i += (int)n;
            end = at + n;
        }
        return 1;
    }
    return 0;
}

static void test_limits_and_no_udp(void)
{
    int fds0, socks0, fds1, socks1, fds2, socks2;
    int handles[64];
    unsigned i;

    assert(room_max_limit() == DELVE_PLAYERS - 1u);
    assert(!room_set_limit(0));
    assert(!room_set_limit(DELVE_PLAYERS));
    assert(!room_set_limit(DELVE_PLAYERS + 100u));
    assert(room_set_limit(2));
    assert(room_start(NULL, 0, 1));
    assert(room_limit() == 2);

    /* Full room enforcement and slot 0 reserved. */
    {
        int a = room_join();
        int b = room_join();
        int c = room_join();
        assert(a >= 0 && b >= 0 && a != b);
        assert(c == -1);
        room_tick(1.0);
        room_snapshot();
        {
            const void *pa = NULL, *pb = NULL;
            NetFrame fa, fb;
            uint32 sa = 0, sb = 0, ta = 0, tb = 0;
            uint8 fmta = 9, fmtb = 9;
            int na = room_frame((unsigned)a, &pa);
            assert(na > 0 && apply_web_packet(&fa, &sa, &ta, &fmta, pa, na));
            int nb = room_frame((unsigned)b, &pb);
            assert(nb > 0 && apply_web_packet(&fb, &sb, &tb, &fmtb, pb, nb));
            assert(sa >= 1 && sa <= 2 && sb >= 1 && sb <= 2 && sa != sb);
            assert(fmta == 0 && fmtb == 0);
            assert(fa.guests[0].id == 0 && fb.guests[0].id == 0);
            assert(fa.guests[sa].id != 0 && fa.guests[sb].id != 0);
            assert(fa.guests[sa].id != fa.guests[sb].id);
        }
        room_leave((unsigned)a);
        room_leave((unsigned)b);
    }
    room_stop();

    /* Zero sockets or file descriptors allocated in built-in mode even at 64 guests. */
    fds0 = count_open_fds(&socks0);
    assert(room_set_limit(64));
    assert(room_start(NULL, 0, 1));
    fds1 = count_open_fds(&socks1);
    assert(fds1 == fds0 && socks1 == socks0);
    for (i = 0; i < 64; i++)
    {
        handles[i] = room_join();
        assert(handles[i] >= 0);
    }
    assert(room_join() == -1);
    room_tick(2.0);
    room_snapshot();
    fds2 = count_open_fds(&socks2);
    assert(fds2 == fds0 && socks2 == socks0);
    for (i = 0; i < 64; i++) room_leave((unsigned)handles[i]);
    room_stop();
}

static void test_join_leave_reuse_and_sleep(void)
{
    int a, b, c;
    const void *out = NULL;
    int n;
    NetFrame fa, fb, fc;
    uint32 sa = 0, sb = 0, sc = 0, ta = 0, tb = 0, tc = 0;
    uint8 fmt = 9;
    RoomStats st;
    uint32 id_a;
    Command cmd = {0};

    assert(room_set_limit(4));
    assert(room_start(NULL, 0, 1));

    /* Room sleeps when empty. */
    room_tick(1.0);
    room_tick(1.016);
    room_stats(&st);
    assert(st.sim_tick == 0 && st.active_sessions == 0);

    a = room_join();
    assert(a == 0);
    room_tick(2.0);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&fa, &sa, &ta, &fmt, out, n));
    assert(sa == 1 && ta == 1 && fmt == 0);
    id_a = fa.guests[1].id;
    assert(id_a >= 2 && fa.guests[0].id == 0);

    /* Move guest A and advance processed sequence. */
    cmd.sequence = 7;
    cmd.right = 1;
    cmd.speed = 255;
    cmd.aim = (Vector2){ 10.0f, 10.0f };
    assert(room_command((unsigned)a, &cmd, sizeof cmd, 2.01));
    room_tick(2.02);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&fa, &sa, &ta, &fmt, out, n));
    assert(fmt == 2 && fa.guests[1].processed == 7 && fa.guests[1].id == id_a);

    /* Leave and rejoin into the SAME slot BETWEEN ticks (no room_tick in between). */
    room_leave((unsigned)a);
    b = room_join();
    assert(b == a);

    /* Before the next room_tick, guest B MUST NOT receive guest A's snapshot! */
    assert(room_frame((unsigned)b, &out) == 0);

    /* Next tick spawns fresh guest B with new identity and processed == 0. */
    room_tick(2.04);
    room_snapshot();
    n = room_frame((unsigned)b, &out);
    assert(n > 0 && apply_web_packet(&fb, &sb, &tb, &fmt, out, n));
    assert(sb == 1 && fmt == 0);
    assert(fb.guests[1].id != 0 && fb.guests[1].id != id_a);
    assert(fb.guests[1].processed == 0);

    /* Leave slot 1, then leave slot 2 (last player), room sleeps, then join into slot 1:
       slot 2 must be cleared on the next tick and count must be 1. */
    c = room_join();
    assert(c == 1);
    room_tick(2.06);
    room_leave((unsigned)b);
    room_tick(2.08); /* clears slot 1 while slot 2 is active */
    room_leave((unsigned)c);
    room_tick(2.10); /* empty -> sleeps */
    a = room_join();
    assert(a == 0);
    room_tick(2.12);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&fc, &sc, &tc, &fmt, out, n));
    assert(sc == 1 && fc.guests[1].id != 0 && fc.guests[2].id == 0);
    assert(room.net.count == 1);

    room_stop();
}

static void test_command_validation_and_timeout(void)
{
    int a;
    Command cmd, bad;
    NetFrame f;
    const void *out = NULL;
    int n;
    uint32 slot, tick;
    uint8 fmt;
    float x_before, x_moving, vx_expired;

    assert(room_set_limit(4));
    assert(room_start(NULL, 0, 1));
    a = room_join();
    assert(a == 0);

    /* Invalid inputs rejected. */
    memset(&cmd, 0, sizeof cmd);
    assert(!room_command(99, &cmd, sizeof cmd, 1.0));
    assert(!room_command(1, &cmd, sizeof cmd, 1.0)); /* inactive slot */
    assert(!room_command((unsigned)a, NULL, sizeof cmd, 1.0));
    assert(!room_command((unsigned)a, &cmd, sizeof cmd - 1, 1.0));
    assert(!room_command((unsigned)a, &cmd, sizeof cmd + 1, 1.0));

    bad = cmd; bad.aim.x = NAN; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.aim.y = INFINITY; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.use = NET_BOW + 1; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.weapon = WEAPON_COUNT; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.recipe = RECIPE_COUNT + 1; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.slot = HOTBAR_COUNT; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.actions = 4; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.sequence = 5; bad.jump = 6; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));
    bad = cmd; bad.sequence = 5; bad.action_tick = 6; assert(!room_command((unsigned)a, &bad, sizeof bad, 1.0));

    /* Spawn and settle on ground first. */
    for (int t = 0; t < 20; t++) room_tick(1.0 + t / 60.0);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&f, &slot, &tick, &fmt, out, n));
    x_before = f.guests[1].body.x;

    /* Valid command: move right + jump + dash edge triggers. */
    cmd.sequence = 10;
    cmd.jump = 10;
    cmd.action_tick = 10;
    cmd.actions = ACT_DASH;
    cmd.right = 1;
    cmd.held = 1;
    cmd.speed = 255;
    cmd.aim = (Vector2){ x_before + 2.0f, f.guests[1].body.y };
    assert(room_command((unsigned)a, &cmd, sizeof cmd, 2.00));

    /* Decreasing sequence rejected. */
    bad = cmd; bad.sequence = 9; bad.jump = 9; bad.action_tick = 9;
    assert(!room_command((unsigned)a, &bad, sizeof bad, 2.01));

    /* Tick within 0.25s: moves right, jumps, dashes once. */
    room_tick(2.01);
    assert(room.net.frame.guests[1].processed == 10);
    assert(room.net.frame.guests[1].dash_time > 0.0f);
    assert(room.net.frame.guests[1].body.vx > 0.0f);
    for (int t = 1; t <= 10; t++) room_tick(2.01 + t / 60.0); /* up to 2.176 < 2.25 */
    x_moving = room.net.frame.guests[1].body.x;
    assert(x_moving > x_before + 0.5f);

    /* Stale input expires at >= 0.25s (now >= 2.25): idle fed, guest slows down, processed stays 10. */
    for (int t = 0; t < 30; t++) room_tick(2.26 + t / 60.0);
    vx_expired = room.net.frame.guests[1].body.vx;
    assert(fabsf(vx_expired) < 0.05f);
    assert(room.net.frame.guests[1].processed == 10);

    /* Subsequent command with higher sequence resumes control. */
    cmd.sequence = 11;
    cmd.left = 1;
    cmd.right = 0;
    assert(room_command((unsigned)a, &cmd, sizeof cmd, 3.00));
    room_tick(3.01);
    assert(room.net.frame.guests[1].processed == 11);
    assert(room.net.frame.guests[1].body.vx < 0.0f);

    /* Death in dedicated built-in mode must respawn guest, NOT set GM_DEAD. */
    player_damage(&room, &room.net.frame.guests[1].body, 999, 0.0f);
    assert(room.run->mode == GM_PLAYING);
    room_tick(3.02);
    assert(room.net.frame.guests[1].body.health > 0);
    assert(room.run->mode == GM_PLAYING);

    room_stop();
}

static void test_shared_encode_and_slow_clients(void)
{
    int clients[4];
    NetFrame replicas[4];
    const void *out = NULL;
    int n;
    uint32 slot, tick;
    uint8 fmt;
    RoomStats st0, st1;
    Command cmd = {0};
    double now = 1.0;

    assert(room_set_limit(8));
    assert(room_start(NULL, 0, 1));
    for (int i = 0; i < 4; i++)
    {
        clients[i] = room_join();
        assert(clients[i] == i);
    }

    /* Initial snapshot: all 4 get RAW keyframes with distinct per-client wire slots. */
    room_tick(now);
    room_snapshot();
    for (int i = 0; i < 4; i++)
    {
        n = room_frame((unsigned)clients[i], &out);
        assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fmt, out, n));
        assert(slot == (uint32)(i + 1) && fmt == 0);
        assert(!memcmp(&replicas[i], &room.net.frame, sizeof(NetFrame)));
    }

    /* Advance with movement: all 4 share baseline -> ONLY 1 encode call and 3 cache hits! */
    cmd.sequence = 1;
    cmd.right = 1;
    cmd.speed = 255;
    assert(room_command((unsigned)clients[0], &cmd, sizeof cmd, now));
    now += 0.05;
    room_tick(now);
    room_snapshot();
    room_stats(&st0);
    for (int i = 0; i < 4; i++)
    {
        n = room_frame((unsigned)clients[i], &out);
        assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fmt, out, n));
        assert(slot == (uint32)(i + 1) && fmt == 2);
        assert(!memcmp(&replicas[i], &room.net.frame, sizeof(NetFrame)));
    }
    room_stats(&st1);
    assert(st1.encode_calls == st0.encode_calls + 1);
    assert(st1.cache_misses == st0.cache_misses + 1);
    assert(st1.cache_hits == st0.cache_hits + 3);

    /* Slow client (client 3) misses 10 snapshots (< ROOM_HISTORY): recovers via delta from its actual last baseline. */
    for (int s = 0; s < 10; s++)
    {
        cmd.sequence++;
        assert(room_command((unsigned)clients[0], &cmd, sizeof cmd, now));
        now += 0.05;
        room_tick(now);
        room_snapshot();
        for (int i = 0; i < 3; i++)
        {
            n = room_frame((unsigned)clients[i], &out);
            assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fmt, out, n));
            assert(slot == (uint32)(i + 1) && fmt == 2);
            assert(!memcmp(&replicas[i], &room.net.frame, sizeof(NetFrame)));
        }
    }
    /* Client 3 now drains: must get a delta against its baseline from 10 snapshots ago and match bit-for-bit. */
    n = room_frame((unsigned)clients[3], &out);
    assert(n > 0 && apply_web_packet(&replicas[3], &slot, &tick, &fmt, out, n));
    assert(slot == 4 && fmt == 2);
    assert(!memcmp(&replicas[3], &room.net.frame, sizeof(NetFrame)));

    /* Slow client (client 3) misses 40 snapshots (> ROOM_HISTORY): must get a RAW keyframe resync! */
    room_stats(&st0);
    for (int s = 0; s < 40; s++)
    {
        cmd.sequence++;
        assert(room_command((unsigned)clients[0], &cmd, sizeof cmd, now));
        now += 0.05;
        room_tick(now);
        room_snapshot();
        for (int i = 0; i < 3; i++)
        {
            n = room_frame((unsigned)clients[i], &out);
            assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fmt, out, n));
            assert(!memcmp(&replicas[i], &room.net.frame, sizeof(NetFrame)));
        }
    }
    n = room_frame((unsigned)clients[3], &out);
    assert(n > 0 && apply_web_packet(&replicas[3], &slot, &tick, &fmt, out, n));
    assert(slot == 4 && fmt == 0);
    assert(!memcmp(&replicas[3], &room.net.frame, sizeof(NetFrame)));
    room_stats(&st1);
    assert(st1.slow_resyncs == st0.slow_resyncs + 1);

    /* Floor transition: dense changes exceed BLOCK_LIMIT -> RAW keyframe shared across all clients. */
    {
        uint32 old_epoch = room.net.frame.epoch;
        room.run->floor++;
        floor_enter(&room, &rules);
        assert(room.net.frame.epoch == old_epoch + 1);
        now += 0.05;
        room_tick(now);
        room_snapshot();
        room_stats(&st0);
        for (int i = 0; i < 4; i++)
        {
            n = room_frame((unsigned)clients[i], &out);
            assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fmt, out, n));
            assert(slot == (uint32)(i + 1) && fmt == 0);
            assert(replicas[i].epoch == old_epoch + 1);
            assert(!memcmp(&replicas[i], &room.net.frame, sizeof(NetFrame)));
        }
        room_stats(&st1);
        /* Only 1 encode attempt detects RAW fallback, remaining 3 hit cache! */
        assert(st1.encode_calls == st0.encode_calls + 1);
        assert(st1.cache_hits == st0.cache_hits + 3);
    }

    room_stop();
}

static void test_upstream_mode(void)
{
    static GameState native_host;
    MarshalHandleHeader *h = config_create_default();
    GameConfig cfg = config_read(h);
    uint16_t host_port;
    int g, got = 0;
    NetFrame replica;
    uint32 slot = 0, tick = 0;
    uint8 fmt = 9;

    marshal_handle_free(h);
    game_state_init(&native_host, &cfg);
    assert(save_layout_create(&native_host, 1));
    native_host.net.stream = ms_open(NULL, 0, DELVE_SCHEMA, sizeof(NetFrame), sizeof(Command), 4);
    assert(native_host.net.stream != NULL);
    native_host.run->rng_state = 77;
    run_start(&native_host, &cfg);
    host_port = ms_port(native_host.net.stream);

    assert(room_set_limit(2));
    assert(room_start("127.0.0.1", host_port, 0));
    g = room_join();
    assert(g == 0);
    for (int t = 1; t <= 30; t++)
    {
        double now = t / 60.0;
        const void *out = NULL;
        int n;
        room_tick(now);
        ms_poll(native_host.net.stream, now);
        network_host_tick(&native_host, &cfg, (Command){ .sequence = (uint32)t });
        room_tick(now);
        n = room_frame((unsigned)g, &out);
        if (n > 0)
        {
            assert(apply_web_packet(&replica, &slot, &tick, &fmt, out, n));
            assert(slot >= 1 && replica.guests[slot].id != 0);
            got = 1;
            break;
        }
    }
    assert(got);
    room_leave((unsigned)g);
    room_stop();
    ms_close(native_host.net.stream);
}

static int find_quarantine_file(const char *dir_path, const char *prefix)
{
    DIR *dir = opendir(dir_path);
    struct dirent *ent;
    size_t plen = strlen(prefix);
    int found = 0;
    assert(dir != NULL);
    while ((ent = readdir(dir)) != NULL)
    {
        if (!strncmp(ent->d_name, prefix, plen)) found++;
    }
    closedir(dir);
    return found;
}

static void write_bytes_file(const char *path, const void *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(data, 1, len, f) == len);
    assert(fclose(f) == 0);
}

static size_t read_bytes_file(const char *path, uint8 *out, size_t cap)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    assert(f != NULL);
    n = fread(out, 1, cap, f);
    fclose(f);
    return n;
}

static void test_persistence_and_recovery(void)
{
    char dir_tmpl[] = "/tmp/delve_room_persist_XXXXXX";
    char *dir = mkdtemp(dir_tmpl);
    char save_path[384], prev_path[400], tmp_path[400], prev_tmp_path[400], export_path[400];
    uint8 saved_tiles[WORLD_HEIGHT][WORLD_WIDTH];
    int32 saved_surface[WORLD_WIDTH];
    uint32 saved_seed, saved_floor, saved_gold, saved_kills, saved_level, saved_xp;
    uint32 saved_seals, saved_gear, saved_tonics, saved_wardens, saved_inv[ITEM_COUNT];
    int32 saved_px, saved_py;
    int g0, g1, n;
    const void *out = NULL;
    NetFrame replica;
    uint32 slot = 0, tick = 0;
    uint8 fmt = 9;
    RoomStats st;
    struct stat st_main, st_prev;

    assert(dir != NULL);
    snprintf(save_path, sizeof save_path, "%s/world.marshal", dir);
    snprintf(prev_path, sizeof prev_path, "%s.prev", save_path);
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp", save_path);
    snprintf(prev_tmp_path, sizeof prev_tmp_path, "%s.prev.tmp", save_path);
    snprintf(export_path, sizeof export_path, "%s/exported.marshal", dir);

    /* 1. Fresh persistent room creates initial save immediately. */
    assert(room_set_limit(4));
    assert(room_set_save_path(save_path));
    assert(room_set_save_interval(0.2));
    assert(room_start(NULL, 0, 1));
    assert(stat(save_path, &st_main) == 0 && st_main.st_size > 0);
    room_stats(&st);
    assert(st.saves_written >= 1 && st.save_failures == 0 && st.recovered_from_prev == 0);

    /* 2. Join two guests, mutate terrain, inventory, upgrades, progression, and floor. */
    g0 = room_join();
    g1 = room_join();
    assert(g0 == 0 && g1 == 1);
    room_tick(1.0);
    room_snapshot();
    {
        int32 cx = WORLD_WIDTH / 2;
        int32 cy = room.surface_y[cx];
        world_tile_set(&room, cx, cy, TK_AIR);
        world_tile_set(&room, cx, cy + 1, TK_AIR);
        world_tile_set(&room, cx + 1, cy - 1, TK_TORCH);
        room.run->gold += 42u;
        room.run->kills += 5u;
        room.run->seals = 2u;
        room.run->gear |= GEAR(DRILL) | GEAR(WINGS);
        room.run->level = 3u;
        room.run->xp = 7u;
        room.run->tonics = 4u;
        room.run->wardens = 1u;
        room.run->inventory[TK_COPPER] += 11u;
        room.run->inventory[TK_IRON] += 6u;
        room.run->floor = 2u;
    }
    /* Periodic checkpoint via room_tick + synchronous save creates independent .prev inode. */
    room_tick(1.5);
    assert(room_save_now());
    assert(stat(save_path, &st_main) == 0 && stat(prev_path, &st_prev) == 0);
    assert(st_main.st_ino != st_prev.st_ino);

    /* Snapshot ground truth before clean stop. */
    saved_seed = room.run->run_seed;
    saved_floor = room.run->floor;
    saved_gold = room.run->gold;
    saved_kills = room.run->kills;
    saved_level = room.run->level;
    saved_xp = room.run->xp;
    saved_seals = room.run->seals;
    saved_gear = room.run->gear;
    saved_tonics = room.run->tonics;
    saved_wardens = room.run->wardens;
    saved_px = room.run->portal_x;
    saved_py = room.run->portal_y;
    memcpy(saved_inv, room.run->inventory, sizeof saved_inv);
    memcpy(saved_surface, room.surface_y, sizeof saved_surface);
    memcpy(saved_tiles, room.tiles, sizeof saved_tiles);

    /* Leave one guest connected at shutdown to ensure no ghost guest survives restart. */
    room_leave((unsigned)g1);
    room_stop();

    /* 3. Simulate leftover interrupted .tmp and .prev.tmp files next to valid world.marshal. */
    write_bytes_file(tmp_path, "truncated-partial-write", 23);
    write_bytes_file(prev_tmp_path, "partial-prev", 12);

    /* Restart: must load exact world, ignore/clean stale .tmp files, and have ZERO ghost guests. */
    assert(room_start(NULL, 0, 1));
    assert(stat(tmp_path, &st_main) != 0 && errno == ENOENT);
    assert(stat(prev_tmp_path, &st_main) != 0 && errno == ENOENT);
    room_stats(&st);
    assert(st.recovered_from_prev == 0 && st.active_sessions == 0);
    assert(room.net.count == 0);
    for (unsigned i = 0; i < DELVE_PLAYERS; i++) assert(room.net.frame.guests[i].id == 0);

    g0 = room_join();
    assert(g0 == 0);
    room_tick(2.0);
    room_snapshot();
    n = room_frame((unsigned)g0, &out);
    assert(n > 0 && apply_web_packet(&replica, &slot, &tick, &fmt, out, n));
    assert(slot == 1 && fmt == 0);
    assert(replica.guests[0].id == 0 && replica.guests[1].id != 0 && replica.guests[2].id == 0);
    assert(room.net.count == 1);
    assert(replica.seed == saved_seed && replica.floor == saved_floor);
    assert(replica.gold == saved_gold && replica.kills == saved_kills);
    assert(replica.level == saved_level && replica.xp == saved_xp);
    assert(replica.seals == saved_seals && replica.gear == saved_gear);
    assert(replica.tonics == saved_tonics && replica.wardens == saved_wardens);
    assert(replica.portal_x == saved_px && replica.portal_y == saved_py);
    assert(!memcmp(replica.inventory, saved_inv, sizeof saved_inv));
    assert(!memcmp(replica.surface_y, saved_surface, sizeof saved_surface));
    assert(!memcmp(replica.tiles, saved_tiles, sizeof saved_tiles));

    /* 4. Create a second distinct generation: state S1 in .prev (gold=saved_gold), state S2 in latest (gold+100). */
    assert(room_save_now()); /* latest = S1, prev = S1 */
    room.run->gold = saved_gold + 100u;
    room_tick(2.05); /* < save_interval (0.2s), so only room_save_now() commits S2 */
    assert(room_save_now()); /* latest = S2 (gold+100), prev = S1 (saved_gold) */
    room_stop();

    /* Corrupt latest world.marshal in-place (flip bytes inside tiles so Marshal structure stays valid but checksum fails). */
    {
        FILE *f = fopen(save_path, "r+b");
        uint8 b = 0;
        assert(f != NULL);
        assert(fseek(f, 300000L, SEEK_SET) == 0);
        assert(fread(&b, 1, 1, f) == 1);
        b ^= 0x55u;
        assert(fseek(f, 300000L, SEEK_SET) == 0);
        assert(fwrite(&b, 1, 1, f) == 1);
        assert(fclose(f) == 0);
    }

    /* Restart: must quarantine damaged latest, recover S1 from .prev, and restore world.marshal. */
    assert(room_start(NULL, 0, 1));
    room_stats(&st);
    assert(st.recovered_from_prev == 1);
    assert(room.run->gold == saved_gold);
    assert(!memcmp(room.tiles, saved_tiles, sizeof saved_tiles));
    assert(find_quarantine_file(dir, "world.marshal.corrupt.") == 1);
    room_stop();

    /* Subsequent restart loads the restored world.marshal cleanly without re-recovering. */
    assert(room_start(NULL, 0, 1));
    room_stats(&st);
    assert(st.recovered_from_prev == 0);
    assert(room.run->gold == saved_gold);
    room_stop();

    /* 5. Missing latest snapshot with valid .prev recovers cleanly. */
    assert(unlink(save_path) == 0);
    assert(room_start(NULL, 0, 1));
    room_stats(&st);
    assert(st.recovered_from_prev == 1);
    assert(room.run->gold == saved_gold);
    assert(stat(save_path, &st_main) == 0);
    room_stop();

    /* 6. Semantic invariant check catches invalid tile even if checksum was recomputed. */
    {
        static uint64 bad_buf[SAVE_BUFFER_BYTES / 8u];
        static GameState scratch_g;
        size_t sz = read_bytes_file(save_path, (uint8 *)bad_buf, sizeof bad_buf);
        uint64 chk_off, zero = 0u, chk;
        assert(sz > 0 && save_bind(&scratch_g, (uint8 *)bad_buf, (uint64)sz));
        scratch_g.tiles[5][5] = TK_COUNT + 3u;
        chk_off = (uint64)((uint8 *)&scratch_g.run->checksum - (uint8 *)bad_buf);
        memcpy((uint8 *)bad_buf + chk_off, &zero, 8u);
        chk = snapshot_checksum((const uint8 *)bad_buf, (uint64)sz);
        memcpy((uint8 *)bad_buf + chk_off, &chk, 8u);
        write_bytes_file(save_path, bad_buf, sz);
    }
    assert(room_start(NULL, 0, 1));
    room_stats(&st);
    assert(st.recovered_from_prev == 1);
    assert(room.tiles[5][5] < TK_COUNT);
    assert(find_quarantine_file(dir, "world.marshal.corrupt.") == 2);
    room_stop();

    /* 7. Incompatible save_version MUST fail closed and NEVER overwrite or downgrade! */
    {
        uint8 before[SAVE_BUFFER_BYTES], after[SAVE_BUFFER_BYTES];
        MarshalHandleHeader *h = marshal_handle_create_root(4096, "DelveSave", MARSHAL_STRUCT_UNIT_NONE, "Future save");
        size_t fsz;
        assert(h != NULL);
        marshal_uint32_root_set_create(h, "save_version", SAVE_VERSION + 1u);
        marshal_uint32_root_set_create(h, "world_width", WORLD_WIDTH);
        marshal_uint32_root_set_create(h, "world_height", WORLD_HEIGHT);
        fsz = marshal_handle_write_buffer_size(h);
        assert(fsz > 0 && fsz <= sizeof before);
        marshal_handle_write_buffer(h, before);
        marshal_handle_free(h);
        write_bytes_file(save_path, before, fsz);

        assert(!room_start(NULL, 0, 1));
        assert(read_bytes_file(save_path, after, sizeof after) == fsz);
        assert(!memcmp(before, after, fsz));
    }

    /* 8. Both latest and .prev corrupt MUST fail closed and leave files untouched! */
    {
        const char *g1_msg = "corrupt-primary-bytes";
        const char *g2_msg = "corrupt-prev-bytes";
        uint8 buf1[64], buf2[64];
        write_bytes_file(save_path, g1_msg, strlen(g1_msg));
        write_bytes_file(prev_path, g2_msg, strlen(g2_msg));
        assert(!room_start(NULL, 0, 1));
        assert(read_bytes_file(save_path, buf1, sizeof buf1) == strlen(g1_msg));
        assert(!memcmp(buf1, g1_msg, strlen(g1_msg)));
        assert(read_bytes_file(prev_path, buf2, sizeof buf2) == strlen(g2_msg));
        assert(!memcmp(buf2, g2_msg, strlen(g2_msg)));
    }

    /* 9. --save cannot be combined with --upstream, and unwritable path fails closed. */
    assert(!room_start("127.0.0.1", 7777, 0));
    assert(room_set_save_path("/tmp/nonexistent_delve_dir_zzz/world.marshal"));
    assert(!room_start(NULL, 0, 1));

    /* 10. Carry-forward export from NetFrame -> persistent room preserves exact world and refuses overwrite. */
    assert(room_export_save_from_frame(export_path, &replica, (uint32)sizeof replica));
    assert(!room_export_save_from_frame(export_path, &replica, (uint32)sizeof replica));
    assert(room_set_save_path(export_path));
    assert(room_start(NULL, 0, 1));
    assert(room.run->run_seed == saved_seed && room.run->floor == saved_floor);
    assert(room.run->gold == saved_gold && room.run->kills == saved_kills);
    assert(room.run->level == saved_level && room.run->xp == saved_xp);
    assert(room.run->seals == saved_seals && room.run->gear == saved_gear);
    assert(room.run->tonics == saved_tonics && room.run->wardens == saved_wardens);
    assert(!memcmp(room.run->inventory, saved_inv, sizeof saved_inv));
    assert(!memcmp(room.surface_y, saved_surface, sizeof saved_surface));
    assert(!memcmp(room.tiles, saved_tiles, sizeof saved_tiles));
    assert(room.net.count == 0);
    room_stop();

    /* Restore default in-memory mode and clean up temp dir. */
    assert(room_set_save_path(NULL));
    {
        DIR *d = opendir(dir);
        struct dirent *ent;
        assert(d != NULL);
        while ((ent = readdir(d)) != NULL)
        {
            char p[512];
            if (ent->d_name[0] == '.') continue;
            snprintf(p, sizeof p, "%s/%s", dir, ent->d_name);
            unlink(p);
        }
        closedir(d);
        rmdir(dir);
    }
}

int main(void)
{
    test_limits_and_no_udp();
    test_join_leave_reuse_and_sleep();
    test_command_validation_and_timeout();
    test_shared_encode_and_slow_clients();
    test_upstream_mode();
    test_persistence_and_recovery();
    puts("direct room tests passed (limits, zero UDP, slot reuse, validation, timeout, shared encode, slow resync, floor transition, upstream, persistence & recovery)");
    return 0;
}
