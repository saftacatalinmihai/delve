/* The real browser client against the real room, over a pretend network with
   delay and bursts. Everything a player asks for once must happen once. */
#include "../server/room.c"
#undef NDEBUG
#include <assert.h>
#include "client.h"

typedef struct { double at; uint32 size; uint8 *bytes; } Packet;
static Packet up[4096], down[4096];
static uint32 up_first, up_end, down_first, down_end, client_serial;
static double clock_now, burst;
static int guest;

static void packet_put(Packet *queue, uint32 *end, double at, const uint8 *bytes, uint32 size)
{
    Packet *p = &queue[(*end)++ % 4096u];
    p->at = at;
    p->size = size;
    p->bytes = (uint8 *)malloc(size);
    memcpy(p->bytes, bytes, size);
}

void client_output(const uint8_t *bytes, uint32_t length)
{
    double at = clock_now + 0.03;
    if (burst > 0) at = ceil(at / burst) * burst;
    packet_put(up, &up_end, at, bytes, length);
}

static void network_drop(void)
{
    for (; up_first != up_end; up_first++) free(up[up_first % 4096u].bytes);
    for (; down_first != down_end; down_first++) free(down[down_first % 4096u].bytes);
}

static void server_step(void)
{
    static uint8 message[WIRE_MESSAGE_MAX];
    const uint8 *bytes;
    uint32 size;
    for (; up_first != up_end && up[up_first % 4096u].at <= clock_now; up_first++)
    {
        Packet *p = &up[up_first % 4096u];
        assert(room_command_bytes((unsigned)guest, p->bytes, p->size, clock_now));
        free(p->bytes);
    }
    room_tick(clock_now);
    if (!room_share(&bytes, &size)) return;
    {
        int own, key = !bytes || client_serial != room_world_serial();
        if (key)
        {
            bytes = room_key(&size);
            assert(bytes);
            room_self_reset((unsigned)guest);
            client_serial = room_world_serial();
        }
        own = room_self((unsigned)guest, message + 2);
        if (own < 0) own = 0;
        message[0] = key ? WIRE_KEY : WIRE_SNAPSHOT;
        message[1] = (uint8)own;
        memcpy(message + 2 + own, bytes, size);
        packet_put(down, &down_end, clock_now + 0.03, message, 2u + (uint32)own + size);
    }
}

static void client_hear(void)
{
    for (; down_first != down_end && down[down_first % 4096u].at <= clock_now; down_first++)
    {
        Packet *p = &down[down_first % 4096u];
        assert(client_receive(p->bytes, p->size));
        free(p->bytes);
    }
}

static void world_start(void)
{
    room_stop();
    assert(room_set_limit(4) && room_start(NULL, 0, 1));
    rules.enemy_spawn_rate = 0;
    room.run->gold = 100000;
    room.run->inventory[TK_PLANK] = room.run->inventory[TK_TORCH] = 60000;
    network_drop();
    guest = room_join();
    client_serial = 0;
    client_start();
}

typedef enum { ASK_CLICK, ASK_JUMP, ASK_DASH, ASK_TWO_ORDERS, ASK_COUNT } Ask;

static void test_everything_asked_happens_once(double fps, double batch, Ask ask)
{
    static const char *const names[ASK_COUNT] = { "clicks", "jumps", "dashes", "orders" };
    const Guest *g = &room.net.frame.guests[1];
    uint32 period = (uint32)(fps * 1.5), frame, asked = 0, done = 0;     /* longer than any cooldown */
    double next_tick = 1;
    world_start();
    burst = batch;
    for (frame = 0; frame < (uint32)(fps * 30); frame++)
    {
        double drawn = 1 + frame / fps;
        ClientInput in = {0};
        uint32 phase = frame % period;
        for (; next_tick <= drawn; next_tick += 1.0 / 60)
        {
            uint32 tonics = room.run->tonics, torches = room.run->inventory[TK_TORCH];
            float cooldown = g->dash_cooldown, attack = g->body.attack_cooldown, vy = g->body.vy;
            clock_now = next_tick;
            server_step();
            if (ask == ASK_CLICK) done += g->body.attack_cooldown > attack;
            else if (ask == ASK_JUMP) done += g->body.vy < -10 && vy >= -5;
            else if (ask == ASK_DASH) done += g->dash_cooldown > cooldown;
            else done += (room.run->tonics > tonics) + (room.run->inventory[TK_TORCH] > torches);
        }
        clock_now = drawn;
        client_hear();
        if (frame > fps && frame < fps * 28)
        {
            if (ask == ASK_CLICK && !phase) in.use = NET_FIRE;
            if (ask == ASK_JUMP && !phase) in.jump = 1;
            if (ask == ASK_DASH && !phase) in.actions = ACT_DASH;
            if (ask == ASK_TWO_ORDERS && !phase) in.recipe = TONIC + 1;
            if (ask == ASK_TWO_ORDERS && phase == (uint32)(fps * 0.06) + 1u) in.recipe = TORCHES + 1;
            asked += in.use || in.jump || in.actions || in.recipe;
        }
        client_frame(in, (float)(1 / fps));
    }
    if (asked != done || !asked)
    {
        fprintf(stderr, "%s at %.0f frames/s, packets every %.0f ms: asked %u, got %u\n", names[ask], fps, batch * 1000, asked, done);
        abort();
    }
}

