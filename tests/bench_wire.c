/* What a crowd costs, with no sockets in the way. Runs the real room with
   scripted miners, sends their commands through the browser's encoder, and
   decodes every snapshot into an independent copy that has to stay equal.

   build/bench_wire MINERS [crowd|spread] [human|walk|mine|fight|idle] [SECONDS] */
#define WIRE_STATS
#include "../server/room.c"
#include <assert.h>

#include "crowd_script.h"

static void scatter(Player *p)
{
    uint32 attempt;
    for (attempt = 0; attempt < 2000u; attempt++)
    {
        int32 x = 12 + (int32)rng_below(&script_rng, WORLD_WIDTH - 24), y = room.surface_y[x] - 2;
        if (attempt & 1u) y += 7 + (int32)rng_below(&script_rng, (uint32)(WORLD_HEIGHT - 20 - y));
        if (abs(x - room.run->portal_x) < 60 && abs(y - room.run->portal_y) < 60) continue;
        if (world_box_overlaps_solid(&room, (float)x + 0.1f, (float)y, p->width, p->height)) continue;
        p->x = (float)x + 0.1f;
        p->y = (float)y;
        return;
    }
}

static int by_value(const void *a, const void *b) { uint32 x = *(const uint32 *)a, y = *(const uint32 *)b; return (x > y) - (x < y); }

