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
#include "../server/talk_gate.c"
#include "crowd_script.h"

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

/* A browser without the browser: what wire_receive makes of the room's bytes. */
typedef struct {
    WireState mine;
    WireSelf self;
    Guest own;
    NetFrame frame;                      /* as the game sees it */
    uint32 serial, kind, count, bytes;
} Client;

static const uint8 *share_bytes;
static uint32 share_length;
static uint8 message[WIRE_MESSAGE_MAX];

static void advance(double *now)
{
    uint32 i;
    for (i = 0; i < WIRE_TICKS; i++)
    {
        *now += 1.0 / 60;
        room_tick(*now);
        assert(room_share(&share_bytes, &share_length) == (i == WIRE_TICKS - 1u));
    }
}

/* The parts that mean something; bodies past the count are leftovers. */
static void assert_same_mine(const WireState *a, const WireState *b)
{
    uint32 class;
    assert(!memcmp(a, b, offsetof(WireState, bodies)));
    for (class = 0; class < 3u; class++)
    {
        assert(!memcmp(a->bodies + WIRE_BODY_FIRST[class], b->bodies + WIRE_BODY_FIRST[class], a->body_count[class] * sizeof(WireBody)));
        assert(!memcmp(a->body_quiet + WIRE_BODY_FIRST[class], b->body_quiet + WIRE_BODY_FIRST[class], a->body_count[class]));
    }
    assert(!memcmp(&a->models, &b->models, sizeof a->models));
    assert(!memcmp(a->tiles, b->tiles, sizeof a->tiles));
}

/* Hand the latest state to a client the way server.c does. Returns its miner's id. */
static uint32 receive(Client *c, unsigned guest)
{
    const uint8 *bytes = share_bytes;
    uint32 length = share_length;
    int self;
    c->kind = bytes && c->serial == room_world_serial() ? WIRE_SNAPSHOT : WIRE_KEY;
    if (c->kind == WIRE_KEY)
    {
        bytes = room_key(&length);
        assert(bytes);
        room_self_reset(guest);
        c->serial = room_world_serial();
    }
    self = room_self(guest, message + 2);
    assert(self >= 0 && self <= (int)WIRE_SELF_MAX);
    message[0] = (uint8)c->kind;
    message[1] = (uint8)self;
    memcpy(message + 2 + self, bytes, length);
    c->bytes = 2u + (uint32)self + length;
    assert(wire_receive(&c->mine, &c->self, &c->own, message, c->bytes) == c->kind);
    assert_same_mine(&c->mine, &shared);
    c->count = wire_frame(&c->frame, &c->mine, c->self.slot);
    c->frame.guests[c->self.slot] = c->own;
    memcpy(c->frame.tiles, c->mine.tiles, sizeof c->frame.tiles);
    memcpy(c->frame.surface_y, c->mine.surface_y, sizeof c->frame.surface_y);
    assert(frame_valid(&c->frame));
    return c->own.id;
}

/* The client's own miner is exact, everybody else is within a pixel. */
static void assert_miners(const Client *c, unsigned guest)
{
    const NetFrame *want = &room.net.frame;
    const Guest *mine = &want->guests[guest + 1u];
    uint32 i, count = 0;
    assert(c->own.id == mine->id && c->self.slot == guest + 1u);
    assert(!memcmp(&c->own.body.x, &mine->body.x, 4 * sizeof(float)));
    assert(c->own.body.health == mine->body.health && c->own.body.on_ground == mine->body.on_ground);
    assert(c->own.body.attack_cooldown == mine->body.attack_cooldown && c->own.dash_time == mine->dash_time);
    for (i = 0; i < DELVE_PLAYERS; i++)
    {
        assert(!c->frame.guests[i].id == !want->guests[i].id);
        if (!want->guests[i].id) continue;
        count++;
        assert(fabsf(c->frame.guests[i].body.x - want->guests[i].body.x) <= 1.0f/16);
        assert(fabsf(c->frame.guests[i].body.y - want->guests[i].body.y) <= 1.0f/16);
    }
    assert(c->count == count);
    assert(!memcmp(c->frame.tiles, room.tiles, sizeof c->frame.tiles));
}

static Client clients[5];

static void test_coder(void)
{
    static uint8 bytes[1u << 16];
    static uint32 values[4000];
    static struct { WireModel bit[8], symbol[32], sign; WireNumber number, whole; } models;
    WireCoder c;
    uint32 pass, i, round, length = 0;
    for (round = 0; round < 40u; round++)
    {
        uint32 rng = 99u + round;
        for (i = 0; i < ARRAY_COUNT(values); i++)
        {
            /* Skewed, so that long runs of near-certain bits reach the carry logic. */
            uint32 v = rng_next(&rng);
            values[i] = round % 4u == 0 ? 0u : v >> (rng_next(&rng) % 32u);
        }
        for (pass = 0; pass < 2u; pass++)
        {
            wire_models_reset(&models, sizeof models);
            if (pass) wire_decode_begin(&c, bytes, length);
            else wire_encode_begin(&c, bytes, sizeof bytes);
            for (i = 0; i < ARRAY_COUNT(values); i++)
            {
                uint32 v = values[i], put = pass ? 0u : ~0u;
                switch (i % 5u)
                {
                    case 0: assert(wire_bit(&c, &models.bit[i & 7u], v & 1u & put) == (v & 1u)); break;
                    case 1: assert(wire_symbol(&c, models.symbol, v & 31u & put, 5u) == (v & 31u)); break;
                    case 2: assert(wire_uint(&c, &models.number, v & put) == v); break;
                    case 3: assert(wire_int(&c, &models.whole, &models.sign, (int32)(v & put)) == (int32)v); break;
                    default: assert(wire_raw(&c, v & 0xFFFFu & put, 16u) == (v & 0xFFFFu)); break;
                }
            }
            if (!pass) { length = wire_encode_end(&c); assert(!c.error); }
        }
    }
    /* Too small a buffer is an error, not an overrun. */
    wire_models_reset(&models, sizeof models);
    memset(bytes, 0xAB, 64);
    wire_encode_begin(&c, bytes, 16);
    for (i = 0; i < 100u; i++) wire_raw(&c, i * 7919u & 0xFFFFu, 16u);
    assert(wire_encode_end(&c) <= 16u && c.error && bytes[16] == 0xAB);
}

/* The game is the only judge of a direction's length: compare with the real one. */
static void test_directions(void)
{
    uint32 i;
    for (i = 0; i < 1024u; i++)
    {
        float x, y, a = (float)i * (WIRE_TURN / 1024.0f);
        wire_direction(i, &x, &y);
        assert(fabsf(x - cosf(a)) < 1e-4f && fabsf(y - sinf(a)) < 1e-4f);
    }
}

static void test_commands(void)
{
    Command sent = {0}, got = {0}, c = {0};
    uint8 bytes[WIRE_COMMAND_MAX + 8u];
    uint32 rng = 5u, i, j, length, bad = 0;
    for (i = 0; i < 20000u; i++)
    {
        uint32 v = rng_next(&rng);
        c.sequence += 1u + (v & 7u);
        if (v & 0x100u) c.left = !c.left;
        if (v & 0x200u) c.right = !c.right;
        if (v & 0x400u) c.held = !c.held;
        if (v & 0x800u) c.place = !c.place;
        if (v & 0x1000u) c.use = (uint8)(rng_next(&rng) % (NET_BUILD + 1u));
        if (v & 0x2000u) c.speed = (uint8)rng_next(&rng);
        if (v & 0x4000u) c.aim = vector2_make((float)(rng_next(&rng) % 51200u) / 64.0f, (float)(rng_next(&rng) % 25600u) / 64.0f);
        if (v & 0x8000u) { c.slot = (uint8)(rng_next(&rng) % HOTBAR_COUNT); c.weapon = (uint8)(rng_next(&rng) % WEAPON_COUNT); }
        if (v & 0x10000u) c.jump = c.sequence - (v >> 30);
        if (v & 0x20000u) { c.action_tick = c.sequence; c.actions = (uint8)(rng_next(&rng) & 3u); c.recipe = (uint8)(rng_next(&rng) % (RECIPE_COUNT + 1u)); }
        length = wire_command_write(bytes, &sent, &c);
        assert(length >= 2u && length <= WIRE_COMMAND_MAX);
        for (j = 0; j < length; j++) { Command cut = got; assert(!wire_command_read(&cut, bytes, j)); }
        { Command longer = got; bytes[length] = 0; assert(!wire_command_read(&longer, bytes, length + 1u)); }
        assert(wire_command_read(&got, bytes, length));
        assert(!memcmp(&got, &c, sizeof c));
    }
    /* Anything at all may arrive here from the Internet. */
    for (i = 0; i < 200000u; i++)
    {
        Command any = got;
        length = rng_next(&rng) % sizeof bytes;
        for (j = 0; j < length; j++) bytes[j] = (uint8)rng_next(&rng);
        bad += !wire_command_read(&any, bytes, length);
    }
    assert(bad > 100000u);
}