/* Lifting a finger must not use the place where no finger is. */
static void test_lift_keeps_the_aim(double fps, int use)
{
    const Guest *g = &room.net.frame.guests[1];
    uint32 frame, i, used = 0, shots = 0, wrong = 0;
    double next_tick = 1;
    world_start();
    burst = 0;
    for (frame = 0; frame < (uint32)(fps * 30); frame++)
    {
        double drawn = 1 + frame / fps;
        ClientInput in = {0};
        for (; next_tick <= drawn; next_tick += 1.0 / 60)
        {
            clock_now = next_tick;
            server_step();
            used += room.net.commands[1].use != 0;
            wrong += g->body.facing_left != 0;
            for (i = 0; i < room.bolt_count; i++) { shots++; wrong += room.bolts[i].velocity.x < 0; }
        }
        clock_now = drawn;
        client_hear();
        if (frame > fps && frame % (uint32)(fps * 0.73) < (uint32)(fps * 0.31)) in.use = use;
        client_frame(in, (float)(1 / fps));
    }
    if (wrong || !used || (use == NET_BOW && !shots))
    {
        fprintf(stderr, "lifting a finger at %.0f frames/s, use %d: %u ticks used, %u wrong\n", fps, use, used, wrong);
        abort();
    }
}

/* A hidden tab reconnects without drawing. Its last order must not count again. */
static void test_reconnect_repeats_nothing(void)
{
    uint32 step, gold = 0, tonics = 0;
    world_start();
    burst = 0;
    for (step = 0; step < 600; step++)
    {
        ClientInput in = {0};
        clock_now = 1 + step / 60.0;
        server_step();
        client_hear();
        if (step == 200) in.recipe = TONIC + 1;
        if (step == 300)
        {
            gold = room.run->gold;
            tonics = room.run->tonics;
            assert(gold < 100000);
            room_leave((unsigned)guest);
            network_drop();
            client_reconnect();
            guest = room_join();
            client_serial = 0;
        }
        if (step < 300 || step > 400) client_frame(in, 1.0f / 60);
    }
    assert(room.run->gold == gold && room.run->tonics == tonics);
    assert(room.net.frame.guests[guest + 1].processed > 100 && !client_closed);
}

/* A new page takes up the tool, and stands where the old one stood. A page that
   only lost its connection keeps its own choice, whatever the server knows. */
static void test_refresh_and_blip(void)
{
    static const uint64 token[2] = { 3, 4 };
    const Guest *g;
    uint32 step, gold = 0;
    float x = 0;
    world_start();
    burst = 0;
    room_resume((unsigned)guest, token);
    for (step = 0; step < 900; step++)
    {
        ClientInput in = {0};
        g = &room.net.frame.guests[guest + 1];
        clock_now = 1 + step / 60.0;
        server_step();
        client_hear();
        if (step == 30) *client_tool() = 3;
        if (step > 30 && step < 200) in.use = 1;
        if (step == 210) { in.recipe = TONIC + 1; in.actions = ACT_DASH; }
        if (step == 300 || step == 600)
        {
            gold = room.run->gold;
            x = g->body.x;
            assert(gold < 100000 && g->tool.slot == 3);
            room_leave((unsigned)guest);
            network_drop();
            if (step == 300) client_start();        /* refresh */
            else client_reconnect();
            guest = room_join();
            client_serial = 0;
            if (step == 300) room_resume((unsigned)guest, token);
        }
        client_frame(in, 1.0f / 60);
        if (step == 400 || step == 700) assert(*client_tool() == 3 && g->tool.slot == 3 && room.run->gold == gold && g->dash_cooldown == 0);
        if (step == 400) assert(g->body.x == x);
    }
}

/* The map of where you have been lasts as long as this floor of this mine. */
static void test_map_belongs_to_one_floor(void)
{
    uint32 step;
    world_start();
    burst = 0;
    for (step = 0; step <= 400; step++)
    {
        ClientInput in = {0};
        clock_now = 1 + step / 60.0;
        server_step();
        client_hear();
        client_frame(in, 1.0f / 60);
        if (!step || step % 100u) continue;
        /* the far corner is never in sight: kept over a lost connection, gone on another floor and in another mine */
        assert(client_map()[0] == (step == 200));
        client_map()[0] = 1;
        if (step == 100)
        {
            room_leave((unsigned)guest);
            network_drop();
            client_reconnect();
            guest = room_join();
            client_serial = 0;
        }
        if (step == 200) { room.run->floor++; floor_enter(&room, &rules); }
        if (step == 300) { room.run->run_seed++; floor_enter(&room, &rules); }
    }
}

int main(void)
{
    static const double fps[] = { 30, 60, 144 }, batches[] = { 0, 0.1, 0.2 };
    uint32 f, b, ask;
    for (f = 0; f < 3; f++) for (b = 0; b < 3; b++) for (ask = 0; ask < ASK_COUNT; ask++)
        test_everything_asked_happens_once(fps[f], batches[b], (Ask)ask);
    for (f = 0; f < 3; f++)
    {
        test_lift_keeps_the_aim(fps[f], 1);
        test_lift_keeps_the_aim(fps[f], NET_BOW);
    }
    test_reconnect_repeats_nothing();
    test_refresh_and_blip();
    test_map_belongs_to_one_floor();
    network_drop();
    room_stop();
    puts("client tests passed (clicks, jumps, dashes and orders at 30-144 frames/s through bursts of 0-200 ms; lifting a finger keeps the aim; reconnect repeats nothing; a refresh keeps place and tool; a map belongs to one floor)");
    return 0;
}
