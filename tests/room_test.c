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
                            uint16 *flags_out, uint32 *count_out, int has_baseline,
                            const void *packet_bytes, int length)
{
    uint32 slot = 0u, tick = 0u, count = 0u;
    uint16 flags = 0u;
    if (length <= 0 || length > (int)WW_PACKET_MAX) return 0;
    if (!ww_decode_packet(replica, &slot, &tick, &count, &flags, has_baseline,
                          (const uint8 *)packet_bytes, (uint32)length))
        return 0;
    assert(frame_valid(replica));
    if (slot_out) *slot_out = slot;
    if (tick_out) *tick_out = tick;
    if (flags_out) *flags_out = flags;
    if (count_out) *count_out = count;
    return 1;
}

static void assert_aoi_tiles_match(const NetFrame *replica, const NetFrame *truth, uint32 slot)
{
    int32 pcx = clamp_int32((int32)floorf(truth->guests[slot].body.x) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_COLS - 1);
    int32 pcy = clamp_int32((int32)floorf(truth->guests[slot].body.y) >> (int32)WW_CHUNK_SHIFT, 0, (int32)WW_CHUNK_ROWS - 1);
    int32 cx, cy;
    for (cy = pcy - WW_AOI_RY; cy <= pcy + WW_AOI_RY; cy++)
    {
        if (cy < 0 || cy >= (int32)WW_CHUNK_ROWS) continue;
        for (cx = pcx - WW_AOI_RX; cx <= pcx + WW_AOI_RX; cx++)
        {
            uint32 x0, y0, x1, y1, tx, ty;
            if (cx < 0 || cx >= (int32)WW_CHUNK_COLS) continue;
            x0 = (uint32)cx * WW_CHUNK_SIZE;
            y0 = (uint32)cy * WW_CHUNK_SIZE;
            x1 = x0 + WW_CHUNK_SIZE > WORLD_WIDTH ? WORLD_WIDTH : x0 + WW_CHUNK_SIZE;
            y1 = y0 + WW_CHUNK_SIZE > WORLD_HEIGHT ? WORLD_HEIGHT : y0 + WW_CHUNK_SIZE;
            for (ty = y0; ty < y1; ty++)
                for (tx = x0; tx < x1; tx++)
                    assert(replica->tiles[ty][tx] == truth->tiles[ty][tx]);
        }
    }
}