static void test_limits_and_no_udp(void)
{
    int fds0, socks0, fds1, socks1;
    unsigned i;
    double now = 1.0;

    assert(room_max_limit() == DELVE_PLAYERS - 1u && room_max_limit() >= 1000u);
    assert(!room_set_limit(0));
    assert(!room_set_limit(DELVE_PLAYERS));
    assert(!room_set_limit(DELVE_PLAYERS + 100u));
    assert(room_set_limit(2));
    assert(room_start(NULL, 0, 1));
    assert(room_limit() == 2);
    memset(clients, 0, sizeof clients);
    assert(room_join() == 0 && room_join() == 1 && room_join() == -1);
    advance(&now);
    assert(!share_bytes);                                   /* nobody can follow yet: everyone needs a key */
    assert(receive(&clients[0], 0) && receive(&clients[1], 1));
    assert(clients[0].kind == WIRE_KEY && clients[1].kind == WIRE_KEY);
    assert(clients[0].own.id != clients[1].own.id && clients[0].self.slot == 1 && clients[1].self.slot == 2);
    assert(clients[0].count == 2 && clients[1].count == 2 && !clients[0].frame.guests[0].id);
    assert(clients[0].bytes < 24000u);
    assert_miners(&clients[0], 0);
    room_stop();

    /* A full mine needs no descriptor of its own. */
    fds0 = count_open_fds(&socks0);
    assert(room_set_limit(ROOM_MAX_GUESTS));
    assert(room_start(NULL, 0, 1));
    for (i = 0; i < ROOM_MAX_GUESTS; i++) assert(room_join() == (int)i);
    assert(room_join() == -1);
    advance(&now);
    fds1 = count_open_fds(&socks1);
    assert(fds1 == fds0 && socks1 == socks0);
    room_stop();
}

/* What it is all for: a full mine in one place, and everybody sees everybody. */
static void test_everyone_sees_everyone(void)
{
    static Script scripts[ROOM_MAX_GUESTS];
    static Command commands[ROOM_MAX_GUESTS];
    double now = 1.0;
    uint32 step, i, t, snapshots = 0;
    uint64 bytes = 0;
    memset(clients, 0, sizeof clients);
    assert(room_set_limit(ROOM_MAX_GUESTS));
    assert(room_start(NULL, 0, 0));
    for (i = 0; i < ROOM_MAX_GUESTS; i++) assert(room_join() == (int)i);
    for (step = 0; step < 240u; step++)
    {
        for (t = 0; t < WIRE_TICKS; t++)
        {
            now += 1.0 / 60;
            for (i = 0; i < ROOM_MAX_GUESTS; i++)
            {
                script_step(&scripts[i], &commands[i], &room.net.frame.guests[i + 1u].body, "human", step * WIRE_TICKS + t + 1u);
                assert(room_command(i, &commands[i], now));
            }
            room_tick(now);
            assert(room_share(&share_bytes, &share_length) == (t == WIRE_TICKS - 1u));
        }
        assert(receive(&clients[0], 0) && receive(&clients[1], ROOM_MAX_GUESTS - 1u));
        assert_miners(&clients[0], 0);
        assert_miners(&clients[1], ROOM_MAX_GUESTS - 1u);
        assert(clients[0].count == ROOM_MAX_GUESTS);
        if (clients[0].kind == WIRE_SNAPSHOT) { snapshots++; bytes += clients[0].bytes; }
    }
    assert(snapshots > 200u && bytes / snapshots < 1200u);
    printf("%u miners in one place, all visible to all: %.0f bytes per update\n", ROOM_MAX_GUESTS, (double)bytes / snapshots);
    room_stop();
}

static void test_join_leave_reuse_and_sleep(void)
{
    Client *a = &clients[0], *b = &clients[1];
    Command cmd = {0};
    RoomStats st;
    uint32 id_a;
    double now = 2.0;
    memset(clients, 0, sizeof clients);
    assert(room_set_limit(4));
    assert(room_start(NULL, 0, 1));

    /* An empty mine stands still. */
    room_tick(1.0);
    room_tick(1.016);
    room_stats(&st);
    assert(st.sim_tick == 0 && st.active_sessions == 0 && !room_share(&share_bytes, &share_length));

    assert(room_join() == 0);
    advance(&now);
    id_a = receive(a, 0);
    assert(id_a && a->self.slot == 1 && a->count == 1 && a->own.processed == 0);
    cmd.sequence = 7;
    cmd.right = 1;
    cmd.speed = 255;
    cmd.aim = vector2_make(10, 10);
    assert(room_command(0, &cmd, now));
    advance(&now);
    /* The command arrived before the first of three ticks and applied to all of them. */
    assert(receive(a, 0) == id_a && a->kind == WIRE_SNAPSHOT && a->own.processed == 9);

    /* Same slot, other player, between two ticks: never shown the predecessor. */
    room_leave(0);
    assert(room_join() == 0);
    b->serial = 0;
    assert(receive(b, 0) == 0);
    advance(&now);
    assert(receive(b, 0) && b->own.id != id_a && b->own.processed == 0 && b->count == 1);
    assert_miners(b, 0);

    /* Slots emptied while others play, and while nobody does. */
    assert(room_join() == 1);
    advance(&now);
    assert(receive(b, 0) && b->count == 2);
    room_leave(0);
    advance(&now);
    room_leave(1);
    room_tick(now += 0.02);
    assert(room_join() == 0);
    memset(a, 0, sizeof *a);
    advance(&now);
    assert(receive(a, 0) && a->count == 1 && !a->frame.guests[2].id && room.net.count == 1);
    room_stop();
}

static void test_command_validation_and_timeout(void)
{
    Command cmd = {0}, bad;
    float x_before;
    double now = 1.0;
    int t;
    assert(room_set_limit(4));
    assert(room_start(NULL, 0, 1));
    assert(room_join() == 0);
    assert(!room_command(99, &cmd, now) && !room_command(1, &cmd, now));
    bad = cmd; bad.aim.x = NAN; assert(!room_command(0, &bad, now));
    bad = cmd; bad.aim.y = INFINITY; assert(!room_command(0, &bad, now));
    bad = cmd; bad.use = NET_BUILD + 1; assert(!room_command(0, &bad, now));
    bad = cmd; bad.weapon = WEAPON_COUNT; assert(!room_command(0, &bad, now));
    bad = cmd; bad.recipe = RECIPE_COUNT + 1; assert(!room_command(0, &bad, now));
    bad = cmd; bad.slot = HOTBAR_COUNT; assert(!room_command(0, &bad, now));
    bad = cmd; bad.actions = 4; assert(!room_command(0, &bad, now));
    bad = cmd; bad.sequence = 5; bad.jump = 6; assert(!room_command(0, &bad, now));
    bad = cmd; bad.sequence = 5; bad.action_tick = 6; assert(!room_command(0, &bad, now));

    for (t = 0; t < 20; t++) room_tick(now += 1.0 / 60);
    x_before = room.net.frame.guests[1].body.x;
    cmd.sequence = cmd.jump = cmd.action_tick = 10;
    cmd.actions = ACT_DASH;
    cmd.right = cmd.held = 1;
    cmd.speed = 255;
    cmd.aim = vector2_make(x_before + 2, room.net.frame.guests[1].body.y);
    now = 2.0;
    assert(room_command(0, &cmd, now));
    bad = cmd; bad.sequence = bad.jump = bad.action_tick = 9;
    assert(!room_command(0, &bad, now));
    room_tick(2.01);
    assert(room.net.frame.guests[1].processed == 10 && room.net.frame.guests[1].dash_time > 0 && room.net.frame.guests[1].body.vx > 0);
    for (t = 1; t <= 10; t++) room_tick(2.01 + t / 60.0);
    assert(room.net.frame.guests[1].body.x > x_before + 0.5f);

    /* A player who falls silent stops. */
    for (t = 0; t < 30; t++) room_tick(2.0 + ROOM_INPUT_SECONDS + 0.01 + t / 60.0);
    assert(fabsf(room.net.frame.guests[1].body.vx) < 0.05f && room.net.frame.guests[1].processed == 10);
    cmd.sequence = 11;
    cmd.left = 1;
    cmd.right = 0;
    assert(room_command(0, &cmd, 3.5));
    room_tick(3.51);
    assert(room.net.frame.guests[1].processed == 11 && room.net.frame.guests[1].body.vx < 0);

    player_damage(&room, &room.net.frame.guests[1].body, 999, 0);
    assert(room.run->mode == GM_PLAYING);
    room_tick(3.52);
    assert(room.net.frame.guests[1].body.health > 0 && room.run->mode == GM_PLAYING);
    room_stop();
}

static void test_slow_clients_rock_and_floors(void)
{
    double now = 1.0;
    uint32 i, s, serial, epoch, id;
    Command cmd = {0};
    memset(clients, 0, sizeof clients);
    assert(room_set_limit(8));
    assert(room_start(NULL, 0, 1));
    for (i = 0; i < 4u; i++) assert(room_join() == (int)i);
    advance(&now);
    for (i = 0; i < 4u; i++) assert(receive(&clients[i], i));
    cmd.right = 1;
    cmd.speed = 255;
    for (s = 0; s < 80u; s++)
    {
        /* Rock changes under everyone, near and far, dug and placed. */
        int32 x = (int32)(s * 131u % WORLD_WIDTH), y = 150 + (int32)(s * 37u % 200u);
        uint8 was = room.tiles[y][x];
        cmd.sequence++;
        assert(room_command(0, &cmd, now));
        room.tiles[y][x] = was == TK_AIR ? TK_STONE : TK_AIR;
        advance(&now);
        for (i = 0; i < 3u; i++)
        {
            assert(receive(&clients[i], i) && clients[i].kind == WIRE_SNAPSHOT && clients[i].bytes < 200u);
            assert_miners(&clients[i], i);
        }
    }
    /* The fourth client missed all that. A key puts it level, and it can follow again. */
    clients[3].serial = 0;
    assert(receive(&clients[3], 3) && clients[3].kind == WIRE_KEY);
    assert_miners(&clients[3], 3);
    advance(&now);
    assert(receive(&clients[3], 3) && clients[3].kind == WIRE_SNAPSHOT);
    assert_miners(&clients[3], 3);

    /* More digging at once than fits in a snapshot starts everyone over. */
    serial = room_world_serial();
    for (i = 0; i < WIRE_EDITS_MAX + 1u; i++) room.tiles[200 + i / WORLD_WIDTH][i % WORLD_WIDTH] ^= 1u;
    advance(&now);
    assert(!share_bytes && room_world_serial() != serial);
    for (i = 0; i < 4u; i++) { assert(receive(&clients[i], i) && clients[i].kind == WIRE_KEY); assert_miners(&clients[i], i); }

    /* So does the next floor. */
    epoch = room.net.frame.epoch;
    room.run->floor++;
    floor_enter(&room, &rules);
    advance(&now);
    assert(!share_bytes);
    for (i = 0; i < 4u; i++)
    {
        assert(receive(&clients[i], i) && clients[i].kind == WIRE_KEY && clients[i].frame.epoch == epoch + 1u);
        assert_miners(&clients[i], i);
    }

    /* A miner moved by hand, hurt, and one that dies: things no button explains. */
    room.net.frame.guests[2].body.x += 40.0f;
    room.net.frame.guests[2].body.y = (float)room.surface_y[(int32)room.net.frame.guests[2].body.x] - 3.0f;
    room.net.frame.guests[3].body.vy = -20.0f;
    advance(&now);
    for (i = 0; i < 4u; i++) { receive(&clients[i], i); assert_miners(&clients[i], i); }
    id = clients[1].own.id;
    player_damage(&room, &room.net.frame.guests[2].body, 999, 0);
    advance(&now);
    for (i = 0; i < 4u; i++) { receive(&clients[i], i); assert_miners(&clients[i], i); }
    assert(clients[1].own.body.health > 0 && clients[1].own.id && id);
    room_stop();
}