int main(int argc, char **argv)
{
    static WireState client;
    static Script scripts[ROOM_MAX_GUESTS];
    static Command commands[ROOM_MAX_GUESTS], sent[ROOM_MAX_GUESTS];
    static uint32 quiet[ROOM_MAX_GUESTS], encode[1u << 16], decode[1u << 16], simulate[1u << 20], size[1u << 16];
    static WireSelf selves[ROOM_MAX_GUESTS];
    static uint8 message[WIRE_MESSAGE_MAX];
    uint32 n = argc > 1 ? (uint32)atoi(argv[1]) : 1000u, i, tick, length, snapshots = 0, keys = 0, key = 0, kind, floor;
    const char *where = argc > 2 ? argv[2] : "crowd", *mood = argc > 3 ? argv[3] : "human";
    double seconds = argc > 4 ? atof(argv[4]) : 20.0, now = 0;
    uint64 down = 0, own = 0, up = 0, up_messages = 0, edits = 0, exact = 0;
    const uint8 *bytes;
    assert(n && room_set_limit(n) && room_start(NULL, 0, 0));
    for (i = 0; i < n; i++) assert(room_join() == (int)i);
    room_tick(0.001);
    if (!strcmp(where, "spread")) for (i = 1; i <= n; i++) scatter(&room.net.frame.guests[i].body);
    floor = room.run->floor;
    for (tick = 1; tick <= (uint32)(seconds * 60) && snapshots < 1u << 16; tick++)
    {
        now = tick / 60.0;
        for (i = 0; i < n; i++)
        {
            script_step(&scripts[i], &commands[i], &room.net.frame.guests[i + 1u].body, mood, tick);
            if (wire_command_due(&sent[i], &commands[i], quiet[i]))
            {
                uint8 packed[WIRE_COMMAND_MAX];
                length = wire_command_write(packed, &sent[i], &commands[i]);
                assert(length <= WIRE_COMMAND_MAX && room_command_bytes(i, packed, length, now));
                up += length;
                up_messages++;
                quiet[i] = 0;
            }
            else quiet[i]++;
        }
        room_tick(now);
        simulate[tick] = stats.last_sim_us;
        if (!room_share(&bytes, &length)) continue;
        kind = bytes ? WIRE_SNAPSHOT : WIRE_KEY;
        if (!bytes)
        {
            bytes = room_key(&length);
            assert(bytes);
            for (i = 0; i < n; i++) room_self_reset(i);
            memset(selves, 0, sizeof selves);
            keys++;
        }
        else
        {
            down += length;
            edits += truth.edit_count[0] + truth.edit_count[1] + truth.edit_count[2];
        }
        /* The first client goes through the whole receive path, the others share its state. */
        memcpy(message + 2 + WIRE_SELF_MAX, bytes, length);
        for (i = 0; i < n; i++)
        {
            uint8 packed[WIRE_SELF_MAX];
            const Guest *want = &room.net.frame.guests[i + 1u];
            Guest got;
            int k = room_self(i, packed);
            assert(k > 0 && k <= (int)WIRE_SELF_MAX);
            if (!i)
            {
                uint8 *m = message + WIRE_SELF_MAX - k;
                uint64 t0;
                m[0] = (uint8)kind;
                m[1] = (uint8)k;
                memcpy(m + 2, packed, (size_t)k);
                t0 = room_now_us();
                assert(wire_receive(&client, &selves[0], &got, m, 2u + (uint32)k + length) == kind);
                if (kind == WIRE_SNAPSHOT)
                {
                    decode[snapshots] = (uint32)(room_now_us() - t0);
                    encode[snapshots] = stats.last_snapshot_us;
                    size[snapshots++] = length;
                }
            }
            else assert(wire_self_read(&selves[i], &got, &client, packed, (uint32)k));
            assert(!memcmp(&got.body.x, &want->body.x, 4 * sizeof(float)) && got.body.attack_cooldown == want->body.attack_cooldown &&
                   got.body.health == want->body.health && got.dash_time == want->dash_time && got.id == want->id);
            assert(!wire_moved(&shared.guests[i + 1u], want));
            own += (uint64)k;
            exact += !(packed[0] & SELF_MORE) || !(packed[1] & (SELF_MOTION >> 8));
        }
        if (memcmp(&client, &shared, sizeof client))
        {
            uint32 at = 0;
            while (((uint8 *)&client)[at] == ((uint8 *)&shared)[at]) at++;
            fprintf(stderr, "\ndiverged at tick %u, key %d: byte %u; surface %zu guests %zu bodies %zu quiet %zu models %zu tiles %zu; counts %u %u %u\n", tick, kind == WIRE_KEY, at,
                    offsetof(WireState, surface_y), offsetof(WireState, guests), offsetof(WireState, bodies), offsetof(WireState, body_quiet),
                    offsetof(WireState, models), offsetof(WireState, tiles), shared.body_count[0], shared.body_count[1], shared.body_count[2]);
            return 1;
        }
        assert(!memcmp(shared.tiles, room.tiles, sizeof shared.tiles));
    }
    room_key(&key);
    qsort(simulate + 1, tick - 1u, 4, by_value);
    qsort(encode, snapshots, 4, by_value);
    qsort(decode, snapshots, 4, by_value);
    qsort(size, snapshots, 4, by_value);
    seconds = snapshots / 20.0;
    printf("%u miners, %s, %s: %.0f s, %u keys, floor %u -> %u, %u enemies, %.0f tiles/s\n",
           n, where, mood, seconds, keys, floor, room.run->floor, room.run->enemy_count, edits / seconds);
    printf("  shared   %6.0f bytes/snapshot (p99 %u)  %.2f bits per miner  %.1f kbit/s\n", (double)down / snapshots, size[snapshots * 99u / 100u],
           down * 8.0 / snapshots / n, down * 8.0 / seconds / 1000);
    printf("  private  %6.1f bytes  (%.0f%% predicted exactly)\n", (double)own / snapshots / n, exact * 100.0 / snapshots / n);
    printf("  spent    globals %.0f  buttons %.0f  rock %.0f  fixes %.0f (%.1f/snapshot)  poses %.0f (%.1f)  enemies %.0f  pickups %.0f  bolts %.0f  bits/snapshot\n",
           wire_spent[WIRE_SPENT_GLOBALS] / snapshots, wire_spent[WIRE_SPENT_BUTTONS] / snapshots, wire_spent[WIRE_SPENT_EDITS] / snapshots,
           wire_spent[WIRE_SPENT_FIXES] / snapshots, wire_fixes / 2.0 / snapshots, wire_spent[WIRE_SPENT_POSES] / snapshots, wire_poses / 2.0 / snapshots,
           wire_spent[WIRE_SPENT_BODIES] / snapshots, wire_spent[WIRE_SPENT_BODIES + 1] / snapshots, wire_spent[WIRE_SPENT_BODIES + 2] / snapshots);
    printf("  up       %.1f messages/s per miner, %.1f bytes each\n", up_messages / seconds / n, (double)up / up_messages);
    printf("  key      %u bytes (rock %u)\n", key, rock_length);
    printf("  time us  tick p50 %u p99 %u, encode p50 %u p99 %u, decode p50 %u p99 %u\n", simulate[tick / 2], simulate[tick * 99u / 100u],
           encode[snapshots / 2], encode[snapshots * 99u / 100u], decode[snapshots / 2], decode[snapshots * 99u / 100u]);
    printf("  everyone %.1f Mbit/s of payload with framing\n", (down + 6.0 * snapshots + own / (double)n) * n * 8 / seconds / 1e6);
    room_stop();
    return 0;
}