static void test_wire_codec_and_fuzz(void)
{
    uint8 raw[4096], comp[4096], out[4096];
    uint32 i, n, dec;
    uint32 rng = 0x12345678u;

    /* LZ4 round-trip on compressible, repetitive, and pseudo-random payloads. */
    for (i = 0; i < 4096; i++) raw[i] = (uint8)((i / 17u) & 0xFFu);
    n = ww_lz4_compress(comp, sizeof comp, raw, 4096);
    assert(n > 0 && n < 4096);
    dec = ww_lz4_decompress(out, 4096, comp, n);
    assert(dec == 4096 && !memcmp(raw, out, 4096));

    /* Truncated / corrupted LZ4 streams must never overrun dst or succeed falsely. */
    for (i = 0; i < n; i++)
    {
        uint32 r = ww_lz4_decompress(out, 4096, comp, i);
        assert(r == 0 || r < 4096);
    }
    /* Zip-bomb / huge match length / zero offset rejection. */
    {
        uint8 zero_off[] = { 0x10, 0xAA, 0x00, 0x00 };
        uint8 bomb[] = { 0x1F, 0x41, 0x01, 0x00, 255, 255, 255, 255, 255, 255 };
        assert(ww_lz4_decompress(out, 16, zero_off, sizeof zero_off) == 0);
        assert(ww_lz4_decompress(out, 16, bomb, sizeof bomb) == 0);
    }

    /* Fuzz ww_decode_packet with mutated/random/truncated inputs: must never crash or pass invalid packets. */
    {
        static NetFrame scratch;
        uint8 pkt[256];
        uint32 s = 0, t = 0, cnt = 0;
        uint16 fl = 0;
        for (i = 0; i < 500; i++)
        {
            uint32 plen = rng_next(&rng) % sizeof pkt;
            uint32 j;
            for (j = 0; j < plen; j++) pkt[j] = (uint8)rng_next(&rng);
            if (plen >= 16)
            {
                uint32 schema = DELVE_SCHEMA;
                memcpy(pkt, &schema, 4);
            }
            (void)ww_decode_packet(&scratch, &s, &t, &cnt, &fl, (i & 1) != 0, pkt, plen);
        }
    }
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
            uint32 sa = 0, sb = 0, ta = 0, tb = 0, ca = 0, cb = 0;
            uint16 fla = 0, flb = 0;
            int na = room_frame((unsigned)a, &pa);
            assert(na > 0 && apply_web_packet(&fa, &sa, &ta, &fla, &ca, 0, pa, na));
            int nb = room_frame((unsigned)b, &pb);
            assert(nb > 0 && apply_web_packet(&fb, &sb, &tb, &flb, &cb, 0, pb, nb));
            assert(sa >= 1 && sa <= 2 && sb >= 1 && sb <= 2 && sa != sb);
            assert((fla & WW_FLAG_RESET) && (flb & WW_FLAG_RESET));
            assert(ca == 2 && cb == 2);
            assert(fa.guests[0].id == 0 && fb.guests[0].id == 0);
            assert(fa.guests[sa].id != 0 && fa.guests[sb].id != 0);
            assert(fa.guests[sa].id != fb.guests[sb].id);
            /* Initial spatial join must be dramatically smaller than raw 377 KiB NetFrame. */
            assert(na < 12000 && nb < 12000);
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
    uint32 sa = 0, sb = 0, sc = 0, ta = 0, tb = 0, tc = 0, cnt = 0;
    uint16 fl = 0;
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
    assert(n > 0 && apply_web_packet(&fa, &sa, &ta, &fl, &cnt, 0, out, n));
    assert(sa == 1 && ta == 1 && (fl & WW_FLAG_RESET) && cnt == 1);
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
    assert(n > 0 && apply_web_packet(&fa, &sa, &ta, &fl, &cnt, 1, out, n));
    assert(!(fl & WW_FLAG_RESET) && fa.guests[1].processed == 7 && fa.guests[1].id == id_a);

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
    assert(n > 0 && apply_web_packet(&fb, &sb, &tb, &fl, &cnt, 0, out, n));
    assert(sb == 1 && (fl & WW_FLAG_RESET));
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
    assert(n > 0 && apply_web_packet(&fc, &sc, &tc, &fl, &cnt, 0, out, n));
    assert(sc == 1 && fc.guests[1].id != 0 && fc.guests[2].id == 0 && cnt == 1);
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
    uint32 slot, tick, cnt;
    uint16 fl;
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
    assert(n > 0 && apply_web_packet(&f, &slot, &tick, &fl, &cnt, 0, out, n));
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
    uint32 slot, tick, cnt;
    uint16 fl;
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

    /* Initial snapshot: all 4 get compact spatial RESET frames, sharing ONE cell entity encode! */
    room_tick(now);
    room_snapshot();
    room_stats(&st0);
    for (int i = 0; i < 4; i++)
    {
        n = room_frame((unsigned)clients[i], &out);
        assert(n > 0 && n < 12000);
        assert(apply_web_packet(&replicas[i], &slot, &tick, &fl, &cnt, 0, out, n));
        assert(slot == (uint32)(i + 1) && (fl & WW_FLAG_RESET) && cnt == 4);
        assert_aoi_tiles_match(&replicas[i], &room.net.frame, slot);
        assert(!memcmp(&replicas[i].guests[slot], &room.net.frame.guests[slot], sizeof(Guest)));
    }
    room_stats(&st1);
    assert(st1.encode_calls == st0.encode_calls + 1);
    assert(st1.cache_hits == st0.cache_hits + 3);

    /* Advance with movement: all 4 in spawn cell share ONE entity encode and 3 cache hits! */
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
        assert(n > 0 && n < 1024);
        assert(apply_web_packet(&replicas[i], &slot, &tick, &fl, &cnt, 1, out, n));
        assert(slot == (uint32)(i + 1) && !(fl & WW_FLAG_RESET) && cnt == 4);
        assert(!memcmp(&replicas[i].guests[slot], &room.net.frame.guests[slot], sizeof(Guest)));
        assert(fabsf(replicas[i].guests[1].body.x - room.net.frame.guests[1].body.x) <= 0.05f);
    }
    room_stats(&st1);
    assert(st1.encode_calls == st0.encode_calls + 1);
    assert(st1.cache_misses == st0.cache_misses + 1);
    assert(st1.cache_hits == st0.cache_hits + 3);

    /* Slow client (client 3) misses 10 snapshots with tile edits: recovers cleanly via 4-byte edits. */
    for (int s = 0; s < 10; s++)
    {
        cmd.sequence++;
        assert(room_command((unsigned)clients[0], &cmd, sizeof cmd, now));
        if (s == 3) world_tile_set(&room, WORLD_WIDTH / 2 + 2, room.surface_y[WORLD_WIDTH / 2] + 1, TK_AIR);
        now += 0.05;
        room_tick(now);
        room_snapshot();
        for (int i = 0; i < 3; i++)
        {
            n = room_frame((unsigned)clients[i], &out);
            assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fl, &cnt, 1, out, n));
            assert(!(fl & WW_FLAG_RESET));
            assert_aoi_tiles_match(&replicas[i], &room.net.frame, slot);
        }
    }
    n = room_frame((unsigned)clients[3], &out);
    assert(n > 0 && apply_web_packet(&replicas[3], &slot, &tick, &fl, &cnt, 1, out, n));
    assert(slot == 4 && !(fl & WW_FLAG_RESET));
    assert_aoi_tiles_match(&replicas[3], &room.net.frame, 4);

    /* Slow client (client 3) misses 80 snapshots + >70 tile edits (> ROOM_TILE_DIFF_MAX):
       recovers seamlessly via cached RLE chunk resync WITHOUT a full-world reset! */
    room_stats(&st0);
    for (int s = 0; s < 80; s++)
    {
        int32 ex = WORLD_WIDTH / 2 - 4 + (s % 12);
        int32 ey = room.surface_y[WORLD_WIDTH / 2] + 2 + (s / 12);
        uint8 cur_t = world_tile_get(&room, ex, ey);
        world_tile_set(&room, ex, ey, cur_t == TK_AIR ? TK_STONE : TK_AIR);
        cmd.sequence++;
        assert(room_command((unsigned)clients[0], &cmd, sizeof cmd, now));
        now += 0.05;
        room_tick(now);
        room_snapshot();
        for (int i = 0; i < 3; i++)
        {
            n = room_frame((unsigned)clients[i], &out);
            assert(n > 0 && apply_web_packet(&replicas[i], &slot, &tick, &fl, &cnt, 1, out, n));
            assert_aoi_tiles_match(&replicas[i], &room.net.frame, slot);
        }
    }
    n = room_frame((unsigned)clients[3], &out);
    assert(n > 0 && n < 2048);
    assert(apply_web_packet(&replicas[3], &slot, &tick, &fl, &cnt, 1, out, n));
    assert(slot == 4 && !(fl & WW_FLAG_RESET));
    assert_aoi_tiles_match(&replicas[3], &room.net.frame, 4);
    room_stats(&st1);
    assert(st1.slow_resyncs > st0.slow_resyncs);

    /* Floor transition: increments epoch -> WW_FLAG_RESET with compact spatial chunks, shared entity blob! */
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
            assert(n > 0 && n < 12000);
            assert(apply_web_packet(&replicas[i], &slot, &tick, &fl, &cnt, 1, out, n));
            assert(slot == (uint32)(i + 1) && (fl & WW_FLAG_RESET));
            assert(replicas[i].epoch == old_epoch + 1);
            assert_aoi_tiles_match(&replicas[i], &room.net.frame, slot);
        }
        room_stats(&st1);
        assert(st1.encode_calls == st0.encode_calls + 1);
        assert(st1.cache_hits == st0.cache_hits + 3);
    }

    room_stop();
}