/* Damaged messages may be refused or misunderstood, but never more than that. */
static void test_damaged_messages(void)
{
    static Client whole;
    static uint8 key[WIRE_MESSAGE_MAX], snapshot[WIRE_MESSAGE_MAX], bytes[WIRE_MESSAGE_MAX];
    static Script scripts[40];
    static Command commands[40];
    static WireState before;
    WireSelf self_before;
    double now = 1.0;
    uint32 i, j, key_length, snapshot_length, rng = 77u, refused = 0, rounds = 6000u;
    assert(room_set_limit(40));
    assert(room_start(NULL, 0, 0));
    for (i = 0; i < 40u; i++) assert(room_join() == (int)i);
    memset(&whole, 0, sizeof whole);
    for (j = 0; j < 100u; j++)
    {
        for (i = 0; i < 40u; i++)
        {
            script_step(&scripts[i], &commands[i], &room.net.frame.guests[i + 1u].body, "human", j * 3u + 1u);
            room_command(i, &commands[i], now);
        }
        before = whole.mine;
        self_before = whole.self;
        advance(&now);
        assert(receive(&whole, 0));
    }
    assert(whole.kind == WIRE_SNAPSHOT);
    snapshot_length = whole.bytes;
    memcpy(snapshot, message, snapshot_length);
    whole.serial = 0;
    assert(receive(&whole, 0) && whole.kind == WIRE_KEY);
    key_length = whole.bytes;
    memcpy(key, message, key_length);
    for (i = 0; i < rounds; i++)
    {
        int is_key = i % 4u == 0;
        uint32 length = is_key ? key_length : snapshot_length, hits = 1u + rng_next(&rng) % 4u;
        Guest own;
        memcpy(bytes, is_key ? key : snapshot, length);
        if (i % 3u == 0) length = rng_next(&rng) % length;
        else for (j = 0; j < hits; j++) bytes[rng_next(&rng) % (i % 2u ? 40u : length)] = (uint8)rng_next(&rng);
        whole.mine = before;
        whole.self = self_before;
        if (!wire_receive(&whole.mine, &whole.self, &own, bytes, length)) { refused++; continue; }
        wire_frame(&whole.frame, &whole.mine, whole.self.slot);
        whole.frame.guests[whole.self.slot] = own;
        (void)frame_valid(&whole.frame);
    }
    assert(refused > rounds / 2u);
    assert(!wire_receive(&whole.mine, &whole.self, &whole.own, bytes, 0) && !wire_receive(&whole.mine, &whole.self, &whole.own, bytes, 1));
    room_stop();
}

static void test_upstream_mode(void)
{
    static GameState native_host;
    MarshalHandleHeader *h = config_create_default();
    GameConfig cfg = config_read(h);
    Client *c = &clients[0];
    uint16_t host_port;
    int got = 0, t, x, y;

    marshal_handle_free(h);
    memset(clients, 0, sizeof clients);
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
    assert(room_join() == 0);
    for (t = 1; t <= 240; t++)
    {
        double now = t / 60.0;
        room_tick(now);
        ms_poll(native_host.net.stream, now);
        network_host_tick(&native_host, &cfg, (Command){ .sequence = (uint32)t, .right = t > 120, .speed = 255 });
        if (t == 150)
        {
            /* The native host digs where no browser is looking. */
            x = 100; y = 300;
            native_host.tiles[y][x] = native_host.tiles[y][x] == TK_DIRT ? TK_STONE : TK_DIRT;
        }
        if (!room_share(&share_bytes, &share_length)) continue;
        if (receive(c, 0)) got++;
    }
    assert(got > 50 && c->kind == WIRE_SNAPSHOT && c->count == 2 && c->frame.guests[0].id);
    assert(c->frame.tiles[300][100] == native_host.tiles[300][100]);
    assert(fabsf(c->frame.guests[0].body.x - native_host.player->x) < 0.5f);
    room_leave(0);
    room_stop();
    ms_close(native_host.net.stream);
}

/* ---- players who come back ---- */
static const uint64 ANNA[2] = { 0x1111u, 0xA11Au }, BORIS[2] = { 0x2222u, 0xB0B0u };

/* One tick. Returns nonzero when there is a new state to hand out. */
static int step(double *now)
{
    room_tick(*now += 1.0 / 60);
    return room_share(&share_bytes, &share_length);
}

static Player *body_of(int guest) { return &room.net.frame.guests[guest + 1].body; }

/* Hold a button for some ticks, the third tool in hand. */
static void play(int guest, uint32 ticks, double *now)
{
    static Command cmd;
    Command last = *room_command_latest(&sessions[guest]);
    uint32 i;
    cmd = (Command){0};
    cmd.sequence = last.sequence;
    cmd.right = 1;
    cmd.speed = 1;                       /* barely moving */
    cmd.slot = 2;
    for (i = 0; i < ticks; i++)
    {
        cmd.sequence++;
        assert(room_command((unsigned)guest, &cmd, *now));
        step(now);
    }
}

/* Somewhere out in the rock: a small hollow with a floor, far from the ledge. */
static void hollow_out(int guest, int32 x, int32 y)
{
    int32 i;
    for (i = 0; i < 9; i++) room.tiles[y + i / 3][x + i % 3] = TK_AIR;
    for (i = 0; i < 3; i++) room.tiles[y + 3][x + i] = TK_STONE;
    body_of(guest)->x = (float)x + 1.25f;
    body_of(guest)->y = (float)(y + 3) - PLAYER_HEIGHT - 0.001f;
    body_of(guest)->vx = body_of(guest)->vy = 0;
}

static int arrive(const uint64 token[2], double *now)
{
    int guest = room_join();
    assert(guest >= 0);
    room_resume((unsigned)guest, token);
    step(now);
    return guest;
}

static int at_the_ledge(int guest) { return fabsf(body_of(guest)->x - WORLD_WIDTH / 2) < 5; }

static void test_players_come_back(void)
{
    Client *mine = &clients[0], *other = &clients[1];
    double now = 1;
    int32 full;
    int a, b, c, t;
    Player was;
    memset(clients, 0, sizeof clients);
    assert(room_set_limit(4) && room_start(NULL, 0, 1));
    full = health_limit(room.run, &rules);
    b = arrive(BORIS, &now);

    /* looking in is not worth remembering, nor is anybody without a token */
    a = arrive(ANNA, &now);
    assert(room_token_known(ANNA) && at_the_ledge(a));             /* while here */
    room_leave((unsigned)a);
    assert(!room_token_known(ANNA) && !remembered_count);
    assert(!room_token_known((const uint64[2]){0, 0}));
    a = room_join();
    step(&now);
    play(a, ROOM_PLAYED_TICKS + 1u, &now);
    room_leave((unsigned)a);
    assert(!remembered_count);

    /* place, health, facing and tool come back, and everybody sees where */
    a = arrive(ANNA, &now);
    play(a, ROOM_PLAYED_TICKS, &now);
    hollow_out(a, 200, 300);
    body_of(a)->health = 3;
    for (t = 0; t < 60; t++) step(&now);                           /* silent for a second: the hand keeps its tool */
    body_of(a)->facing_left = 1;
    was = *body_of(a);
    assert(was.on_ground && was.health == 3);
    room_leave((unsigned)a);
    assert(room_token_known(ANNA) && remembered_count == 1);
    while (!step(&now)) {}
    receive(other, (unsigned)b);
    a = arrive(ANNA, &now);
    assert(body_of(a)->x == was.x && body_of(a)->y == was.y && body_of(a)->health == 3 && body_of(a)->facing_left);
    assert(room.net.frame.guests[a + 1].tool.slot == 2 && !room.net.frame.guests[a + 1].processed);
    while (!step(&now)) {}
    assert(receive(other, (unsigned)b) && other->kind == WIRE_SNAPSHOT);     /* an arrival far from the ledge needs no key */
    assert_miners(other, (unsigned)b);
    assert(receive(mine, (unsigned)a) && mine->own.body.health == 3 && mine->own.tool.slot == 2);
    assert_miners(mine, (unsigned)a);
    assert(body_of(a)->x == was.x && fabsf(body_of(a)->y - was.y) < 0.01f);

    /* hurt while standing idle after a return: leaving again must not heal */
    body_of(a)->health = 1;
    room_leave((unsigned)a);
    a = arrive(ANNA, &now);
    assert(body_of(a)->health == 1 && body_of(a)->x == was.x);

    /* a refresh whose old connection is still there: the new one starts from the living miner */
    body_of(a)->health = 2;
    hollow_out(a, 220, 310);
    c = arrive(ANNA, &now);
    assert(c != a && body_of(c)->x == body_of(a)->x && body_of(c)->health == 2);
    assert(sessions[a].session_id);                                /* and nobody is thrown out */
    hollow_out(a, 240, 320);
    hollow_out(c, 260, 330);
    was = *body_of(c);
    play(a, 200, &now);
    room_leave((unsigned)c);
    room_leave((unsigned)a);                                       /* the old one must not have the last word */
    a = arrive(ANNA, &now);
    assert(body_of(a)->x == was.x);

    /* both arrive before the next tick */
    room_leave((unsigned)a);
    a = room_join();
    room_resume((unsigned)a, ANNA);
    c = room_join();
    room_resume((unsigned)c, ANNA);
    room_leave((unsigned)a);
    step(&now);
    assert(body_of(c)->x == was.x && body_of(c)->health == 2);
    room_leave((unsigned)c);

    /* somebody filled the place: back to the ledge, but no better for it */
    room.tiles[332][261] = TK_STONE;
    a = arrive(ANNA, &now);
    assert(at_the_ledge(a) && body_of(a)->health == 2 && room.net.frame.guests[a + 1].tool.slot == 2);
    hollow_out(a, 200, 300);
    room_leave((unsigned)a);

    /* the others went deeper: a normal start with the same tool */
    room.run->floor++;
    floor_enter(&room, &rules);
    a = arrive(ANNA, &now);
    assert(at_the_ledge(a) && body_of(a)->health == full && room.net.frame.guests[a + 1].tool.slot == 2);
    hollow_out(a, 200, 300);
    room_leave((unsigned)a);

    /* everybody has a place of their own, also those who come for the first time while others are away */
    {
        static const uint64 CLARA[2] = { 0x3333u, 0xC1A2u };
        const uint64 *who[] = { ANNA, BORIS, CLARA };
        uint32 i, round;
        room_leave((unsigned)b);
        for (round = 0; round < 2u; round++)
            for (i = 0; i < 3u; i++)
            {
                a = arrive(who[i], &now);
                if (round) assert(body_of(a)->x == 301.25f + 20 * (float)i && body_of(a)->health == 3 + (int32)i);
                else play(a, ROOM_PLAYED_TICKS, &now);
                hollow_out(a, 300 + 20 * (int32)i, 300);
                body_of(a)->health = 3 + (int32)i;
                room_leave((unsigned)a);
                assert(remembered_count == (round ? 3u : i + 1u));
            }
    }

    /* what a file could claim */
    {
        static const float bad[] = { NAN, INFINITY, -INFINITY, -1, -1e30f, 1e30f, WORLD_WIDTH, WORLD_WIDTH - 0.5f };
        Remembered good = remembered[0], *r = &remembered[0];
        uint32 i;
        for (i = 0; i < 2u * ARRAY_COUNT(bad); i++)
        {
            *r = good;
            if (i % 2u) r->x = bad[i / 2u]; else r->y = bad[i / 2u] == -1 ? -21 : bad[i / 2u];
            a = arrive(ANNA, &now);
            assert(at_the_ledge(a) && body_of(a)->health > 0);
            assert(!sessions[a].back);
            room_leave((unsigned)a);
        }
        *r = good;
        r->health = 0;
        a = arrive(ANNA, &now);
        assert(at_the_ledge(a) && body_of(a)->health == full);
        room_leave((unsigned)a);
        *r = good;
        r->health = 9999;
        r->slot = 200;
        r->facing_left = 77;
        a = arrive(ANNA, &now);
        assert(body_of(a)->x == good.x && body_of(a)->health == full && body_of(a)->facing_left == 1);
        assert(room.net.frame.guests[a + 1].tool.slot < HOTBAR_COUNT);
        room_leave((unsigned)a);
        *r = good;
        r->seed++;
        a = arrive(ANNA, &now);
        assert(at_the_ledge(a));
        room_leave((unsigned)a);
    }
    room_stop();
    assert(!remembered_count && !room_token_known(ANNA));
}