static void test_spatial_aoi_chunks_and_return(void)
{
    int a, b;
    NetFrame ra, rb;
    const void *out = NULL;
    int n;
    uint32 sa = 0, sb = 0, ta = 0, tb = 0, ca = 0, cb = 0;
    uint16 fla = 0, flb = 0;
    double now = 1.0;
    int32 spawn_x = WORLD_WIDTH / 2;
    int32 spawn_y;

    assert(room_set_limit(8));
    assert(room_start(NULL, 0, 1));
    a = room_join();
    b = room_join();
    assert(a == 0 && b == 1);

    room_tick(now);
    room_snapshot();
    spawn_y = room.surface_y[spawn_x];
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&ra, &sa, &ta, &fla, &ca, 0, out, n));
    n = room_frame((unsigned)b, &out);
    assert(n > 0 && apply_web_packet(&rb, &sb, &tb, &flb, &cb, 0, out, n));
    /* Initially both are at spawn: each sees the other, and count == 2. */
    assert(ca == 2 && cb == 2);
    assert(ra.guests[2].id != 0 && rb.guests[1].id != 0);

    /* Move player A far away (>250 tiles west) while player B stays at spawn. */
    room.net.frame.guests[1].body.x = 120.0f;
    room.net.frame.guests[1].body.y = (float)(room.surface_y[120] - 2);
    /* Spawn a regular enemy near B and a Hollow Warden near B (far from A). */
    room.run->enemy_count = 2;
    memset(&room.enemies[0], 0, sizeof(Enemy));
    room.enemies[0].kind = EK_SLIME;
    room.enemies[0].width = ENEMY_INFO[EK_SLIME].width;
    room.enemies[0].height = ENEMY_INFO[EK_SLIME].height;
    room.enemies[0].health = 6;
    room.enemies[0].x = (float)spawn_x;
    room.enemies[0].y = (float)(spawn_y - 1);
    memset(&room.enemies[1], 0, sizeof(Enemy));
    room.enemies[1].kind = EK_WARDEN;
    room.enemies[1].width = ENEMY_INFO[EK_WARDEN].width;
    room.enemies[1].height = ENEMY_INFO[EK_WARDEN].height;
    room.enemies[1].health = 76;
    room.enemies[1].x = (float)spawn_x;
    room.enemies[1].y = (float)(spawn_y - 3);

    now += 0.05;
    room_tick(now);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&ra, &sa, &ta, &fla, &ca, 1, out, n));
    n = room_frame((unsigned)b, &out);
    assert(n > 0 && apply_web_packet(&rb, &sb, &tb, &flb, &cb, 1, out, n));

    /* Spatial filtering: A and B no longer receive each other, yet total_players is STILL 2! */
    assert(ca == 2 && cb == 2);
    assert(ra.guests[2].id == 0);
    assert(rb.guests[1].id == 0);
    /* A does NOT receive the distant slime, but DOES receive the Hollow Warden boss worldwide! */
    assert(ra.enemy_count == 1 && ra.enemies[0].kind == EK_WARDEN);
    assert(rb.enemy_count == 2);
    /* A received fresh terrain chunks around x=120! */
    assert_aoi_tiles_match(&ra, &room.net.frame, 1);

    /* While A is 280 tiles away, B digs a pit at spawn and opens shrine 0! */
    world_tile_set(&room, spawn_x, spawn_y, TK_AIR);
    world_tile_set(&room, spawn_x, spawn_y + 1, TK_AIR);
    world_tile_set(&room, spawn_x + 1, spawn_y, TK_TORCH);
    {
        Vector2 sh0 = shrine(&room, 0);
        world_tile_set(&room, (int32)sh0.x, (int32)sh0.y, TK_AIR);
        room.run->seals = 1;
    }
    now += 0.05;
    room_tick(now);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&ra, &sa, &ta, &fla, &ca, 1, out, n));
    /* Even 280 tiles away, A immediately receives global progression & shrine tile update! */
    assert(ra.seals == 1);
    {
        Vector2 sh0 = shrine(&room, 0);
        assert(ra.tiles[(int32)sh0.y][(int32)sh0.x] == TK_AIR);
    }

    /* Now A returns back to spawn: A must receive the updated spawn chunk with B's pit & torch,
       and see B again cleanly! */
    room.net.frame.guests[1].body.x = (float)spawn_x;
    room.net.frame.guests[1].body.y = (float)(spawn_y - 2);
    now += 0.05;
    room_tick(now);
    room_snapshot();
    n = room_frame((unsigned)a, &out);
    assert(n > 0 && apply_web_packet(&ra, &sa, &ta, &fla, &ca, 1, out, n));
    assert(ra.guests[2].id != 0);
    assert(ra.tiles[spawn_y][spawn_x] == TK_AIR);
    assert(ra.tiles[spawn_y + 1][spawn_x] == TK_AIR);
    assert(ra.tiles[spawn_y][spawn_x + 1] == TK_TORCH);
    assert_aoi_tiles_match(&ra, &room.net.frame, 1);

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
    uint32 slot = 0, tick = 0, cnt = 0;
    uint16 fl = 0;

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
    assert(!room_export_frame());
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
            assert(apply_web_packet(&replica, &slot, &tick, &fl, &cnt, 0, out, n));
            assert(slot >= 1 && replica.guests[slot].id != 0 && (fl & WW_FLAG_RESET));
            got = 1;
            break;
        }
    }
    assert(got);
    /* Edit a previously delivered tile while its owner is outside the AOI. */
    int x = (int)replica.guests[slot].body.x, y = (int)replica.guests[slot].body.y;
    uint8 original = replica.tiles[y][x];
    native_host.tiles[y][x] = original == TK_DIRT ? TK_STONE : TK_DIRT;
    for (int step = 0; step < 2; step++)
    {
        native_host.net.frame.guests[slot].body.x = step ? (float)x : 120.0f;
        got = 0;
        for (int t = 0; t < 30 && !got; t++)
        {
            double now = (32 + step * 30 + t) / 60.0;
            const void *out = NULL;
            ms_poll(native_host.net.stream, now);
            network_publish(&native_host, &cfg);
            room_tick(now);
            int n = room_frame((unsigned)g, &out);
            if (n > 0)
            {
                assert(apply_web_packet(&replica, &slot, &tick, &fl, &cnt, 1, out, n));
                got = replica.guests[slot].body.x == native_host.net.frame.guests[slot].body.x;
            }
        }
        assert(got);
        assert(replica.tiles[y][x] == (step ? native_host.tiles[y][x] : original));
    }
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
    uint32 slot = 0, tick = 0, cnt = 0;
    uint16 fl = 0;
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
    assert(room_set_session_full((unsigned)g0, 1));
    room_tick(2.0);
    room_snapshot();
    n = room_frame((unsigned)g0, &out);
    assert(n > 0 && apply_web_packet(&replica, &slot, &tick, &fl, &cnt, 0, out, n));
    assert(slot == 1 && (fl & (WW_FLAG_RESET | WW_FLAG_FULL_WORLD)) == (WW_FLAG_RESET | WW_FLAG_FULL_WORLD));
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
    /* A checkerboard exceeds one web packet. Never mark a partial RESET full. */
    assert(room_start(NULL, 0, 0));
    g0 = room_join();
    assert(g0 == 0 && room_set_session_full((unsigned)g0, 1));
    room_tick(1.0);
    for (int y = 0; y < WORLD_HEIGHT; y++)
        for (int x = 0; x < WORLD_WIDTH; x++)
            room.tiles[y][x] = (x + y) % 2 ? TK_DIRT : TK_STONE;
    room.run->pickup_count = room.run->enemy_count = 1;
    room.pickups[0] = (Pickup){.x=32.123f, .y=42, .vx=-3.51f, .vy=2.75f, .age=1.34f, .item=TK_DIRT};
    room.enemies[0] = (Enemy){.x=41.345f, .y=43, .vx=2.5f, .health=4, .hop_timer=1.23f, .phase=0.73f, .on_ground=1};
    room_snapshot();
    n = room_frame((unsigned)g0, &out);
    assert(n > 0 && apply_web_packet(&replica, &slot, &tick, &fl, &cnt, 0, out, n));
    assert(memcmp(replica.tiles, room.tiles, sizeof replica.tiles));
    assert(!(fl & WW_FLAG_FULL_WORLD));
    replica = *room_export_frame();
    assert(!memcmp(replica.tiles, room.tiles, sizeof replica.tiles));
    assert(!memcmp(replica.pickups, room.pickups, sizeof(Pickup)));
    assert(!memcmp(replica.enemies, room.enemies, sizeof(Enemy)));
    snprintf(export_path, sizeof export_path, "%s/checker.marshal", dir);
    assert(!room_export_save_from_frame(export_path, &replica, sizeof replica - 1));
    assert(room_export_save_from_frame(export_path, &replica, sizeof replica));
    room_stop();
    assert(room_set_save_path(export_path));
    assert(room_start(NULL, 0, 0));
    assert(!memcmp(room.tiles, replica.tiles, sizeof replica.tiles));
    assert(room.run->enemy_count == 1 && room.run->pickup_count == 1);
    assert(!memcmp(room.enemies, replica.enemies, sizeof(Enemy)));
    assert(!memcmp(room.pickups, replica.pickups, sizeof(Pickup)));
    room_stop();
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
    test_wire_codec_and_fuzz();
    test_limits_and_no_udp();
    test_join_leave_reuse_and_sleep();
    test_command_validation_and_timeout();
    test_shared_encode_and_slow_clients();
    test_spatial_aoi_chunks_and_return();
    test_upstream_mode();
    test_persistence_and_recovery();
    puts("direct room tests passed (codec/fuzz, limits, zero UDP, slot reuse, validation, timeout, shared encode, slow resync, spatial AOI & return, floor transition, upstream, persistence & recovery)");
    return 0;
}