/* The longest unseen makes way, whoever holds its number now. */
static void test_remembering_is_bounded(void)
{
    double now = 1;
    uint64 t0, join_us = 0, leave_us = 0, token[2] = { 7, 0 };
    uint32 i;
    int a, b;
    assert(room_set_limit(4) && room_start(NULL, 0, 1));
    for (i = 0; i < ROOM_REMEMBERED; i++)
    {
        remembered[i] = (Remembered){ .token = { i + 1000u, 5 }, .seen = 5000u + i, .seed = room.run->run_seed, .floor = 1, .health = 4, .x = 9, .y = -3 };
    }
    remembered_count = ROOM_REMEMBERED;
    memcpy(remembered[77].token, ANNA, sizeof ANNA);
    remembered[77].seen = 1;
    remembered[78].seen = 2;
    a = room_join();
    room_resume((unsigned)a, ANNA);                                /* she is the longest unseen, but already back */
    b = room_join();
    room_resume((unsigned)b, BORIS);
    step(&now);
    assert(body_of(a)->x == 9);
    play(b, ROOM_PLAYED_TICKS, &now);
    room_leave((unsigned)b);
    assert(remembered_count == ROOM_REMEMBERED && room_token_known(BORIS) && room_token_known(ANNA));
    body_of(a)->x = 12;
    body_of(a)->y = -3;
    room_leave((unsigned)a);
    assert(remembered_count == ROOM_REMEMBERED && room_token_known(ANNA) && room_token_known(BORIS));
    for (i = 0; i < ROOM_REMEMBERED; i++)                          /* 77 is hers and 78 was next in line: nobody else had to go */
        assert(room_token_known((const uint64[2]){ i + 1000u, 5 }) == (i != 77u && i != 78u));
    assert(remembered[remembered_find(ANNA)].seen + 60u > (uint64)time(NULL));     /* and she is not the next again */
    a = arrive(ANNA, &now);
    assert(body_of(a)->x == 12);
    room_leave((unsigned)a);
    /* a visitor who only looked in pushes nobody out */
    memcpy(remembered[500].token, token, sizeof token);
    remembered[500].seen = 1;
    a = arrive((const uint64[2]){ 8, 8 }, &now);
    room_leave((unsigned)a);
    assert(room_token_known(token));

    for (i = 0; i < 2000u; i++)
    {
        token[1] = i + 1u;
        t0 = room_now_us();
        room_token_known(token);                                   /* what a join asks: nobody by that name, everyone is looked at */
        a = room_join();
        room_resume((unsigned)a, token);
        join_us += room_now_us() - t0;
        step(&now);
        sessions[a].played = ROOM_PLAYED_TICKS;
        t0 = room_now_us();
        room_leave((unsigned)a);
        leave_us += room_now_us() - t0;
    }
    printf("with %u players remembered: %.1f us to join, %.1f us to leave as a newcomer\n", ROOM_REMEMBERED, (double)join_us / 2000, (double)leave_us / 2000);
    room_stop();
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
    int g0, g1;
    static NetFrame replica;
    double now;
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
    memset(clients, 0, sizeof clients);
    now = 2.0;
    advance(&now);
    assert(receive(&clients[0], 0) && clients[0].self.slot == 1 && clients[0].kind == WIRE_KEY);
    replica = clients[0].frame;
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
    room_tick(now + 0.02); /* < save_interval (0.2s), so only room_save_now() commits S2 */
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
    assert(room.run->reserved[RESERVED_FORM] == FLOOR_FORM);
    assert(!memcmp(room.run->inventory, saved_inv, sizeof saved_inv));
    assert(!memcmp(room.surface_y, saved_surface, sizeof saved_surface));
    assert(!memcmp(room.tiles, saved_tiles, sizeof saved_tiles));
    assert(room.net.count == 0);
    room_stop();

    /* Restore default in-memory mode and clean up temp dir. */
    assert(room_set_save_path(NULL));
    /* The worst possible rock still fits in a key, and an export is exact. */
    assert(room_start(NULL, 0, 0));
    g0 = room_join();
    assert(g0 == 0);
    memset(clients, 0, sizeof clients);
    now = 1.0;
    advance(&now);
    {
        uint32 noise = 4242u;
        for (int y = 0; y < WORLD_HEIGHT; y++)
            for (int x = 0; x < WORLD_WIDTH; x++)
                room.tiles[y][x] = (uint8)(1u + rng_next(&noise) % (TK_COUNT - 1u));
    }
    advance(&now);
    assert(!share_bytes && receive(&clients[0], 0) && clients[0].kind == WIRE_KEY);
    for (int y = 0; y < WORLD_HEIGHT; y++)
        for (int x = 0; x < WORLD_WIDTH; x++)
            room.tiles[y][x] = (x + y) % 2 ? TK_DIRT : TK_STONE;
    room.run->pickup_count = room.run->enemy_count = 1;
    room.pickups[0] = (Pickup){.x=32.123f, .y=42, .vx=-3.51f, .vy=2.75f, .age=1.34f, .item=TK_DIRT};
    room.enemies[0] = (Enemy){.x=41.345f, .y=43, .vx=2.5f, .health=4, .hop_timer=1.23f, .phase=0.73f, .on_ground=1};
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

/* Removes them too. */
static uint32 take_quarantined(const char *dir_path, const char *prefix)
{
    DIR *dir = opendir(dir_path);
    struct dirent *ent;
    char path[600];
    uint32 found = 0;
    assert(dir != NULL);
    while ((ent = readdir(dir)) != NULL)
    {
        if (strncmp(ent->d_name, prefix, strlen(prefix))) continue;
        snprintf(path, sizeof path, "%s/%s", dir_path, ent->d_name);
        assert(unlink(path) == 0);
        found++;
    }
    closedir(dir);
    return found;
}

/* The file beside the world. It may be anything; the mine must not care. */
static void test_remembered_file(void)
{
    char dir_tmpl[] = "/tmp/delve_room_players_XXXXXX", *dir = mkdtemp(dir_tmpl), world[300], file[320], aside[340], command[400];
    static uint8 whole[1u << 20], bytes[1u << 20], tiles[WORLD_HEIGHT][WORLD_WIDTH];
    uint32 rng = 31u, i, j;
    double now = 1;
    size_t size;
    struct stat st;
    RoomStats before, after;
    Player was;
    int a, b, null_fd, stderr_fd;

    assert(dir != NULL);
    snprintf(world, sizeof world, "%s/world.marshal", dir);
    snprintf(file, sizeof file, "%s.players", world);
    snprintf(aside, sizeof aside, "%s.players.corrupt.", "world.marshal");
    assert(room_set_limit(4) && room_set_save_path(world) && room_set_save_interval(0.2) && room_start(NULL, 0, 1));
    b = arrive(BORIS, &now);
    room_leave((unsigned)b);
    room_tick(now += 1);
    assert(room_save_now() && stat(file, &st) != 0);               /* nobody to remember, nothing to write */

    /* over a restart, as at every release */
    a = arrive(ANNA, &now);
    play(a, ROOM_PLAYED_TICKS, &now);
    hollow_out(a, 200, 300);
    body_of(a)->health = 3;
    was = *body_of(a);
    room_leave((unsigned)a);
    room_stop();
    assert(stat(file, &st) == 0 && (st.st_mode & 0777) == 0600);
    assert(room_start(NULL, 0, 1) && remembered_count == 1);
    a = arrive(ANNA, &now);
    assert(body_of(a)->x == was.x && body_of(a)->y == was.y && body_of(a)->health == 3 && room.net.frame.guests[a + 1].tool.slot == 2);

    /* over a crash: whoever is playing is written with the mine, not only when they leave */
    hollow_out(a, 220, 310);
    assert(room_save_now());
    size = read_bytes_file(file, whole, sizeof whole);
    room_leave((unsigned)a);
    room_stop();
    write_bytes_file(file, whole, size);
    assert(room_start(NULL, 0, 1));
    a = arrive(ANNA, &now);
    assert(body_of(a)->x == 221.25f);

    /* the same for the regular checkpoints, which the writer thread makes */
    hollow_out(a, 240, 320);
    room_stats(&before);
    do                                                             /* the first one may have begun before she moved */
    {
        step(&now);
        nanosleep(&(struct timespec){ 0, 1000000 }, NULL);
        room_stats(&after);
        assert(now < 100);
    } while (after.saves_written < before.saves_written + 2u);
    size = read_bytes_file(file, whole, sizeof whole);
    room_leave((unsigned)a);
    room_stop();
    write_bytes_file(file, whole, size);
    assert(room_start(NULL, 0, 1));
    a = arrive(ANNA, &now);
    assert(body_of(a)->x == 241.25f);
    room_leave((unsigned)a);

    /* the last one to leave is written soon, although the mine then stands still */
    for (i = 0; i < 100u; i++) { step(&now); nanosleep(&(struct timespec){ 0, 1000000 }, NULL); }
    assert(stat(file, &st) == 0);
    a = arrive(ANNA, &now);
    room_leave((unsigned)a);
    assert(unlink(file) == 0);
    for (i = 0; i < 200u && stat(file, &st) != 0; i++) { step(&now); nanosleep(&(struct timespec){ 0, 1000000 }, NULL); }
    assert(i < 200u);

    /* a disk that takes the mine but not the players */
    assert(unlink(file) == 0 && mkdir(file, 0700) == 0);
    room_stats(&before);
    a = arrive(ANNA, &now);
    room_leave((unsigned)a);
    assert(room_save_now());
    room_stats(&after);
    assert(after.saves_written > before.saves_written && after.save_failures == before.save_failures);
    assert(rmdir(file) == 0 && room_save_now() && stat(file, &st) == 0);   /* and it is made up for */
    memcpy(tiles, room.tiles, sizeof tiles);
    room_stop();
    size = read_bytes_file(file, whole, sizeof whole);

    /* Any number of players, with any tokens. Some numbers once crashed the server (1281 to 1735), wrote past
       a block (84, 340, 596...) or made a file that could not be read again (25 and more, now and then). */
    {
        static Remembered many[ROOM_REMEMBERED];
        uint32 count;
        for (count = 1; count <= ROOM_REMEMBERED; count++)
        {
            if (count > 30u && count % 37u && count % 256u != 84u && count != 1281u && count != 1735u && count < ROOM_REMEMBERED - 1u) continue;
            for (j = 0; j < count; j++)
                many[j] = (Remembered){ .token = { (uint64)rng_next(&rng) << 32 | rng_next(&rng), (uint64)rng_next(&rng) << 32 | rng_next(&rng) }, .seen = j, .seed = ~j, .floor = j, .x = (float)j, .y = -(float)j, .health = (int32)j, .slot = (uint8)j, .facing_left = 1 };
            memset(remembered, 0, sizeof remembered);
            assert(remembered_write(file, many, count) && remembered_read(file, command, sizeof command));
            assert(remembered_count == count && !memcmp(many, remembered, count * sizeof *many));
        }
        write_bytes_file(file, whole, size);
    }

    /* missing, empty, cut short, scribbled over, from the future */
    assert(unlink(file) == 0 && room_start(NULL, 0, 1) && !remembered_count);
    room_stop();
    assert(find_quarantine_file(dir, aside) == 0);
    fflush(stderr);
    stderr_fd = dup(2);
    null_fd = open("/dev/null", O_WRONLY);
    dup2(null_fd, 2);
    for (i = 0; i < 600u; i++)
    {
        size_t length = size;
        memcpy(bytes, whole, size);
        if (i < 40u) length = i * size / 40u;
        else for (j = 0; j < 1u + i % 4u; j++) bytes[rng_next(&rng) % size] ^= (uint8)(1u + rng_next(&rng) % 255u);
        write_bytes_file(file, bytes, length);
        assert(room_start(NULL, 0, 1));
        assert(!memcmp(tiles, room.tiles, sizeof tiles));
        assert(!remembered_count && take_quarantined(dir, aside) == 1u);
        a = arrive(ANNA, &now);
        assert(body_of(a)->health > 0);
        room_stop();
        assert(unlink(file) == 0 || errno == ENOENT);
    }
    dup2(stderr_fd, 2);
    close(null_fd);
    close(stderr_fd);
    {
        MarshalHandleHeader *h = marshal_handle_create_root(4096, "DelvePlayers", MARSHAL_STRUCT_UNIT_NONE, "Future players");
        marshal_uint32_root_set_create(h, "players_version", REMEMBERED_VERSION + 1u);
        uint64 checksum;
        size = marshal_handle_write_buffer_size(h);
        marshal_handle_write_buffer(h, bytes);
        marshal_handle_free(h);
        checksum = snapshot_checksum(bytes, size);
        memcpy(bytes + size, &checksum, sizeof checksum);
        write_bytes_file(file, bytes, size + sizeof checksum);
        assert(room_start(NULL, 0, 1) && !remembered_count && stat(file, &st) != 0);
        assert(!memcmp(tiles, room.tiles, sizeof tiles));
        room_stop();
    }
    assert(room_set_save_path(NULL));
    snprintf(command, sizeof command, "rm -r '%s'", dir);
    assert(system(command) == 0);
}

/* Two stones side by side, and one is picked up: the other one is still itself. */
static void test_loot_matching(void)
{
    WireBody known[2], now;
    uint16 match[2];
    uint8 taken[1];
    memset(known, 0, sizeof known);
    known[0].x = 10;    known[0].age = 1;
    known[1].x = 10.3f; known[1].age = 5;
    now = known[1];
    wire_bodies_match(1, known, 2, &now, 1, match, taken);
    assert(match[0] == WIRE_NOBODY && match[1] == 0 && taken[0]);

    /* sent again after a hitch it looks newborn, and still belongs to somebody nearby */
    now.age = 0.05f;
    wire_bodies_match(1, known, 2, &now, 1, match, taken);
    assert((match[0] == 0) != (match[1] == 0) && taken[0]);
}

/* What the reviews found: a burst that swallows a press, a key that an old
   enemy or absurd rules spoil. */
static void test_bursts_and_odd_keys(void)
{
    static WireState w;
    Command cmd = {0};
    const uint8 *bytes, *key;
    uint8 own[WIRE_SELF_MAX];
    uint32 length, i;
    double now = 1;
    assert(room_set_limit(4) && room_start(NULL, 0, 1) && room_join() == 0);
    rules.enemy_spawn_rate = 0;
    for (i = 0; i < 30; i++) room_tick(now += 1.0 / 60);

    /* press, release and a second press before the next tick: three ticks, in order */
    cmd.aim = vector2_make(room.net.frame.guests[1].body.x + 3, room.net.frame.guests[1].body.y);
    cmd.sequence = 1; cmd.use = NET_FIRE; assert(room_command(0, &cmd, now));
    cmd.sequence = 2; cmd.use = 0; assert(room_command(0, &cmd, now));
    cmd.sequence = 3; assert(room_command(0, &cmd, now));          /* nothing new: replaces the release */
    cmd.sequence = cmd.jump = 4; assert(room_command(0, &cmd, now));
    assert(sessions[0].queued == 2);
    room_tick(now += 1.0 / 60);
    assert(sessions[0].input.use == NET_FIRE && room.net.frame.guests[1].body.attack_cooldown > 0);
    room_tick(now += 1.0 / 60);
    assert(sessions[0].input.sequence == 4 && !sessions[0].queued && room.net.frame.guests[1].body.vy < 0);

    /* a flood cannot build up a delay */
    for (i = 5; i < 200; i++) { cmd.sequence = cmd.jump = i; assert(room_command(0, &cmd, now)); }
    assert(sessions[0].queued == ROOM_QUEUE && sessions[0].queue[ROOM_QUEUE - 1].sequence == 199);

    /* and what still waits in line is acknowledged, or the browser replays it all and jumps ahead */
    do room_tick(now += 1.0 / 60); while (!room_share(&bytes, &length));
    assert(room_self(0, own) > 0 && sessions[0].queued && sessions[0].self.processed == 199);

    room.enemies[0] = (Enemy){0};
    room.enemies[0].kind = EK_SLIME;
    room.enemies[0].health = 5;
    room.enemies[0].x = room.net.frame.guests[1].body.x + 30;
    room.enemies[0].y = 20;
    room.enemies[0].phase = 5000;
    room.run->enemy_count = 1;
    must_rekey = 1;
    do room_tick(now += 1.0 / 60); while (!room_share(&bytes, &length));
    key = room_key(&length);
    assert(key && wire_key_read(&w, key, length));

    shared.globals[WG_JUMP_SPEED] = wire_float_bits(1e12f);
    key_length = rock_length = 0;
    key = room_key(&length);
    assert(!key || !wire_key_read(&w, key, length));
    room_stop();
}

/* ---- talk ---- */
static Talk hears[2];
static uint32 hears_told[2];

/* What server.c does after each snapshot. Returns the size of the message, if there was one. */
static uint32 hear(unsigned who)
{
    uint32 length;
    const uint8 *bytes;
    if (hears_told[who] == room_talk_serial()) return 0;
    bytes = room_talk(hears_told[who], &length);
    assert(length <= WIRE_TALK_MAX && wire_talk_read(&hears[who], bytes, length));
    hears_told[who] = room_talk_serial();
    assert(hears[who].serial == room.talk.serial);
    return length;
}

static uint32 talk_sign_count(const Talk *t)
{
    uint32 i, count = 0;
    for (i = 0; i < TALK_SIGNS; i++) count += t->signs[i].text[0] != 0;
    return count;
}

static uint32 talk_sequence;
static void order(unsigned guest, uint8 kind, const char *text, double now)
{
    static Command sent;
    Command c = {0};
    uint8 bytes[WIRE_COMMAND_MAX];
    uint32 length;
    if (!talk_sequence) memset(&sent, 0, sizeof sent);
    c.sequence = talk_sequence += 100u;
    c.aim = vector2_make(400, 100);
    c.say_tick = c.sequence;
    c.say_kind = kind;
    snprintf(c.say, sizeof c.say, "%s", text);
    length = wire_command_write(bytes, &sent, &c);
    assert(length <= WIRE_COMMAND_MAX && room_command_bytes(guest, bytes, length, now));
}

static void wait_ticks(double *now, uint32 ticks) { while (ticks--) { advance(now); hear(0); } }

static void test_talk(void)
{
    static const char longest[] = "123456789 123456789 123456789 123456789 123456789 123456789X";
    double now = 1;
    char text[SAY_MAX + 1u];
    uint8 bytes[WIRE_TALK_MAX];
    const TalkSign *sign;
    Player *body;
    uint32 i, length, refused = 0;
    char path[] = "/tmp/delve_room_talk_XXXXXX", world[300];
    talk_clean(text, "  a \t\n  b\x80 \x01", 60);
    assert(!strcmp(text, "a b"));
    assert(strlen(longest) == SAY_MAX);

    assert(mkdtemp(path));
    snprintf(world, sizeof world, "%s/world.marshal", path);
    assert(room_set_limit(4) && room_set_save_path(world) && room_start(NULL, 0, 1));
    memset(hears, 0, sizeof hears);
    memset(hears_told, 0, sizeof hears_told);
    talk_sequence = 0;
    assert(room_join() == 0);
    wait_ticks(&now, 20);
    assert(hears_told[0] && !hears[0].said);

    /* The very first line arrives, once, however long the order is repeated. */
    order(0, TALK_SAY, "hello there", now);
    wait_ticks(&now, 20);
    assert(room.talk.said == 1 && hears[0].lines[0].slot == 1 && !strcmp(hears[0].lines[0].text, "hello there"));
    /* Two at once: the second is refused. Later it counts again. */
    order(0, TALK_SAY, "one", now);
    advance(&now);
    order(0, TALK_SAY, "two", now);
    wait_ticks(&now, 30);
    order(0, TALK_SAY, longest, now);
    wait_ticks(&now, 30);
    assert(room.talk.said == 3 && !strcmp(hears[0].lines[1].text, "one") && !strcmp(hears[0].lines[2].text, longest));

    /* A sign stands at the feet. Writing there again changes it. Somebody who comes later sees it, and no old lines. */
    body = &room.net.frame.guests[1].body;
    order(0, TALK_SIGN, "chest below", now);
    wait_ticks(&now, 20);
    assert(talk_sign_count(&hears[0]) == 1);
    sign = sign_near(&room, body);
    assert(sign && world_tile_is_solid(&room, sign->x, sign->y + 1) && !world_tile_is_solid(&room, sign->x, sign->y));
    order(0, TALK_SIGN, longest, now);
    wait_ticks(&now, 20);
    assert(talk_sign_count(&room.talk) == 1 && !strcmp(sign->text, longest));
    hear(1);
    assert(!hears[1].said && talk_sign_count(&hears[1]) == 1);
    assert(!memcmp(&hears[1].signs[0].x, &sign->x, 4) && !strcmp(hears[1].signs[0].text, longest));

    /* It outlives a restart of the server. */
    room_stop();
    assert(room_start(NULL, 0, 1));
    assert(talk_sign_count(&room.talk) == 1 && !strcmp(room.talk.signs[0].text, longest) && !room.talk.signs[0].owner);

    /* Without its ground it falls, and the listeners notice. */
    memset(hears_told, 0, sizeof hears_told);
    talk_sequence = 0;
    assert(room_join() == 0);
    wait_ticks(&now, 20);
    sign = &room.talk.signs[0];
    assert(talk_sign_count(&hears[0]) == 1);
    world_tile_set(&room, sign->x, sign->y + 1, TK_AIR);
    wait_ticks(&now, 1);
    assert(!talk_sign_count(&room.talk) && !talk_sign_count(&hears[0]));

    /* An empty text takes it down; one miner has a limited number. */
    body->on_ground = 1;
    order(0, TALK_SIGN, "a", now);
    wait_ticks(&now, 20);
    assert(talk_sign_count(&room.talk) == 1);
    order(0, TALK_SIGN, "", now);
    wait_ticks(&now, 20);
    assert(!talk_sign_count(&room.talk) && !talk_sign_count(&hears[0]));
    for (i = 0; i < TALK_OWN_SIGNS + 3u; i++)
    {
        Player p = *body;
        p.x = 20.1f + 3.0f * (float)i;
        p.y = 50.2f;
        world_tile_set(&room, (int32)(p.x + 0.4f), 51, TK_AIR);
        world_tile_set(&room, (int32)(p.x + 0.4f), 52, TK_STONE);
        sign_write(&room, &p, 7, TextFormat("%u", i));
    }
    assert(talk_sign_count(&room.talk) == TALK_OWN_SIGNS);
    for (i = 0; i < TALK_SIGNS; i++) assert(!room.talk.signs[i].text[0] || atoi(room.talk.signs[i].text) >= 3);
    room.run->floor++;
    floor_enter(&room, &rules);
    assert(!talk_sign_count(&room.talk));

    /* A listener who falls behind by more than the ring still gets sense. */
    for (i = 0; i < 40; i++) say(&room.talk, 1, TextFormat("line %u", i));
    wait_ticks(&now, 1);
    assert(!strcmp(hears[0].lines[(hears[0].said - 1u) % TALK_LINES].text, "line 39"));
    assert(!strcmp(hears[0].lines[(hears[0].said - 16u) % TALK_LINES].text, "line 24"));

    /* A text longer than its field is refused, not copied. */
    {
        uint8 said[5u + SAY_MAX + 1u] = { CMD_SAY, 1, 0, TALK_SAY, SAY_MAX }, heard[9u + 255u] = { WIRE_TALK, 0, 0, 9, 0, 9, 1, 0, SAY_MAX };
        Command c = {0};
        Talk t = {0};
        memset(said + 5, 'x', SAY_MAX + 1u);
        memset(heard + 9, 'x', 255);
        assert(wire_command_read(&c, said, 5u + SAY_MAX) && wire_talk_read(&t, heard, 9u + SAY_MAX));
        said[4]++;
        heard[8] = 255;
        assert(!wire_command_read(&c, said, sizeof said) && !wire_talk_read(&t, heard, sizeof heard) && !t.lines[1].serial);
    }
    /* The room as a whole speaks no faster than it may. */
    {
        Command c = { .sequence = 1, .say_tick = 1, .say_kind = TALK_SAY, .say = "x" };
        i = room.talk.said;
        room.net.talk_budget = 2;
        for (length = 1; length <= 4u; length++) { room.net.talk_wait[length] = 0; talk_order(&room, length, &c, 0); }
        assert(room.talk.said == i + 2u);
    }

    /* The largest message there is, and damaged ones. */
    for (i = 0; i < TALK_LINES; i++) say(&room.talk, 1000, longest);
    for (i = 0; i < TALK_SIGNS; i++) { memcpy(room.talk.signs[i].text, longest, SAY_MAX + 1u); room.talk.signs[i].serial = 0xFFFFFFF0u; }
    room.talk.serial = 0xFFFFFFFFu;
    length = wire_talk_write(bytes, &room.talk, 1);
    assert(length <= WIRE_TALK_MAX && wire_talk_read(&hears[1], bytes, length));
    for (i = 0; i < 20000; i++)
    {
        uint8 bad[WIRE_TALK_MAX];
        memcpy(bad, bytes, length);
        bad[(i * 7919u) % length] = (uint8)(i * 31u);
        if (!wire_talk_read(&hears[1], bad, i % 3u ? length : i % length)) refused++;
        else assert(talk_valid(&hears[1]));
    }
    assert(refused > 5000);
    room_stop();
    assert(room_set_save_path(""));
    assert(!system(TextFormat("rm -r %s", path)));
}

/* ---- talk that is judged first ----
   This test plays talk-filter: it answers when and what it wants. */
static int judge_door = -1, judge_line = -1;

static void judge_open(void)
{
    struct sockaddr_un at;
    memset(&at, 0, sizeof at);
    at.sun_family = AF_UNIX;
    snprintf(at.sun_path, sizeof at.sun_path, "%s", gate.path);
    unlink(gate.path);
    judge_door = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
    assert(judge_door >= 0 && !bind(judge_door, (struct sockaddr *)&at, sizeof at) && !listen(judge_door, 4));
}

static void judge_send(uint32 id, uint32 verdict)
{
    FilterAnswer a;
    memset(&a, 0, sizeof a);
    a.magic = FILTER_MAGIC;
    a.id = id;
    a.verdict = (uint8)verdict;
    assert(send(judge_line, &a, sizeof a, MSG_NOSIGNAL) == (ssize_t)sizeof a);
}

static void judge_hang_up(void) { close(judge_line); judge_line = -1; }

/* The next question, or zero. */
static uint32 judge_hear(char *text)
{
    FilterQuestion q;
    if (recv(judge_line, &q, sizeof q, MSG_DONTWAIT) != (ssize_t)sizeof q) return 0;
    assert(q.magic == FILTER_MAGIC && q.id && (q.kind == FILTER_LINE || q.kind == FILTER_SIGN) && q.text[0]);
    if (text) strcpy(text, q.text);
    return q.id;
}

static void turn(double *now) { room_tick(*now += 1.0 / 60); gate_update(*now); }

/* The server finds the program within a second or so. */
static void judge_meet(double *now)
{
    uint32 i;
    if (judge_line >= 0) judge_hang_up();
    for (i = 0; i < 90u && judge_line < 0; i++) { turn(now); judge_line = accept(judge_door, NULL, NULL); }
    assert(judge_line >= 0 && !gate.ready);
    judge_send(0, 0);
    turn(now);
    assert(gate.ready);
}

/* An order past the limits, as if the miner had waited long enough. */
static void speak(uint32 guest, uint32 kind, const char *text)
{
    Command c = {0};
    c.sequence = c.say_tick = 1u;
    c.say_kind = (uint8)kind;
    snprintf(c.say, sizeof c.say, "%s", text);
    room.net.talk_wait[guest + 1u] = 0;
    room.net.talk_budget = TALK_PER_SECOND;
    talk_order(&room, guest + 1u, &c, 0);
}

static const char *last_line(void) { return room.talk.said ? room.talk.lines[(room.talk.said - 1u) % TALK_LINES].text : ""; }

static void test_talk_gate(void)
{
    char folder[] = "/tmp/delve_gate_XXXXXX", door[100], text[100], world[200];
    static const char words_path[] = "server/talk-words.txt";
    double now = 1, before;
    uint32 a, b, c, i, said, seed = 1;
    int32 x, y;
    const TalkSign *sign;
    Player *body;
    assert(mkdtemp(folder));
    snprintf(door, sizeof door, "%s/door", folder);
    snprintf(world, sizeof world, "%s/world.marshal", folder);
    assert(room_set_limit(200) && room_set_save_path(world) && room_start(NULL, 0, 1));
    gate_start(door, words_path);
    assert(gate.words.count > 100u);
    for (i = 0; i < 3u; i++) assert(room_join() == (int)i);
    for (i = 0; i < 40u; i++) turn(&now);
    body = &room.net.frame.guests[1].body;

    /* Nobody there: the list alone, in the same turn. Lines go out, but no phone numbers, and signs do not. */
    speak(0, TALK_SAY, "hello");
    speak(0, TALK_SAY, "f.u.c.k");
    speak(0, TALK_SAY, "call 0722 555 013");
    speak(1, TALK_SIGN, "chest below");
    gate_update(now);
    assert(!gate.count && room.talk.said == 1u && !strcmp(last_line(), "hello") && !talk_sign_count(&room.talk));

    /* There, but it has not said a word yet: the same. */
    judge_open();
    for (i = 0; i < 90u && judge_line < 0; i++) { turn(&now); judge_line = accept(judge_door, NULL, NULL); }
    speak(0, TALK_SAY, "anybody?");
    gate_update(now);
    assert(!gate.count && room.talk.said == 2u);
    judge_send(0, 0);
    turn(&now);
    assert(gate.ready);

    /* A line waits for its verdict, and shows only if that is good. */
    speak(0, TALK_SAY, "one");
    turn(&now);
    assert((a = judge_hear(text)) && !strcmp(text, "one") && !judge_hear(NULL));
    turn(&now);
    assert(gate.count == 1u && room.talk.said == 2u);
    judge_send(a, FILTER_PASS);
    turn(&now);
    assert(!gate.count && room.talk.said == 3u && !strcmp(last_line(), "one"));
    speak(0, TALK_SAY, "two");
    speak(0, TALK_SIGN, "two");
    turn(&now);
    assert((a = judge_hear(NULL)) && (b = judge_hear(NULL)));
    judge_send(a, FILTER_REFUSE);
    judge_send(b, FILTER_REFUSE);
    turn(&now);
    assert(!gate.count && room.talk.said == 3u && !talk_sign_count(&room.talk));

    /* Unsure means that nobody could be asked: a line goes out, a sign does not. */
    speak(0, TALK_SAY, "three");
    speak(0, TALK_SIGN, "three");
    turn(&now);
    judge_send(judge_hear(NULL), FILTER_UNSURE);
    judge_send(judge_hear(NULL), FILTER_UNSURE);
    turn(&now);
    assert(!gate.count && room.talk.said == 4u && !talk_sign_count(&room.talk));

    /* Verdicts in any order: what one miner says keeps its order, and holds up nobody else. */
    speak(0, TALK_SAY, "first");
    speak(1, TALK_SAY, "from another");
    speak(0, TALK_SAY, "second");
    turn(&now);
    a = judge_hear(NULL); b = judge_hear(NULL); c = judge_hear(NULL);
    judge_send(c, FILTER_PASS);
    judge_send(b, FILTER_PASS);
    judge_send(b, FILTER_REFUSE);                       /* twice, and somebody nobody asked about */
    judge_send(987654u, FILTER_PASS);
    turn(&now);
    assert(gate.count == 2u && room.talk.said == 5u && !strcmp(last_line(), "from another"));
    judge_send(a, FILTER_PASS);
    turn(&now);
    assert(!gate.count && room.talk.said == 7u && !strcmp(last_line(), "second") && !strcmp(room.talk.lines[5].text, "first"));

    /* A sign stands where it was written, not where its miner is by now. Everybody hears of it. */
    speak(0, TALK_SIGN, "careful");
    assert(sign_place(&room, body, &x, &y));
    turn(&now);
    a = judge_hear(NULL);
    body->x += 9;
    judge_send(a, FILTER_PASS);
    turn(&now);
    assert(talk_sign_count(&room.talk) == 1u && (sign = sign_at(&room.talk, x, y)) && !strcmp(sign->text, "careful"));
    turn(&now);
    assert(!judge_hear(NULL));                          /* it has been judged and need not be again */
    body->x -= 9;

    /* Changed and taken away while the change waits: in this order. */
    speak(0, TALK_SIGN, "careful!");
    speak(0, TALK_SIGN, "");
    turn(&now);
    a = judge_hear(NULL);
    assert(a && !judge_hear(NULL) && gate.count == 2u && !strcmp(sign->text, "careful"));
    judge_send(a, FILTER_PASS);
    turn(&now);
    assert(!gate.count && !talk_sign_count(&room.talk));

    /* Every sign is taken down while one waits: it does not come up afterwards, but the line said with it does. */
    said = room.talk.said;
    speak(0, TALK_SIGN, "too late");
    speak(0, TALK_SAY, "just a line");
    turn(&now);
    a = judge_hear(NULL); b = judge_hear(NULL);
    room_signs_clear();
    gate_signs_drop();
    judge_send(a, FILTER_PASS);
    judge_send(b, FILTER_PASS);
    turn(&now);
    assert(!gate.count && !talk_sign_count(&room.talk) && room.talk.said == said + 1u);

    /* The ground is dug away before the verdict comes. */
    speak(0, TALK_SIGN, "no ground");
    turn(&now);
    a = judge_hear(NULL);
    b = room.tiles[y + 1][x];
    room.tiles[y + 1][x] = TK_AIR;
    judge_send(a, FILTER_PASS);
    turn(&now);
    assert(!gate.count && !talk_sign_count(&room.talk));
    room.tiles[y + 1][x] = (uint8)b;

    /* The miner leaves, and somebody else gets the slot, before or after the verdict. A sign of theirs still goes up. */
    said = room.talk.said;
    speak(1, TALK_SAY, "bye");
    speak(1, TALK_SIGN, "gone fishing");
    turn(&now);
    a = judge_hear(NULL); b = judge_hear(NULL);
    room_leave(1);
    judge_send(a, FILTER_PASS);
    gate_update(now);
    assert(room.talk.said == said && gate.count == 1u);
    judge_send(b, FILTER_PASS);
    turn(&now);
    assert(talk_sign_count(&room.talk) == 1u);
    assert(room_join() == 1);
    turn(&now);
    speak(1, TALK_SAY, "I am new");
    turn(&now);
    a = judge_hear(NULL);
    room_leave(1);
    assert(room_join() == 1);
    judge_send(a, FILTER_PASS);
    turn(&now);
    turn(&now);
    assert(!gate.count && room.talk.said == said);

    /* A new floor: nothing from the old one, however good. */
    speak(0, TALK_SAY, "wait");
    speak(0, TALK_SIGN, "old floor");
    turn(&now);
    a = judge_hear(NULL); b = judge_hear(NULL);
    speak(2, TALK_SIGN, "in the last tick of it");
    room.run->floor++;
    floor_enter(&room, &rules);
    judge_send(a, FILTER_PASS);
    judge_send(b, FILTER_PASS);
    turn(&now);
    assert(!gate.count && room.talk.said == said && !talk_sign_count(&room.talk) && !judge_hear(NULL));

    /* It dies with questions open: the list, at once. The next one is found again. */
    speak(0, TALK_SAY, "still here");
    speak(1, TALK_SAY, "pula");
    speak(2, TALK_SIGN, "sign");
    turn(&now);
    assert(gate.count == 3u);
    judge_hang_up();
    turn(&now);
    assert(!gate.ready && !gate.count && room.talk.said == ++said && !strcmp(last_line(), "still here") && !talk_sign_count(&room.talk));
    judge_meet(&now);

    /* Stuck: two seconds for what is on its way, and nothing for what comes later, although its door is open. */
    speak(0, TALK_SAY, "slow");
    turn(&now);
    before = now;
    while (gate.count) turn(&now);
    assert(now - before > 1.9 && now - before < 2.1 && room.talk.said == ++said && gate.late == 1u);
    for (i = 0; i < 100u; i++) turn(&now);              /* connected again, without a word */
    assert(gate.fd >= 0 && !gate.ready);
    speak(0, TALK_SAY, "quick");
    gate_update(now);
    assert(!gate.count && room.talk.said == ++said);
    while ((judge_line = accept(judge_door, NULL, NULL)) >= 0) judge_hang_up();
    judge_meet(&now);

    /* A crowd that talks as much as it may, to a judge who never answers, never fills the table. */
    for (i = 0; i < 600u; i++)
    {
        room.net.talk_budget = fminf(TALK_PER_SECOND, i ? room.net.talk_budget : TALK_PER_SECOND);
        for (a = 0; a < 3u && room.net.talk_budget >= 1.0f; a++)
        {
            float budget = room.net.talk_budget;
            speak(a, a == 2u ? TALK_SIGN : TALK_SAY, "spam");
            room.net.talk_budget = budget - 1.0f;
        }
        turn(&now);
        if (gate.fd >= 0 && !gate.ready && (judge_line = accept(judge_door, NULL, NULL)) >= 0) judge_send(0, 0);
        assert(gate.count <= 64u);
    }
    assert(!gate.full);
    /* More than that is dropped, not written past the end. */
    judge_meet(&now);
    for (i = 0; i < 2u * GATE_WAITING; i++) { speak(i % 3u, TALK_SAY, "too much"); gate_take(now); }
    assert(gate.count == GATE_WAITING && gate.full >= GATE_WAITING);
    judge_hang_up();
    turn(&now);
    assert(!gate.count);

    /* Anything at all from the other side: thrown out, or ignored. */
    for (i = 0; i < 3000u; i++)
    {
        uint8 junk[40];
        FilterAnswer *answer = (FilterAnswer *)(void *)junk;
        uint32 k, size;
        if (i % 7u == 0) speak(i % 3u, i & 1u ? TALK_SAY : TALK_SIGN, "junk");
        if (judge_line < 0) judge_line = accept(judge_door, NULL, NULL);
        for (k = 0; k < sizeof junk; k++) junk[k] = (uint8)((seed = seed * 1664525u + 1013904223u) >> 16);
        size = (seed >> 8) % 3u ? (uint32)sizeof *answer : seed % (sizeof junk + 1u);
        if ((seed >> 10) % 4u) answer->magic = FILTER_MAGIC;
        if ((seed >> 12) % 2u) answer->id %= 2u;
        if ((seed >> 13) % 2u) answer->id = gate.question - (seed >> 20) % 3u;
        if ((seed >> 14) % 4u) answer->verdict %= 5u;
        if (judge_line >= 0 && send(judge_line, junk, size, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) judge_hang_up();
        turn(&now);
        assert(gate.count <= GATE_WAITING && talk_valid(&room.talk));
    }
    close(judge_door);
    judge_door = -1;
    if (judge_line >= 0) judge_hang_up();
    for (i = 0; i < 200u; i++) turn(&now);
    assert(gate.fd < 0 && !gate.count);

    /* Signs from before there was a filter: judged once, a few at a time, and the refused ones go. */
    signs_clear(&room.talk);
    for (i = 0; i < 9u; i++)
    {
        room.tiles[30][100 + 2 * i] = TK_AIR;
        room.tiles[31][100 + 2 * i] = TK_STONE;
        sign_put(&room, (int32)(100u + 2u * i), 30, i, i == 7u ? "muie" : TextFormat("sign %u", i));
    }
    world_dirty = 1;                                    /* a tick would have said so */
    assert(talk_sign_count(&room.talk) == 9u);
    room_leave(0); room_leave(1); room_leave(2);
    turn(&now);
    room_stop();                                        /* that saves them */
    assert(room_start(NULL, 0, 1) && talk_sign_count(&room.talk) == 9u);
    gate_start(door, words_path);
    for (i = 0; i < 9u; i++) turn(&now);                /* nobody plays and nobody judges: the list takes one away */
    assert(talk_sign_count(&room.talk) == 8u && !sign_at(&room.talk, 114, 30));
    for (i = 0; i < 9u; i++) { turn(&now); assert(!gate.count); }
    judge_open();
    judge_meet(&now);
    for (c = 0, i = 0; i < 40u; i++)
    {
        for (b = 0; (a = judge_hear(text)); b++)
        {
            c++;
            judge_send(a, !strcmp(text, "sign 3") ? FILTER_REFUSE : !strcmp(text, "sign 5") ? FILTER_UNSURE : FILTER_PASS);
        }
        assert(b <= GATE_OLD_SIGNS);
        turn(&now);
    }
    assert(c == 8u && talk_sign_count(&room.talk) == 7u && !sign_at(&room.talk, 106, 30) && sign_at(&room.talk, 110, 30));
    for (now += GATE_SIGN_AGAIN, i = 0; i < 9u; i++) turn(&now);
    assert((a = judge_hear(text)) && !strcmp(text, "sign 5") && !judge_hear(NULL));     /* the only one still open */
    judge_send(a, FILTER_REFUSE);
    turn(&now);
    assert(talk_sign_count(&room.talk) == 6u && gate.old_signs_removed == 3u);
    room_stop();
    assert(room_start(NULL, 0, 1) && talk_sign_count(&room.talk) == 6u);                /* gone from the file too */
    judge_hang_up();
    close(judge_door);
    if (gate.fd >= 0) close(gate.fd);

    /* While an old sign is being judged somebody writes something else on it: that is not taken away for what stood there. */
    unlink(door);
    judge_open();
    gate_start(door, words_path);
    assert(room_join() == 0);
    judge_meet(&now);
    turn(&now);
    a = judge_hear(text);
    assert(a && !strncmp(text, "sign ", 5));
    for (i = 0; i < TALK_SIGNS && strcmp(room.talk.signs[i].text, text); i++) {}
    assert(i < TALK_SIGNS);
    x = room.talk.signs[i].x;
    y = room.talk.signs[i].y;
    sign_put(&room, x, y, 2, "changed");
    judge_send(a, FILTER_REFUSE);
    turn(&now);
    assert((sign = sign_at(&room.talk, x, y)) && !strcmp(sign->text, "changed") && talk_sign_count(&room.talk) == 6u);
    for (i = 0; i < 20u; i++) { while ((a = judge_hear(NULL))) judge_send(a, FILTER_PASS); turn(&now); }

    /* The writer of a sign has left, and so has everybody, when its verdict comes. The sleeping mine still saves it. */
    speak(0, TALK_SIGN, "good night");
    turn(&now);
    a = judge_hear(text);
    assert(a && !strcmp(text, "good night"));
    room_leave(0);
    for (i = 0; i < 3u || world_dirty; i++) { assert(i < 100u); room_tick(now += 6); }
    gate.waiting[0].due = now + 1;
    judge_send(a, FILTER_PASS);
    gate_update(now);
    assert(talk_sign_count(&room.talk) == 7u && world_dirty);
    room_stop();
    assert(room_start(NULL, 0, 1) && talk_sign_count(&room.talk) == 7u);
    judge_hang_up();
    close(judge_door);
    if (gate.fd >= 0) close(gate.fd);

    /* No word list and no program: silence is safer than anything goes, but old signs stay. */
    gate_start(door, "/nowhere");
    unlink(door);
    assert(room_join() == 0);
    for (i = 0; i < 9u; i++) turn(&now);
    speak(0, TALK_SAY, "hello");
    turn(&now);
    assert(!gate.count && !room.talk.said && talk_sign_count(&room.talk) == 7u);
    room_stop();
    memset(&gate, 0, sizeof gate);
    gate.fd = -1;
    assert(room_set_save_path(""));
    assert(!system(TextFormat("rm -r %s", folder)));
}

int main(void)
{
    test_coder();
    test_directions();
    test_loot_matching();
    test_commands();
    test_limits_and_no_udp();
    test_everyone_sees_everyone();
    test_join_leave_reuse_and_sleep();
    test_command_validation_and_timeout();
    test_bursts_and_odd_keys();
    test_slow_clients_rock_and_floors();
    test_damaged_messages();
    test_talk();
    test_talk_gate();
    test_upstream_mode();
    test_persistence_and_recovery();
    test_players_come_back();
    test_remembering_is_bounded();
    test_remembered_file();
    puts("room tests passed (coder, commands, limits, everyone visible, slot reuse, validation, silence, bursts, odd keys, slow clients, rock, floors, damaged messages, talk, talk that is judged first, upstream, persistence & recovery, returning players and their file)");
    return 0;
}
