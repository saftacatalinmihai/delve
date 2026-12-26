/* What every browser in the mine knows, and the bytes that keep it that way.

   One WireState is shared by everyone: the whole world and every miner in it.
   The server keeps one copy, each browser keeps one copy, and both step it with
   the same code (motion.h) from the same button changes. A snapshot therefore
   carries only what that prediction could not know: buttons pressed, tiles dug,
   damage taken. It is encoded once and the same bytes go to every client.

   - wire_snapshot() is both the encoder and the decoder. There is one control
     flow, so the two sides cannot disagree about the format.
   - A binary adaptive range coder spends close to the true information content:
     an idle miner costs a few thousandths of a bit per snapshot. The models
     persist between snapshots, which needs ordered, lossless delivery (TCP).
   - wire_key_*() is the full state for a client that joins or changes floor.
   - wire_self_*() is the small private part: the exact floats of the client's
     own miner for prediction, sent as differences from the shared state.
   Every read is bounds-checked and nothing allocates. Included by game.c. */
#ifndef DELVE_WIRE_H
#define DELVE_WIRE_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define WIRE_TICKS        3u            /* simulation ticks per snapshot: 60 Hz / 20 Hz */
#define WIRE_DT           (1.0f / 60.0f)
#define WIRE_SNAPSHOT_MAX (32u * 1024u)
#define WIRE_KEY_MAX      (768u * 1024u)
#define WIRE_ROCK_MAX     (256u * 1024u)
#define WIRE_SELF_MAX     96u
#define WIRE_COMMAND_MAX  104u
#define WIRE_EDITS_MAX    4096u         /* per tick; more is sent as a key */
#define WIRE_KIND_BITS    5u            /* of a tile: an edit with its place still fits in three bytes */
#define WIRE_KIND_MASK    ((1u << WIRE_KIND_BITS) - 1u)
#define WIRE_BODIES       (ENEMY_MAX + PICKUP_MAX + 128u)
#define WIRE_TURN         6.28318530718f

/* A message to a browser: kind, length of the private part, the private part,
   then bytes that are the same for everybody. Talk is not part of the shared
   state: it comes in messages of its own, after the snapshot of its tick. */
enum { WIRE_KEY = 1, WIRE_SNAPSHOT = 2, WIRE_TALK = 3 };
#define WIRE_MESSAGE_MAX (2u + WIRE_SELF_MAX + WIRE_KEY_MAX)

/* ---- binary adaptive range coder (LZMA style, two adaptation rates) ---- */
#define WIRE_FAST 5
#define WIRE_SLOW 8
typedef struct { uint16 fast, slow; } WireModel;            /* chance of a zero, of 65536 */

typedef struct {
    int decoding, error;
    uint32 range, code;
    uint64 low;
    uint32 pending;
    uint8 cache, started;
    uint8 *out;
    uint32 cap, pos;
    const uint8 *in;
    uint32 length;
#if defined(WIRE_STATS)
    double bits;             /* information spent, for tests/bench_wire.c */
#endif
} WireCoder;

#if defined(WIRE_STATS)
enum { WIRE_SPENT_GLOBALS, WIRE_SPENT_BUTTONS, WIRE_SPENT_EDITS, WIRE_SPENT_FIXES, WIRE_SPENT_POSES, WIRE_SPENT_BODIES, WIRE_SPENT_COUNT = WIRE_SPENT_BODIES + 3 };
static double wire_spent[WIRE_SPENT_COUNT];
static uint32 wire_fixes, wire_poses;
#define WIRE_ACCOUNT(what, statement) do { double before_ = c->bits; statement; wire_spent[what] += c->bits - before_; } while (0)
#define WIRE_COUNT(counter) (counter)++
#else
#define WIRE_ACCOUNT(what, statement) do { statement; } while (0)
#define WIRE_COUNT(counter) ((void)0)
#endif

static void wire_models_reset(void *models, uint32 bytes)
{
    WireModel *m = (WireModel *)models;
    uint32 i;
    for (i = 0; i < bytes / sizeof *m; i++) m[i].fast = m[i].slow = 32768u;
}

static void wire_encode_begin(WireCoder *c, uint8 *out, uint32 cap)
{
    memset(c, 0, sizeof *c);
    c->range = 0xFFFFFFFFu;
    c->out = out;
    c->cap = cap;
}

/* The encoder drops trailing zeros, so reading past the end yields them. */
static uint8 wire_in(WireCoder *c)
{
    return c->pos < c->length ? c->in[c->pos++] : 0u;
}

static void wire_decode_begin(WireCoder *c, const uint8 *in, uint32 length)
{
    uint32 i;
    memset(c, 0, sizeof *c);
    c->decoding = 1;
    c->range = 0xFFFFFFFFu;
    c->in = in;
    c->length = length;
    for (i = 0; i < 4u; i++) c->code = (c->code << 8) | wire_in(c);
}

static void wire_out(WireCoder *c, uint8 v)
{
    if (c->pos >= c->cap) { c->error = 1; return; }
    c->out[c->pos++] = v;
}

static void wire_shift(WireCoder *c)
{
    if (c->low < 0xFF000000u || c->low > 0xFFFFFFFFu)
    {
        uint8 carry = (uint8)(c->low >> 32);
        if (c->started) wire_out(c, (uint8)(c->cache + carry));   /* the very first byte is always zero */
        c->started = 1;
        while (c->pending) { wire_out(c, (uint8)(0xFFu + carry)); c->pending--; }
        c->cache = (uint8)(c->low >> 24);
    }
    else c->pending++;
    c->low = (c->low & 0x00FFFFFFu) << 8;
}

/* Returns the encoded length, which is zero when nothing at all was surprising. */
static uint32 wire_encode_end(WireCoder *c)
{
    uint64 top = c->low + c->range - 1u, keep = ~(uint64)0;
    uint32 i;
    /* Of all values in the final interval, pick the one ending in most zeros. */
    while ((keep << 8) && (top & (keep << 8)) >= c->low) keep <<= 8;
    c->low = top & keep;
    for (i = 0; i < 5u; i++) wire_shift(c);
    while (c->pos && !c->out[c->pos - 1u]) c->pos--;
    return c->pos;
}

static uint32 wire_bit(WireCoder *c, WireModel *m, uint32 bit)
{
    uint32 zero = ((uint32)m->fast + m->slow) >> 1, bound = (c->range >> 16) * zero;
    if (c->decoding) bit = c->code >= bound;
#if defined(WIRE_STATS)
    c->bits -= log2((bit ? 65536.0 - zero : zero) / 65536.0);
#endif
    if (!bit)
    {
        c->range = bound;
        m->fast = (uint16)(m->fast + ((65535u - m->fast) >> WIRE_FAST));
        m->slow = (uint16)(m->slow + ((65535u - m->slow) >> WIRE_SLOW));
    }
    else
    {
        c->range -= bound;
        if (c->decoding) c->code -= bound;
        else c->low += bound;
        m->fast = (uint16)(m->fast - (m->fast >> WIRE_FAST));
        m->slow = (uint16)(m->slow - (m->slow >> WIRE_SLOW));
    }
    while (c->range < 0x01000000u)
    {
        c->range <<= 8;
        if (c->decoding) c->code = (c->code << 8) | wire_in(c);
        else wire_shift(c);
    }
    return bit;
}

/* Incompressible bits, at most 16 at a time. */
static uint32 wire_raw(WireCoder *c, uint32 value, uint32 bits)
{
    uint32 result = 0;
    while (bits--)
    {
        uint32 bit = (value >> bits) & 1u;
        c->range >>= 1;
        if (c->decoding)
        {
            bit = c->code >= c->range;
            if (bit) c->code -= c->range;
        }
        else if (bit) c->low += c->range;
#if defined(WIRE_STATS)
        c->bits += 1;
#endif
        while (c->range < 0x01000000u)
        {
            c->range <<= 8;
            if (c->decoding) c->code = (c->code << 8) | wire_in(c);
            else wire_shift(c);
        }
        result = (result << 1) | bit;
    }
    return result;
}

/* Fixed width symbol, most significant bit first; models has 1 << bits entries. */
static uint32 wire_symbol(WireCoder *c, WireModel *models, uint32 value, uint32 bits)
{
    uint32 node = 1u, i = bits;
    while (i--) node = (node << 1) | wire_bit(c, &models[node], (value >> i) & 1u);
    return node - (1u << bits);
}

/* Any 32-bit value: its bit length in unary, then the bits below the top one. */
typedef struct { WireModel length[33], high[33]; } WireNumber;

static uint32 wire_uint(WireCoder *c, WireNumber *n, uint32 value)
{
    uint32 length = 0, want = value ? 32u - (uint32)__builtin_clz(value) : 0u, result, low;
    while (length < 32u && wire_bit(c, &n->length[length], length < want)) length++;
    if (length < 2u) return length;
    low = length - 2u;
    result = 2u | wire_bit(c, &n->high[length], (value >> low) & 1u);
    while (low)
    {
        uint32 take = low > 16u ? 16u : low;
        low -= take;
        result = (result << take) | wire_raw(c, (value >> low) & ((1u << take) - 1u), take);
    }
    return result;
}

static int32 wire_int(WireCoder *c, WireNumber *n, WireModel *sign, int32 value)
{
    uint32 size = wire_uint(c, n, value < 0 ? 0u - (uint32)value : (uint32)value);
    if (!size) return 0;
    return wire_bit(c, sign, value < 0) ? (int32)(0u - size) : (int32)size;
}

/* ---- the shared state ---- */
enum { WG_SEED, WG_FLOOR, WG_GOLD, WG_KILLS, WG_LEVEL, WG_XP, WG_SEALS, WG_GEAR, WG_TONICS, WG_WARDENS,
       WG_PORTAL_X, WG_PORTAL_Y, WG_MAX_HEALTH, WG_MOVE_SPEED, WG_JUMP_SPEED, WG_GRAVITY, WG_REACH, WG_MINE_SPEED, WG_CHAIN, WG_FORM, WG_ITEMS };
#define WIRE_GLOBALS (WG_ITEMS + ITEM_COUNT)

typedef struct {
    Motion m;
    float squash;
    int16 move;              /* running, -255..255 */
    uint8 held;              /* jump button */
    uint8 id;                /* 0: vacant, else 1..255 so a reused slot is a different miner */
    uint8 lock;              /* facing: 0 follows movement, 1 right, 2 left */
    uint8 swing;             /* SWING_*: digging and slashing repeat until told otherwise */
    uint8 swing_tick;        /* since it began */
    uint8 angle;             /* of the swing, 32 steps */
} WireGuest;

enum { SWING_NONE, SWING_DIG, SWING_SLASH, SWING_PLACE };
static const float WIRE_SWING_SECONDS[4] = { 0, 0.25f, 0.21f, 0.12f };
static const uint8 WIRE_SWING_TICKS[4] = { 1, 15, 20, 8 };           /* until the next one can start */

typedef struct {
    float x, y, vx, vy;
    float age;               /* enemies: animation phase; pickups: seconds since dug; bolts: seconds left */
    float hop;
    int16 health;
    uint8 kind, bits;        /* bits: BODY_* */
} WireBody;                  /* an enemy, a pickup or a bolt */

enum { BODY_RESTING = 1, BODY_HURT = 2, BODY_SPENT = 4 };       /* spent: should be gone by the next snapshot */

typedef struct {
    WireModel global_any, global_one[WIRE_GLOBALS], end_any;
    WireNumber global_size;
    WireModel global_sign;
    /* miners */
    WireModel buttons[8], identity, arrive, tick[4], move_same[2], move_zero[3], move_sign[3], move_full;
    WireModel jump[2], held[4], dash;
    WireNumber move_size, slot_id;
    WireModel fix[8], fix_flag[3][2], fix_sign[4];
    WireNumber fix_size[4];
    WireModel pose[8], pose_left[2], pose_kind[4][4], pose_tick[32], pose_angle[32];
    /* rock */
    WireNumber edit_count, edit_gap;
    WireModel edit_kind[3][32];
    /* bodies: enemies, pickups, bolts */
    WireNumber body_fresh[3];
    WireModel body_off[3][3], body_gone[3], body_meta[3], body_kind[3][32], body_bits[3][4], body_ticks[2][4];
    WireNumber body_health[3], body_move[3][4], body_time[2];
    WireModel body_sign[3][6];
    WireModel shot_known, shot_prism, shot_ticks[4], shot_sign[2], drop_known, drop_sign[4];
    WireNumber shot_move, drop_speed[2], drop_move;
} WireModels;

typedef struct {
    uint32 tick, epoch, end;               /* end: one past the last slot ever used on this floor */
    uint32 dug;                            /* changes whenever a tile does */
    float run_time;
    uint32 body_count[3];
    uint32 globals[WIRE_GLOBALS];          /* floats as their bits */
    int32 surface_y[WORLD_WIDTH];
    WireGuest guests[DELVE_PLAYERS];
    WireBody bodies[WIRE_BODIES];
    uint8 body_quiet[WIRE_BODIES];
    WireModels models;
    uint8 tiles[WORLD_HEIGHT][WORLD_WIDTH];
} WireState;

/* The key copies these structs byte for byte; both ends are little-endian. */
typedef char wire_guest_packed[sizeof(WireGuest) == 52 ? 1 : -1];
typedef char wire_body_packed[sizeof(WireBody) == 28 ? 1 : -1];
typedef char wire_state_packed[offsetof(WireState, surface_y) == 4u * (8u + WIRE_GLOBALS) ? 1 : -1];

static const uint32 WIRE_BODY_FIRST[3] = { 0u, ENEMY_MAX, ENEMY_MAX + PICKUP_MAX };
static const uint32 WIRE_BODY_MAX[3] = { ENEMY_MAX, PICKUP_MAX, 128u };
static const uint32 WIRE_BODY_KINDS[3] = { EK_COUNT, ITEM_COUNT, HOSTILE + 1u };

/* What the server feeds the encoder: the true frame and how it came about. */
typedef struct {
    const NetFrame *frame;
    MotionInput input[WIRE_TICKS][DELVE_PLAYERS];
    uint32 edit_count[WIRE_TICKS];
    uint32 edits[WIRE_TICKS][WIRE_EDITS_MAX];   /* tile index << WIRE_KIND_BITS | kind, ascending */
    uint8 doubt[DELVE_PLAYERS];                 /* small disagreements seen last time */
    uint8 late[DELVE_PLAYERS];                  /* snapshots since a digger paused */
} WireTruth;

static uint32 wire_float_bits(float v) { uint32 u; memcpy(&u, &v, sizeof u); return u; }
static float wire_bits_float(uint32 u) { float v; memcpy(&v, &u, sizeof v); return v; }
static int32 wire_round(float v) { return (int32)floorf(v + 0.5f); }
static int32 wire_abs(int32 v) { return v < 0 ? -v : v; }

/* Lifetimes in the game are whole ticks added up in floats, compared with limits
   that are whole ticks too. Only the same sum lands on the same side. */
static float wire_age_after(uint32 class, uint8 kind, uint32 ticks)
{
    float age = class == 1u ? 0.0f : kind == HOSTILE ? 3.2f : 1.15f;
    while (ticks--) age += class == 1u ? WIRE_DT : -WIRE_DT;
    return age;
}

/* How many ticks a new pickup or bolt has existed: at most the snapshot's. */
static uint32 wire_age_ticks(const WireBody *b, uint32 class)
{
    float age = class == 1u ? b->age : (b->kind == HOSTILE ? 3.2f : 1.15f) - b->age;
    return (uint32)clamp_int32(wire_round(age * 60.0f), 0, WIRE_TICKS);
}

static uint8 wire_angle(float radians) { return (uint8)((uint32)wire_round(radians * (32.0f / WIRE_TURN)) & 31u); }
static float wire_angle_radians(uint8 a) { return (float)(a > 15u ? (int32)a - 32 : (int32)a) * (WIRE_TURN / 32.0f); }

static void wire_globals_pack(uint32 *g, const NetFrame *f)
{
    uint32 i;
    g[WG_SEED] = f->seed;
    g[WG_FLOOR] = f->floor;
    g[WG_GOLD] = f->gold;
    g[WG_KILLS] = f->kills;
    g[WG_LEVEL] = f->level;
    g[WG_XP] = f->xp;
    g[WG_SEALS] = f->seals;
    g[WG_GEAR] = f->gear;
    g[WG_TONICS] = f->tonics;
    g[WG_WARDENS] = f->wardens;
    g[WG_PORTAL_X] = (uint32)f->portal_x;
    g[WG_PORTAL_Y] = (uint32)f->portal_y;
    g[WG_MAX_HEALTH] = (uint32)f->max_health;
    g[WG_MOVE_SPEED] = wire_float_bits(f->move_speed);
    g[WG_JUMP_SPEED] = wire_float_bits(f->jump_speed);
    g[WG_GRAVITY] = wire_float_bits(f->gravity);
    g[WG_REACH] = wire_float_bits(f->reach);
    g[WG_MINE_SPEED] = wire_float_bits(f->mine_speed);
    g[WG_CHAIN] = f->chain;
    g[WG_FORM] = f->form;
    for (i = 0; i < ITEM_COUNT; i++) g[WG_ITEMS + i] = f->inventory[i];
}

static void wire_body_pack(WireBody *b, uint32 class, const NetFrame *f, uint32 i)
{
    memset(b, 0, sizeof *b);
    if (class == 0u)
    {
        const Enemy *e = &f->enemies[i];
        b->x = e->x;
        b->y = e->y;
        b->vx = e->vx;
        b->vy = e->vy;
        b->hop = mrui_clampf(e->hop_timer, -8.0f, 8.0f);
        b->age = fmodf(e->phase, 1000.0f);      /* starts over like wire_enemy_tick */
        b->health = (int16)clamp_int32(e->health, -32768, 32767);
        b->kind = e->kind;
        b->bits = (uint8)((e->on_ground ? BODY_RESTING : 0u) | (e->hurt_timer > 0 ? BODY_HURT : 0u));
    }
    else if (class == 1u)
    {
        const Pickup *p = &f->pickups[i];
        b->x = p->x;
        b->y = p->y;
        b->vx = p->vx;
        b->vy = p->vy;
        b->age = p->age;
        b->kind = p->item;
        b->bits = p->vy == 0.0f ? BODY_RESTING : 0u;
    }
    else
    {
        const Bolt *p = &f->bolts[i];
        b->x = p->at.x;
        b->y = p->at.y;
        b->vx = p->velocity.x;
        b->vy = p->velocity.y;
        b->age = p->life;
        b->kind = p->kind;
    }
}

/* Miners sorted into columns, to find the one a pickup flies to. */
#define WIRE_COLUMN 8u
typedef struct { uint16 first[WORLD_WIDTH / WIRE_COLUMN + 1u], next[DELVE_PLAYERS]; } WireColumns;

static void wire_columns_fill(WireColumns *columns, const WireState *w)
{
    uint32 i;
    memset(columns->first, 0, sizeof columns->first);          /* slot 0 is never a browser */
    for (i = 1; i < w->end; i++)
        if (w->guests[i].id)
        {
            uint32 at = (uint32)clamp_int32((int32)(w->guests[i].m.x + PLAYER_WIDTH * 0.5f), 0, WORLD_WIDTH - 1) / WIRE_COLUMN;
            columns->next[i] = columns->first[at];
            columns->first[at] = (uint16)i;
        }
}

/* pickup_array_update for one pickup, from what everybody knows. */
static void wire_pickup_tick(const WireState *w, const WireColumns *columns, WireBody *b, float gravity)
{
    float pull = loot_reach(w->globals[WG_GEAR]), best = pull * pull, to_x = 0, to_y = 0;
    uint32 hits;
    b->age += WIRE_DT;
    if (b->age > 0.35f)
    {
        float center_x = b->x + PICKUP_SIZE * 0.5f, center_y = b->y + PICKUP_SIZE * 0.5f;
        uint32 at = (uint32)clamp_int32((int32)(center_x - pull), 0, WORLD_WIDTH - 1) / WIRE_COLUMN;
        uint32 last = (uint32)clamp_int32((int32)(center_x + pull), 0, WORLD_WIDTH - 1) / WIRE_COLUMN, i;
        for (; at <= last; at++)
            for (i = columns->first[at]; i; i = columns->next[i])
            {
                float dx = w->guests[i].m.x + PLAYER_WIDTH * 0.5f - center_x, dy = w->guests[i].m.y + PLAYER_HEIGHT * 0.5f - center_y;
                float d = dx * dx + dy * dy;
                if (d < best || (d == best && dx < to_x)) { best = d; to_x = dx; to_y = dy; }
            }
    }
    if (best < 0.81f) { b->bits |= BODY_SPENT; return; }
    if (best < pull * pull)
    {
        float distance = sqrtf(best);
        b->x += to_x / distance * 16.0f * WIRE_DT;
        b->y += to_y / distance * 16.0f * WIRE_DT;
        return;
    }
    if (b->bits & BODY_RESTING)
    {
        /* Lying on rock: nothing to do until somebody digs it away. */
        if (tiles_box_overlaps((const uint8 (*)[WORLD_WIDTH])w->tiles, b->x, b->y + 0.01f, PICKUP_SIZE, PICKUP_SIZE)) return;
    }
    b->vy = fminf(b->vy + gravity * 0.7f * WIRE_DT, 30.0f);
    hits = tiles_box_move((const uint8 (*)[WORLD_WIDTH])w->tiles, &b->x, &b->y, PICKUP_SIZE, PICKUP_SIZE, b->vx * WIRE_DT, b->vy * WIRE_DT);
    if (hits & MOVE_HIT_X) b->vx = 0.0f;
    if (hits & (MOVE_HIT_FLOOR | MOVE_HIT_CEILING)) { b->vy = 0.0f; b->vx *= 0.6f; }
    b->bits = b->vy == 0.0f ? BODY_RESTING : 0u;
}

/* bolts_update, except for what it hits other than rock. */
static void wire_bolt_tick(const WireState *w, WireBody *b)
{
    int32 steps = 1 + (int32)(WIRE_DT * sqrtf(b->vx * b->vx + b->vy * b->vy) * 4.0f), i;
    b->age -= WIRE_DT;
    if (b->age <= 0) { b->bits |= BODY_SPENT; return; }
    for (i = 0; i < steps; i++)
    {
        b->x += b->vx * (WIRE_DT / (float)steps);
        b->y += b->vy * (WIRE_DT / (float)steps);
        if (tiles_solid((const uint8 (*)[WORLD_WIDTH])w->tiles, (int32)floorf(b->x), (int32)floorf(b->y))) { b->bits |= BODY_SPENT; return; }
    }
}

/* Enemies think for themselves on the server; this only carries them along. */
static void wire_enemy_tick(WireBody *b, float gravity)
{
    b->age += WIRE_DT;
    if (b->age > 1000.0f) b->age = 0.0f;
    if ((b->bits & BODY_RESTING) || b->kind == EK_WISP || b->kind == EK_WARDEN) b->hop -= WIRE_DT;
    if (b->kind == EK_SLIME && !(b->bits & BODY_RESTING)) b->vy += gravity * 0.8f * WIRE_DT;
    b->x += b->vx * WIRE_DT;
    b->y += b->vy * WIRE_DT;
}

static void wire_bodies_tick(WireState *w)
{
    static WireColumns columns;
    float gravity = wire_bits_float(w->globals[WG_GRAVITY]);
    uint32 i;
    for (i = 0; i < w->body_count[2]; i++)
        if (!(w->bodies[WIRE_BODY_FIRST[2] + i].bits & BODY_SPENT)) wire_bolt_tick(w, &w->bodies[WIRE_BODY_FIRST[2] + i]);
    for (i = 0; i < w->body_count[0]; i++) wire_enemy_tick(&w->bodies[i], gravity);
    if (!w->body_count[1]) return;
    wire_columns_fill(&columns, w);
    for (i = 0; i < w->body_count[1]; i++)
        if (!(w->bodies[WIRE_BODY_FIRST[1] + i].bits & BODY_SPENT)) wire_pickup_tick(w, &columns, &w->bodies[WIRE_BODY_FIRST[1] + i], gravity);
}

static int wire_body_valid(const WireBody *b, uint32 class)
{
    return b->kind < WIRE_BODY_KINDS[class] && b->bits < 8u && fabsf(b->x) < 2000.0f && fabsf(b->y) < 2000.0f &&
           fabsf(b->vx) < 1000.0f && fabsf(b->vy) < 1000.0f && fabsf(b->hop) < 1000.0f && b->age > -1.0f && b->age < 1100.0f;
}

static int wire_body_same(const WireBody *b, const WireBody *t, uint32 class)
{
    static const float tolerance[3] = { 1.0f/32, 1.0f/16, 1.0f/4 };
    if (t->kind != b->kind || t->health != b->health || (class == 0u && t->bits != b->bits)) return 0;
    if (fabsf(t->x - b->x) > tolerance[class] || fabsf(t->y - b->y) > tolerance[class]) return 0;
    if (class == 0u && (t->kind == EK_WISP || t->kind == EK_WARDEN) && fabsf(t->hop - b->hop) > 0.06f) return 0;
    return class != 2u || (fabsf(t->vx - b->vx) < 1.0f && fabsf(t->vy - b->vy) < 1.0f);
}

/* Pair the bodies everyone knows with the true ones. The order is ours, so the
   server filling a gap in its arrays costs nothing here. Two arrows can share a
   place but hardly also a birthday. */
#define WIRE_NOBODY 0xFFFFu
static void wire_bodies_match(uint32 class, const WireBody *known, uint32 had, const WireBody *now, uint32 count, uint16 *match, uint8 *taken)
{
    uint32 i, j, pass;
    memset(taken, 0, count);
    for (i = 0; i < had; i++) match[i] = WIRE_NOBODY;
    /* A pickup sent again after a hitch lost its birthday. It takes what the others leave. */
    for (pass = 0; pass < (class == 1u ? 2u : 1u); pass++) for (i = 0; i < had; i++)
    {
        float best = 3.0f;
        if (match[i] != WIRE_NOBODY || (pass && (known[i].bits & BODY_SPENT))) continue;
        for (j = 0; j < count && best > 1.0f/64; j++)
        {
            float d = fabsf(known[i].x - now[j].x) + fabsf(known[i].y - now[j].y);
            if (class != 0u && !pass && fabsf(known[i].age - now[j].age) >= 0.01f) continue;
            if (d < best && !taken[j] && known[i].kind == now[j].kind) { best = d; match[i] = (uint16)j; }
        }
        if (match[i] != WIRE_NOBODY) taken[match[i]] = 1;
    }
}

/* Unit vector from 1024 steps, with nothing but exact arithmetic. */
static void wire_direction(uint32 step, float *x, float *y)
{
    float a = (float)((int32)((step + 128u) & 255u) - 128) * (WIRE_TURN / 1024.0f), a2 = a * a;
    float s = a * (1.0f - a2 * (1.0f/6 - a2 * (1.0f/120 - a2 * (1.0f/5040))));
    float k = 1.0f - a2 * (0.5f - a2 * (1.0f/24 - a2 * (1.0f/720)));
    switch (((step + 128u) >> 8) & 3u)
    {
        case 0:  *x = k;  *y = s;  break;
        case 1:  *x = -s; *y = k;  break;
        case 2:  *x = -k; *y = -s; break;
        default: *x = s;  *y = -k; break;
    }
}

/* What a dig or a shot in this snapshot explains about a new body. */
typedef struct {
    const uint32 (*edits)[WIRE_EDITS_MAX];
    const uint8 (*before)[WIRE_EDITS_MAX];
    const uint32 *count;
} WireDigs;

static uint32 wire_bits_for(uint32 count) { return count > 1u ? 32u - (uint32)__builtin_clz(count - 1u) : 0u; }

/* An arrow starts at its archer: who, which way, how many ticks ago. */
static int wire_shot(WireState *w, WireCoder *c, WireBody *b, const WireBody *t)
{
    WireModels *m = &w->models;
    uint32 owner = 0, step = 0, ticks = 0, i, kind = 0;
    float x, y, speed;
    int32 r[2] = {0};
    if (t && t->kind != HOSTILE)
    {
        float best = 1.0f;
        ticks = wire_age_ticks(t, 2u);
        for (i = 1; i < w->end; i++)
            if (w->guests[i].id)
            {
                float d = fabsf(w->guests[i].m.x + 0.4f + t->vx * WIRE_DT * (float)ticks - t->x) +
                          fabsf(w->guests[i].m.y + 0.9f + t->vy * WIRE_DT * (float)ticks - t->y);
                if (d < best) { best = d; owner = i; }
            }
        step = (uint32)wire_round(atan2f(t->vy, t->vx) * (1024.0f / WIRE_TURN)) & 1023u;
        kind = t->kind == PRISM;
        speed = kind ? 20.0f : 32.0f;
        wire_direction(step, &x, &y);
        if (fabsf(x * speed - t->vx) + fabsf(y * speed - t->vy) > 0.5f) owner = 0;     /* already turned */
    }
    if (!wire_bit(c, &m->shot_known, owner != 0)) return 0;
    owner = wire_raw(c, owner, wire_bits_for(w->end));
    if (!owner || owner >= w->end || !w->guests[owner].id) { c->error = 1; return 0; }
    kind = wire_bit(c, &m->shot_prism, kind);
    step = wire_raw(c, step, 10u);
    ticks = wire_symbol(c, m->shot_ticks, ticks, 2u);
    wire_direction(step, &x, &y);
    speed = kind ? 20.0f : 32.0f;
    b->kind = kind ? PRISM : BOW;
    b->vx = x * speed;
    b->vy = y * speed;
    b->age = wire_age_after(2u, b->kind, ticks);
    b->x = w->guests[owner].m.x + 0.4f + b->vx * (float)ticks * WIRE_DT;
    b->y = w->guests[owner].m.y + 0.9f + b->vy * (float)ticks * WIRE_DT;
    if (t) { r[0] = wire_round((t->x - b->x) * 16.0f); r[1] = wire_round((t->y - b->y) * 16.0f); }
    for (i = 0; i < 2u; i++) r[i] = wire_int(c, &m->shot_move, &m->shot_sign[i], r[i]);
    b->x += (float)r[0] * (1.0f/16);
    b->y += (float)r[1] * (1.0f/16);
    return 1;
}

/* Loot pops out of the tile it was. */
static int wire_drop(WireState *w, WireCoder *c, WireBody *b, const WireBody *t, const WireDigs *digs)
{
    WireModels *m = &w->models;
    uint32 total = digs->count[0] + digs->count[1] + digs->count[2], at = 0, ticks = 0, tick, i, tile;
    float pull = wire_bits_float(w->globals[WG_GRAVITY]) * 0.7f * WIRE_DT, fallen;
    int32 r[4] = {0};
    int known = 0;
    if (t)
    {
        uint32 n = 0;
        ticks = wire_age_ticks(t, 1u);
        for (tick = 0; tick < WIRE_TICKS && !known; tick++)
            for (i = 0; i < digs->count[tick] && !known; i++, n++)
            {
                tile = digs->edits[tick][i] >> WIRE_KIND_BITS;
                if (tick + ticks != WIRE_TICKS || TILE_INFO[digs->before[tick][i]].drop != t->kind) continue;
                if (fabsf((float)(tile % WORLD_WIDTH) + 0.3f - t->x) + fabsf((float)(tile / WORLD_WIDTH) + 0.3f - t->y) > 1.0f) continue;
                known = 1;
                at = n;
            }
    }
    if (!wire_bit(c, &m->drop_known, known)) return 0;
    at = wire_raw(c, at, wire_bits_for(total));
    if (at >= total) { c->error = 1; return 0; }
    for (tick = 0; at >= digs->count[tick]; tick++) at -= digs->count[tick];
    tile = digs->edits[tick][at] >> WIRE_KIND_BITS;
    ticks = WIRE_TICKS - tick;
    fallen = pull * (float)(ticks * (ticks + 1u) / 2u) * WIRE_DT;       /* since it left at -5 */
    b->kind = TILE_INFO[digs->before[tick][at]].drop;
    if (b->kind >= ITEM_COUNT) { c->error = 1; return 0; }
    b->age = wire_age_after(1u, 0, ticks);
    if (t) { r[0] = wire_round(t->vx * 32.0f); r[1] = wire_round((t->vy - pull * (float)ticks + 5.0f) * 32.0f); }
    r[0] = wire_int(c, &m->drop_speed[0], &m->drop_sign[0], r[0]);
    r[1] = wire_int(c, &m->drop_speed[1], &m->drop_sign[1], r[1]);
    b->vx = (float)r[0] * (1.0f/32);
    b->vy = (float)r[1] * (1.0f/32) - 5.0f;
    b->x = (float)(tile % WORLD_WIDTH) + 0.5f - PICKUP_SIZE * 0.5f + b->vx * b->age;
    b->y = (float)(tile / WORLD_WIDTH) + 0.5f - PICKUP_SIZE * 0.5f + b->vy * b->age + fallen;
    b->vy += pull * (float)ticks;
    if (t) { r[2] = wire_round((t->x - b->x) * 64.0f); r[3] = wire_round((t->y - b->y) * 64.0f); }
    r[2] = wire_int(c, &m->drop_move, &m->drop_sign[2], r[2]);
    r[3] = wire_int(c, &m->drop_move, &m->drop_sign[3], r[3]);
    b->x += (float)r[2] * (1.0f/64);
    b->y += (float)r[3] * (1.0f/64);
    return 1;
}

static void wire_body_correct(WireState *w, WireCoder *c, WireBody *b, const WireBody *t, uint32 class)
{
    WireModels *m = &w->models;
    static const float step[3] = { 4.0f, 32.0f, 4.0f };            /* velocity, per tile per second */
    int32 r[5] = {0}, k, turn = 0;
    if (wire_bit(c, &m->body_meta[class], t && (t->kind != b->kind || t->bits != (b->bits & 3u) || t->health != b->health)))
    {
        b->kind = (uint8)wire_symbol(c, m->body_kind[class], t ? t->kind : 0u, 5u);
        b->bits = (uint8)wire_symbol(c, m->body_bits[class], t ? t->bits : 0u, 2u);
        b->health = (int16)(b->health + wire_int(c, &m->body_health[class], &m->body_sign[class][0], t ? t->health - b->health : 0));
    }
    b->bits &= 3u;
    if (t)
    {
        r[0] = wire_round((t->x - b->x) * 64.0f);
        r[1] = wire_round((t->y - b->y) * 64.0f);
        r[2] = wire_round((t->vx - b->vx) * step[class]);
        r[3] = wire_round((t->vy - b->vy) * step[class]);
        r[4] = wire_round((t->hop - b->hop) * 50.0f);
    }
    for (k = 0; k < 4; k++) r[k] = wire_int(c, &m->body_move[class][k], &m->body_sign[class][1 + k], r[k]);
    b->x += (float)r[0] * (1.0f/64);
    b->y += (float)r[1] * (1.0f/64);
    b->vx += (float)r[2] / step[class];
    b->vy += (float)r[3] / step[class];
    if (class != 0u) return;
    b->hop += 0.02f * (float)wire_int(c, &m->body_time[0], &m->body_sign[class][5], r[4]);
    if (t) turn = wire_round((fmodf(t->age, WIRE_TURN) - fmodf(b->age, WIRE_TURN)) * (256.0f / WIRE_TURN)) & 255;
    if (turn < 24 || turn > 231) turn = 0;
    b->age += (float)(wire_uint(c, &m->body_time[1], (uint32)turn) & 255u) * (WIRE_TURN / 256.0f);
}

static void wire_bodies(WireState *w, WireCoder *c, const WireTruth *truth, uint32 class, const WireDigs *digs)
{
    static WireBody now[PICKUP_MAX];
    WireModels *m = &w->models;
    WireBody *bodies = &w->bodies[WIRE_BODY_FIRST[class]];
    uint8 *quiet = &w->body_quiet[WIRE_BODY_FIRST[class]], taken[PICKUP_MAX];
    uint16 match[PICKUP_MAX];
    uint32 count = 0, i, kept = w->body_count[class], fresh = 0, next = 0;
    if (truth)
    {
        count = class == 0u ? truth->frame->enemy_count : class == 1u ? truth->frame->pickup_count : truth->frame->bolt_count;
        for (i = 0; i < count; i++) wire_body_pack(&now[i], class, truth->frame, i);
        wire_bodies_match(class, bodies, kept, now, count, match, taken);
        for (i = 0; i < count; i++) fresh += !taken[i];
    }
    /* From the last, so that whatever fills a gap has been dealt with. */
    for (i = kept; i-- > 0;)
    {
        WireBody *b = &bodies[i];
        const WireBody *t = truth && match[i] != WIRE_NOBODY ? &now[match[i]] : NULL;
        uint32 spent = b->bits & BODY_SPENT, off = truth && (spent ? t != NULL : !t || !wire_body_same(b, t, class));
        off = wire_bit(c, &m->body_off[class][spent ? 2u : quiet[i]], off);
        if (off ? !spent && wire_bit(c, &m->body_gone[class], t == NULL) : spent)
        {
            kept--;
            bodies[i] = bodies[kept];
            quiet[i] = quiet[kept];
            continue;
        }
        quiet[i] = !off;
        if (off) wire_body_correct(w, c, b, t, class);
        if (c->decoding && !wire_body_valid(b, class)) { c->error = 1; return; }
    }
    fresh = wire_uint(c, &m->body_fresh[class], fresh);
    if (fresh > WIRE_BODY_MAX[class] - kept) { c->error = 1; return; }
    for (i = 0; i < fresh; i++)
    {
        WireBody *b = &bodies[kept + i];
        const WireBody *t = NULL;
        if (truth) { while (taken[next]) next++; t = &now[next++]; }
        memset(b, 0, sizeof *b);
        quiet[kept + i] = 0;
        if (!(class == 2u && wire_shot(w, c, b, t)) && !(class == 1u && wire_drop(w, c, b, t, digs)))
        {
            /* It can be anywhere: whole pixels of a 1024 x 512 tile area. */
            b->x = (float)wire_raw(c, t ? (uint32)clamp_int32(wire_round((t->x + 2.0f) * 64.0f), 0, 65535) : 0u, 16u) * (1.0f/64) - 2.0f;
            b->y = (float)wire_raw(c, t ? (uint32)clamp_int32(wire_round((t->y + 64.0f) * 64.0f), 0, 32767) : 0u, 15u) * (1.0f/64) - 64.0f;
            wire_body_correct(w, c, b, t, class);
            if (class != 0u) b->age = wire_age_after(class, b->kind, wire_symbol(c, m->body_ticks[class - 1u], t ? wire_age_ticks(t, class) : 0u, 2u));
        }
        if (class == 1u) b->bits = b->vy == 0.0f ? BODY_RESTING : 0u;
        if (c->error || !wire_body_valid(b, class)) { c->error = 1; return; }
    }
    w->body_count[class] = kept + fresh;
}

/* Buttons of one miner during the three ticks. Returns whether any changed. */
static uint32 wire_buttons(WireState *w, WireCoder *c, WireGuest *g, const WireTruth *truth, uint32 slot,
                           MotionInput out[WIRE_TICKS][DELVE_PLAYERS])
{
    WireModels *m = &w->models;
    uint32 t, any = 0, seen = 0;
    uint32 context = (uint32)(g->move != 0) | (uint32)(!g->m.on_ground) << 1 | (uint32)(g->swing != 0) << 2;
    int32 move[WIRE_TICKS] = {0}, last_move = g->move;
    uint8 held[WIRE_TICKS] = {0}, last_held = g->held, jump[WIRE_TICKS] = {0}, dashed[WIRE_TICKS] = {0}, changed[WIRE_TICKS] = {0};
    if (truth)
    {
        int jumped = 0;
        for (t = 0; t < WIRE_TICKS; t++)
        {
            const MotionInput *in = &truth->input[t][slot];
            move[t] = wire_round(in->move_x * 255.0f);
            jump[t] = in->jump_pressed;
            dashed[t] = in->dash;
            jumped |= jump[t];
            /* Holding jump only matters while rising, or about to. */
            held[t] = (g->m.vy < 0.0f || g->m.jump_buffer_timer > 0 || jumped) ? in->jump_held : last_held;
            changed[t] = move[t] != last_move || held[t] != last_held || jump[t] || dashed[t];
            any |= changed[t];
            last_move = move[t];
            last_held = held[t];
        }
        last_move = g->move;
        last_held = g->held;
    }
    any = wire_bit(c, &m->buttons[context], any);
    for (t = 0; t < WIRE_TICKS; t++)
    {
        MotionInput *in = &out[t][slot];
        if (!any) changed[t] = 0;
        else if (t < WIRE_TICKS - 1u || seen) changed[t] = (uint8)wire_bit(c, &m->tick[t + (seen && t)], changed[t]);
        else changed[t] = 1;                                 /* it has to be the last one */
        seen |= changed[t];
        if (changed[t])
        {
            int32 side = (last_move > 0) - (last_move < 0) + 1;
            jump[t] = (uint8)wire_bit(c, &m->jump[!g->m.on_ground], jump[t]);
            held[t] = (uint8)wire_bit(c, &m->held[jump[t] * 2u + last_held], held[t]);
            dashed[t] = (uint8)wire_bit(c, &m->dash, dashed[t]);
            if (!wire_bit(c, &m->move_same[jump[t]], move[t] != last_move)) move[t] = last_move;
            else if (last_move && !wire_bit(c, &m->move_zero[side], move[t] != 0)) move[t] = 0;
            else
            {
                uint32 left = wire_bit(c, &m->move_sign[side], move[t] < 0), size = 255u;
                if (wire_bit(c, &m->move_full, wire_abs(move[t]) != 255))
                    size = wire_uint(c, &m->move_size, (uint32)wire_abs(move[t]));
                if (size > 255u) { c->error = 1; size = 0; }
                move[t] = left ? -(int32)size : (int32)size;
            }
        }
        else
        {
            move[t] = last_move;
            held[t] = last_held;
            jump[t] = dashed[t] = 0;
        }
        last_move = move[t];
        last_held = held[t];
        in->move_x = (float)move[t] / 255.0f;
        in->jump_pressed = jump[t];
        in->jump_held = held[t];
        in->dash = dashed[t];
        in->reserved = 0;
    }
    g->move = (int16)last_move;
    g->held = last_held;
    return any;
}

static int wire_guest_valid(const WireGuest *g)
{
    return g->m.x >= -1 && g->m.x <= WORLD_WIDTH && g->m.y >= -21 && g->m.y <= WORLD_HEIGHT &&
           fabsf(g->m.vx) < 1000 && fabsf(g->m.vy) < 1000 && fabsf(g->m.dash_time) < 1 && g->m.dash_cooldown < 10 &&
           g->m.walk_phase >= 0 && fabsf(g->squash) < 2 && wire_abs(g->move) <= 255 &&
           fabsf(g->m.coyote_timer) < 10 && fabsf(g->m.jump_buffer_timer) < 10 && g->m.dash_cooldown > -10 && g->m.walk_phase < 1e9f &&
           g->m.on_ground < 2u && g->m.facing_left < 2u && g->m.jumped < 2u && g->held < 2u && g->swing < 4u && g->swing_tick < 32u && g->angle < 32u && g->lock < 3u;
}

/* The limits of frame_valid. Nothing may move so fast that a tick takes forever. */
static int wire_rules_valid(const WireState *w)
{
    float move = wire_bits_float(w->globals[WG_MOVE_SPEED]), jump = wire_bits_float(w->globals[WG_JUMP_SPEED]);
    float gravity = wire_bits_float(w->globals[WG_GRAVITY]);
    return move >= 0 && move <= 500 && jump >= 0 && jump <= 500 && gravity >= 1 && gravity <= 10000;
}

/* Put a miner back on track after something its buttons do not explain. */
static void wire_fix(WireState *w, WireCoder *c, WireGuest *g, const Guest *truth)
{
    WireModels *m = &w->models;
    int32 r[4] = {0}, k;
    uint32 ground = 0, jumped = 0, dashing = 0;
    if (truth)
    {
        r[0] = wire_round((truth->body.x - g->m.x) * 64.0f);
        r[1] = wire_round((truth->body.y - g->m.y) * 64.0f);
        r[2] = wire_round((truth->body.vx - g->m.vx) * 8.0f);
        r[3] = wire_round((truth->body.vy - g->m.vy) * 8.0f);
        ground = truth->body.on_ground != 0;
        jumped = truth->jumped != 0;
        dashing = truth->dash_time > 0;
    }
    for (k = 0; k < 4; k++) r[k] = wire_int(c, &m->fix_size[k], &m->fix_sign[k], r[k]);
    g->m.x += (float)r[0] * (1.0f / 64.0f);
    g->m.y += (float)r[1] * (1.0f / 64.0f);
    g->m.vx += (float)r[2] * 0.125f;
    g->m.vy += (float)r[3] * 0.125f;
    g->m.on_ground = (uint8)wire_bit(c, &m->fix_flag[0][g->m.on_ground], ground);
    g->m.jumped = (uint8)wire_bit(c, &m->fix_flag[1][g->m.jumped], jumped);
    dashing = wire_bit(c, &m->fix_flag[2][g->m.dash_time > 0], dashing);
    if (!dashing) g->m.dash_time = 0;
    else if (g->m.dash_time <= 0) g->m.dash_time = 0.065f;
    g->m.coyote_timer = g->m.on_ground ? 0.1f : 0.0f;
    g->m.jump_buffer_timer = 0;
    if (c->decoding && !wire_guest_valid(g)) c->error = 1;
}

static float wire_swing_timer(const WireGuest *g)
{
    return fmaxf(0.0f, WIRE_SWING_SECONDS[g->swing] - (float)g->swing_tick * WIRE_DT);
}

/* Which swing this is, and since when. Each kind starts from its own length,
   so the fraction of a tick tells them apart. */
static uint32 wire_swing_kind(float timer, uint32 *ticks)
{
    uint32 k, kind = SWING_NONE;
    float best = 1000;
    *ticks = 0;
    if (timer <= 0) return SWING_NONE;
    for (k = SWING_DIG; k <= SWING_PLACE; k++)
    {
        float n = (WIRE_SWING_SECONDS[k] - timer) * 60.0f, miss = fabsf(n - floorf(n + 0.5f));
        if (n > -0.5f && miss < best - 0.01f) { best = miss; kind = k; *ticks = (uint32)wire_round(n); }
    }
    return kind;
}

/* A swing or a turn of the head that movement does not explain. */
static void wire_pose(WireState *w, WireCoder *c, WireGuest *g, const Guest *truth)
{
    WireModels *m = &w->models;
    uint32 left = 0, kind = 0, ticks = 0, angle = 0;
    if (truth)
    {
        left = truth->body.facing_left != 0;
        kind = wire_swing_kind(truth->body.swing_timer, &ticks);
        angle = kind ? wire_angle(truth->body.swing_angle) : 0u;
    }
    left = wire_bit(c, &m->pose_left[g->m.facing_left], left);
    g->m.facing_left = (uint8)left;
    g->lock = (uint8)(g->move && left != (uint32)(g->move < 0) ? 1u + left : 0u);
    g->swing = (uint8)wire_symbol(c, m->pose_kind[g->swing], kind, 2u);
    g->swing_tick = 0;
    if (!g->swing) return;
    g->swing_tick = (uint8)wire_symbol(c, m->pose_tick, ticks & 31u, 5u);
    g->angle = (uint8)((g->angle + wire_symbol(c, m->pose_angle, (angle - g->angle) & 31u, 5u)) & 31u);
}

static int wire_moved(const WireGuest *g, const Guest *t)
{
    return fabsf(t->body.x - g->m.x) > 1.0f/32 || fabsf(t->body.y - g->m.y) > 1.0f/32;
}

/* Between two tiles a digger's arm rests for a moment. Let it swing on rather
   than announce a stop and a start; late counts how long that has lasted. */
static int wire_posed(const WireGuest *g, const Guest *t, uint8 *late)
{
    uint32 off, ticks, kind = wire_swing_kind(t->body.swing_timer, &ticks);
    if ((t->body.facing_left != 0) != g->m.facing_left) return 1;
    if (g->swing == SWING_DIG && kind == SWING_NONE) return ++*late > 5u;
    *late = 0;
    if (g->swing != SWING_DIG || kind != SWING_DIG)
        if (fabsf(t->body.swing_timer - wire_swing_timer(g)) > 0.03f) return 1;
    off = (uint32)(wire_angle(t->body.swing_angle) - g->angle) & 31u;
    return t->body.swing_timer > 0.03f && off > 1u && off < 31u;
}

/* Encode (truth given) or decode one snapshot, and step the shared state. */
static int wire_snapshot(WireState *w, WireCoder *c, WireTruth *truth)
{
    static MotionInput input[WIRE_TICKS][DELVE_PLAYERS];
    static uint32 edits[WIRE_TICKS][WIRE_EDITS_MAX];
    static uint8 replaced[WIRE_TICKS][WIRE_EDITS_MAX];
    static uint8 pressed[DELVE_PLAYERS], fresh[DELVE_PLAYERS];
    WireModels *m = &w->models;
    uint32 globals[WIRE_GLOBALS], edit_count[WIRE_TICKS], i, t, end = w->end, check = 2166136261u;
    WireDigs digs = { (const uint32 (*)[WIRE_EDITS_MAX])edits, (const uint8 (*)[WIRE_EDITS_MAX])replaced, edit_count };
    MotionRules rules;

    /* shared progress */
    if (truth) wire_globals_pack(globals, truth->frame);
    if (wire_bit(c, &m->global_any, truth && memcmp(globals, w->globals, sizeof globals) != 0))
        for (i = 0; i < WIRE_GLOBALS; i++)
            if (wire_bit(c, &m->global_one[i], truth && globals[i] != w->globals[i]))
                w->globals[i] += (uint32)wire_int(c, &m->global_size, &m->global_sign, truth ? (int32)(globals[i] - w->globals[i]) : 0);
    if (c->decoding && !wire_rules_valid(w)) { c->error = 1; return 0; }
    rules.move_speed = wire_bits_float(w->globals[WG_MOVE_SPEED]);
    rules.jump_speed = wire_bits_float(w->globals[WG_JUMP_SPEED]);
    rules.gravity = wire_bits_float(w->globals[WG_GRAVITY]);
    rules.wings = (w->globals[WG_GEAR] & GEAR(WINGS)) != 0;

    /* who is here, and their buttons */
    if (truth)
        for (i = end; i < DELVE_PLAYERS; i++) if (truth->frame->guests[i].id) end = i + 1u;
    if (wire_bit(c, &m->end_any, end != w->end))
    {
        end = wire_uint(c, &m->slot_id, end);
        if (end > DELVE_PLAYERS || end < w->end) { c->error = 1; return 0; }
        w->end = end;
    }
    for (i = 0; i < w->end; i++)
    {
        WireGuest *g = &w->guests[i];
        uint32 true_id = truth ? truth->frame->guests[i].id : 0u, id = true_id ? true_id % 255u + 1u : 0u;
        fresh[i] = pressed[i] = 0;
        if (wire_bit(c, g->id ? &m->identity : &m->arrive, truth && id != g->id))
        {
            id = wire_uint(c, &m->slot_id, id);
            if (id > 255u) { c->error = 1; return 0; }
            memset(g, 0, sizeof *g);
            g->id = (uint8)id;
            if (id)
            {
                /* Newcomers stand on the ledge; the fix below says where. */
                fresh[i] = 1;
                g->m.x = (float)(WORLD_WIDTH / 2);
                g->m.y = (float)w->surface_y[WORLD_WIDTH / 2] - PLAYER_HEIGHT;
                g->held = 1;
            }
        }
        if (g->id && !fresh[i]) WIRE_ACCOUNT(WIRE_SPENT_BUTTONS, pressed[i] = (uint8)wire_buttons(w, c, g, truth, i, input));
    }

    /* what was dug or placed, tick by tick */
#if defined(WIRE_STATS)
    wire_spent[WIRE_SPENT_EDITS] -= c->bits;
#endif
    for (t = 0; t < WIRE_TICKS; t++)
    {
        uint32 at = 0, n = wire_uint(c, &m->edit_count, truth ? truth->edit_count[t] : 0u);
        if (n > WIRE_EDITS_MAX || c->error) { c->error = 1; return 0; }
        edit_count[t] = n;
        for (i = 0; i < n; i++)
        {
            uint32 edit = truth ? truth->edits[t][i] : 0u, before;
            at += wire_uint(c, &m->edit_gap, (edit >> WIRE_KIND_BITS) - at);
            if (at >= WORLD_WIDTH * WORLD_HEIGHT) { c->error = 1; return 0; }
            before = w->tiles[at / WORLD_WIDTH][at % WORLD_WIDTH];
            edit = wire_symbol(c, m->edit_kind[before == TK_AIR ? 0 : before == TK_CACHE ? 1 : 2], edit & WIRE_KIND_MASK, WIRE_KIND_BITS);
            if (edit >= TK_COUNT) { c->error = 1; return 0; }
            edits[t][i] = at << WIRE_KIND_BITS | edit;
            replaced[t][i] = (uint8)before;
            check = (check ^ edits[t][i]) * 16777619u;
        }
    }

#if defined(WIRE_STATS)
    wire_spent[WIRE_SPENT_EDITS] += c->bits;
#endif

    /* everyone moves, on every machine alike */
    for (t = 0; t < WIRE_TICKS; t++)
    {
        w->run_time += WIRE_DT;
        for (i = 0; i < w->end; i++)
        {
            WireGuest *g = &w->guests[i];
            const MotionInput *in = &input[t][i];
            uint32 events;
            float fall;
            if (!g->id || fresh[i]) continue;
            if (in->dash)
            {
                g->m.dash_cooldown = 0;                    /* the server has already allowed it */
                motion_dash(&g->m, (float)((in->move_x > 0) - (in->move_x < 0)));
            }
            events = motion_step((const uint8 (*)[WORLD_WIDTH])w->tiles, &g->m, &rules, *in, WIRE_DT, &fall);
            if (events & MOTION_JUMPED) g->squash = -0.22f;
            if ((events & MOVE_HIT_FLOOR) && fall > 8.0f) g->squash = mrui_clampf(fall * (1.0f / 90.0f), 0.1f, 0.35f);
            g->squash *= 0.8187308f;                       /* exp(-12 / 60) */
            if (g->swing && ++g->swing_tick >= WIRE_SWING_TICKS[g->swing])
            {
                g->swing_tick = 0;
                if (g->swing == SWING_PLACE) g->swing = SWING_NONE;
            }
            if (g->lock) g->m.facing_left = g->lock == 2u;
        }
        for (i = 0; i < edit_count[t]; i++)
        {
            uint32 at = edits[t][i] >> WIRE_KIND_BITS;
            w->tiles[at / WORLD_WIDTH][at % WORLD_WIDTH] = (uint8)(edits[t][i] & WIRE_KIND_MASK);
        }
        w->dug += edit_count[t];
        wire_bodies_tick(w);
    }

    /* what the buttons did not explain */
    for (i = 0; i < w->end; i++)
    {
        WireGuest *g = &w->guests[i];
        const Guest *want = truth ? &truth->frame->guests[i] : NULL;
        uint32 fix = 0, context = pressed[i] | (uint32)(g->swing != 0) << 1 | (uint32)(!g->m.on_ground) << 2;
        if (!g->id) continue;
        if (want)
        {
            /* Landing a tick apart is normal; still disagreeing next time is not. */
            uint8 doubt = (want->body.on_ground != 0) != g->m.on_ground;
            fix = wire_moved(g, want) || (doubt && truth->doubt[i]);
            truth->doubt[i] = (uint8)(doubt && !fix);
        }
        WIRE_ACCOUNT(WIRE_SPENT_FIXES,
            if (fresh[i] || wire_bit(c, &m->fix[context], fix)) { wire_fix(w, c, g, want); WIRE_COUNT(wire_fixes); });
        WIRE_ACCOUNT(WIRE_SPENT_POSES,
            if (wire_bit(c, &m->pose[g->swing | (uint32)(g->lock != 0) << 2], want && wire_posed(g, want, &truth->late[i])))
            {
                wire_pose(w, c, g, want);
                if (truth) truth->late[i] = 0;
                WIRE_COUNT(wire_poses);
            });
        check = (check ^ wire_float_bits(g->m.x)) * 16777619u;
        check = (check ^ wire_float_bits(g->m.y)) * 16777619u;
    }
    for (i = 0; i < 3u && !c->error; i++) WIRE_ACCOUNT(WIRE_SPENT_BODIES + i, wire_bodies(w, c, truth, i, &digs));

    /* Two bytes that catch any disagreement before a player could see it. */
    check = (check ^ check >> 16) & 65535u;
    if (wire_raw(c, check, 16u) != check) c->error = 1;
    w->tick += WIRE_TICKS;
    return !c->error;
}

/* ---- the whole state, for a newcomer ---- */

/* Rock is mostly like the tile above or to the left. The server caches the
   encoded world and follows it with the edits made since. */
typedef struct { WireModel up[32][8], left[32][2], kind[32][32]; } WireRock;

static void wire_rock(WireCoder *c, uint8 (*tiles)[WORLD_WIDTH], WireRock *r)
{
    int32 x, y;
    wire_models_reset(r, sizeof *r);
    for (y = 0; y < WORLD_HEIGHT && !c->error; y++)
        for (x = 0; x < WORLD_WIDTH; x++)
        {
            uint32 up = y ? tiles[y-1][x] : 0u, left = x ? tiles[y][x-1] : up;
            uint32 corner = x && y ? tiles[y-1][x-1] : up, ahead = y && x + 1 < WORLD_WIDTH ? tiles[y-1][x+1] : up;
            uint32 context = (uint32)(left == corner) | (uint32)(left == up) << 1 | (uint32)(ahead == up) << 2;
            uint32 v = tiles[y][x];
            if (!wire_bit(c, &r->up[up][context], v != up)) v = up;
            else if (left != up && !wire_bit(c, &r->left[up][left == corner], v != left)) v = left;
            else v = wire_symbol(c, r->kind[up], v, WIRE_KIND_BITS);
            if (v >= TK_COUNT) { c->error = 1; return; }
            tiles[y][x] = (uint8)v;
        }
}

typedef struct { WireModel head[4][256], guest[52][256], body[3][28][256], model[4][256], flag[4]; WireNumber surface; WireModel surface_sign; } WireKeyModels;

static void wire_bytes(WireCoder *c, WireModel models[][256], uint32 columns, void *data, uint32 size)
{
    uint8 *p = (uint8 *)data;
    uint32 i;
    for (i = 0; i < size; i++) p[i] = (uint8)wire_symbol(c, models[i % columns], p[i], 8u);
}

/* Everything except the rock. */
static int wire_key_state(WireState *w, WireCoder *c, WireKeyModels *models)
{
    uint32 i, class;
    wire_models_reset(models, sizeof *models);
    wire_bytes(c, models->head, 4u, w, offsetof(WireState, surface_y));
    for (class = 0; class < 3u; class++) if (w->body_count[class] > WIRE_BODY_MAX[class]) c->error = 1;
    if (w->end > DELVE_PLAYERS || !(w->run_time >= 0) || (c->decoding && !wire_rules_valid(w)) || c->error) { c->error = 1; return 0; }
    for (i = 0; i < WORLD_WIDTH; i++)
    {
        int32 before = i ? w->surface_y[i-1] : 0;
        w->surface_y[i] = before + wire_int(c, &models->surface, &models->surface_sign, w->surface_y[i] - before);
        if (w->surface_y[i] < 0 || w->surface_y[i] >= WORLD_HEIGHT) { c->error = 1; return 0; }
    }
    if (c->decoding)
    {
        memset(w->guests, 0, sizeof w->guests);
        memset(w->bodies, 0, sizeof w->bodies);
        memset(w->body_quiet, 0, sizeof w->body_quiet);
    }
    for (i = 0; i < w->end; i++)
    {
        WireGuest *g = &w->guests[i];
        if (!wire_bit(c, &models->flag[0], g->id != 0)) continue;
        wire_bytes(c, models->guest, sizeof *g, g, sizeof *g);
        if (!g->id || !wire_guest_valid(g)) { c->error = 1; return 0; }
    }
    for (class = 0; class < 3u; class++)
        for (i = WIRE_BODY_FIRST[class]; i < WIRE_BODY_FIRST[class] + w->body_count[class]; i++)
        {
            wire_bytes(c, models->body[class], sizeof(WireBody), &w->bodies[i], sizeof(WireBody));
            w->body_quiet[i] = (uint8)wire_bit(c, &models->flag[1u + class], w->body_quiet[i]);
            if (!wire_body_valid(&w->bodies[i], class)) { c->error = 1; return 0; }
        }
    wire_bytes(c, models->model, 4u, &w->models, sizeof w->models);
    /* A certain model would stall the coder; adaptation can never produce one. */
    if (c->decoding)
    {
        const WireModel *p = (const WireModel *)&w->models;
        for (i = 0; i < sizeof w->models / sizeof *p; i++) if ((uint32)p[i].fast + p[i].slow < 64u) { c->error = 1; return 0; }
    }
    return !c->error;
}

#define WIRE_KEY_HEAD 12u     /* schema, bytes of rock, count of edits */

/* A browser's view of a key: the world, the edits since it was encoded, the state. */
static int wire_key_read(WireState *w, const uint8 *in, uint32 length)
{
    static union { WireRock rock; WireKeyModels key; } scratch;
    WireCoder c;
    uint32 schema, rock, edits, i;
    if (length < WIRE_KEY_HEAD) return 0;
    memcpy(&schema, in, 4);
    memcpy(&rock, in + 4, 4);
    memcpy(&edits, in + 8, 4);
    in += WIRE_KEY_HEAD;
    length -= WIRE_KEY_HEAD;
    if (schema != DELVE_SCHEMA || rock > length || edits > (length - rock) / 3u) return 0;
    wire_decode_begin(&c, in, rock);
    wire_rock(&c, w->tiles, &scratch.rock);
    if (c.error) return 0;
    in += rock;
    for (i = 0; i < edits; i++, in += 3)
    {
        uint32 edit = in[0] | (uint32)in[1] << 8 | (uint32)in[2] << 16, at = edit >> WIRE_KIND_BITS;
        if (at >= WORLD_WIDTH * WORLD_HEIGHT || (edit & WIRE_KIND_MASK) >= TK_COUNT) return 0;
        w->tiles[at / WORLD_WIDTH][at % WORLD_WIDTH] = (uint8)(edit & WIRE_KIND_MASK);
    }
    wire_decode_begin(&c, in, length - rock - edits * 3u);
    return wire_key_state(w, &c, &scratch.key);
}

/* ---- the private part ----
   The client's own miner, exactly. Timers run down predictably and movement is
   usually already right to the last bit, so most messages are three bytes. */
typedef struct {
    uint32 id, slot, processed;
    int32 health;
    float invulnerable_timer, attack_cooldown, swing_timer, swing_angle, slash_time;
    int32 tool_x, tool_y;
    uint8 tool_slot, progress;
} WireSelf;

enum { SELF_WHO = 1, SELF_HEALTH = 2, SELF_INVULNERABLE = 4, SELF_ATTACK = 8, SELF_SWING = 16, SELF_ANGLE = 32,
       SELF_SLASH = 64, SELF_MORE = 128, SELF_TOOL = 256, SELF_PROGRESS = 512, SELF_FLAGS = 1024, SELF_MOTION = 2048 };
#define SELF_FLOATS 8u       /* the first eight of Motion decide movement */

static float wire_run_down(float t)
{
    uint32 i;
    for (i = 0; i < WIRE_TICKS; i++) t = fmaxf(0.0f, t - WIRE_DT);
    return t;
}

static uint8 *wire_put(uint8 *p, const void *data, uint32 size) { memcpy(p, data, size); return p + size; }

static uint8 *wire_varint(uint8 *p, uint32 v)
{
    while (v > 127u) { *p++ = (uint8)(v | 128u); v >>= 7; }
    *p++ = (uint8)v;
    return p;
}

static int wire_take(const uint8 **p, const uint8 *end, void *data, uint32 size)
{
    if ((size_t)(end - *p) < size) return 0;
    memcpy(data, *p, size);
    *p += size;
    return 1;
}

static int wire_varint_take(const uint8 **p, const uint8 *end, uint32 *v)
{
    uint32 shift = 0;
    uint8 byte;
    *v = 0;
    do
    {
        if (shift > 28u || !wire_take(p, end, &byte, 1)) return 0;
        *v |= (uint32)(byte & 127u) << shift;
        shift += 7;
    } while (byte & 128u);
    return 1;
}

static uint8 wire_motion_flags(const Motion *m) { return (uint8)((m->on_ground != 0) | (m->facing_left != 0) << 1 | (m->jumped != 0) << 2); }

static uint32 wire_self_write(uint8 *out, WireSelf *s, uint32 slot, const Guest *g, uint32 processed, const WireGuest *shared)
{
    const Player *b = &g->body;
    Motion exact = { b->x, b->y, b->vx, b->vy, b->coyote_timer, b->jump_buffer_timer,
                     g->dash_time, g->dash_cooldown, 0, b->on_ground, b->facing_left, g->jumped, 0 };
    uint32 mine[SELF_FLOATS], known[SELF_FLOATS], mask = 0, i;
    uint8 *p = out + 1, differs = 0, progress = (uint8)wire_round(mrui_clampf(g->tool.progress, 0, 1) * 255.0f);
    memcpy(mine, &exact, sizeof mine);
    memcpy(known, &shared->m, sizeof known);
    for (i = 0; i < SELF_FLOATS; i++) if (mine[i] != known[i]) differs |= (uint8)(1u << i);
    if (s->id != g->id || s->slot != slot) mask |= SELF_WHO;
    if (s->health != b->health) mask |= SELF_HEALTH;
    if (wire_run_down(s->invulnerable_timer) != b->invulnerable_timer) mask |= SELF_INVULNERABLE;
    if (wire_run_down(s->attack_cooldown) != b->attack_cooldown) mask |= SELF_ATTACK;
    if (wire_run_down(s->swing_timer) != b->swing_timer) mask |= SELF_SWING;
    if (s->swing_angle != b->swing_angle) mask |= SELF_ANGLE;
    if (wire_run_down(s->slash_time) != g->slash_time) mask |= SELF_SLASH;
    if (s->tool_x != g->tool.x || s->tool_y != g->tool.y || s->tool_slot != g->tool.slot) mask |= SELF_TOOL;
    if (s->progress != progress) mask |= SELF_PROGRESS;
    if (wire_motion_flags(&exact) != wire_motion_flags(&shared->m)) mask |= SELF_FLAGS;
    if (differs) mask |= SELF_MOTION;
    if (mask > 127u) { mask |= SELF_MORE; *p++ = (uint8)(mask >> 8); }
    out[0] = (uint8)mask;
    p = wire_varint(p, processed - s->processed);
    s->id = g->id;
    s->slot = slot;
    s->processed = processed;
    s->health = b->health;
    s->invulnerable_timer = b->invulnerable_timer;
    s->attack_cooldown = b->attack_cooldown;
    s->swing_timer = b->swing_timer;
    s->swing_angle = b->swing_angle;
    s->slash_time = g->slash_time;
    s->tool_x = g->tool.x;
    s->tool_y = g->tool.y;
    s->tool_slot = (uint8)g->tool.slot;
    s->progress = progress;
    if (mask & SELF_WHO) { p = wire_put(p, &s->id, 4); p = wire_put(p, &s->slot, 2); }
    if (mask & SELF_HEALTH) p = wire_put(p, &s->health, 2);
    if (mask & SELF_INVULNERABLE) p = wire_put(p, &s->invulnerable_timer, 4);
    if (mask & SELF_ATTACK) p = wire_put(p, &s->attack_cooldown, 4);
    if (mask & SELF_SWING) p = wire_put(p, &s->swing_timer, 4);
    if (mask & SELF_ANGLE) p = wire_put(p, &s->swing_angle, 4);
    if (mask & SELF_SLASH) p = wire_put(p, &s->slash_time, 4);
    if (mask & SELF_TOOL) { p = wire_put(p, &s->tool_x, 2); p = wire_put(p, &s->tool_y, 2); *p++ = s->tool_slot; }
    if (mask & SELF_PROGRESS) *p++ = progress;
    if (mask & SELF_FLAGS) *p++ = wire_motion_flags(&exact);
    if (mask & SELF_MOTION)
    {
        *p++ = differs;
        for (i = 0; i < SELF_FLOATS; i++) if (differs & 1u << i) p = wire_put(p, &mine[i], 4);
    }
    return (uint32)(p - out);
}

/* Fills g, starting from the shared state after the snapshot just decoded. */
static int wire_self_read(WireSelf *s, Guest *g, const WireState *w, const uint8 *in, uint32 length)
{
    const uint8 *p = in + 1, *end = in + length;
    const WireGuest *shared;
    WireGuest own;
    uint32 mask, i, ack;
    uint8 byte = 0, differs = 0;
    int16 small[2];
    if (length < 2u) return 0;
    mask = in[0];
    if (mask & SELF_MORE) { if (!wire_take(&p, end, &byte, 1)) return 0; mask |= (uint32)byte << 8; }
    if (!wire_varint_take(&p, end, &ack)) return 0;
    s->processed += ack;
    s->invulnerable_timer = wire_run_down(s->invulnerable_timer);
    s->attack_cooldown = wire_run_down(s->attack_cooldown);
    s->swing_timer = wire_run_down(s->swing_timer);
    s->slash_time = wire_run_down(s->slash_time);
    if (mask & SELF_WHO)
    {
        s->slot = 0;
        if (!wire_take(&p, end, &s->id, 4) || !wire_take(&p, end, &s->slot, 2)) return 0;
    }
    if (!s->id || !s->slot || s->slot >= w->end || !w->guests[s->slot].id) return 0;
    shared = &w->guests[s->slot];
    if (mask & SELF_HEALTH) { if (!wire_take(&p, end, small, 2)) return 0; s->health = small[0]; }
    if ((mask & SELF_INVULNERABLE) && !wire_take(&p, end, &s->invulnerable_timer, 4)) return 0;
    if ((mask & SELF_ATTACK) && !wire_take(&p, end, &s->attack_cooldown, 4)) return 0;
    if ((mask & SELF_SWING) && !wire_take(&p, end, &s->swing_timer, 4)) return 0;
    if ((mask & SELF_ANGLE) && !wire_take(&p, end, &s->swing_angle, 4)) return 0;
    if ((mask & SELF_SLASH) && !wire_take(&p, end, &s->slash_time, 4)) return 0;
    if (mask & SELF_TOOL)
    {
        if (!wire_take(&p, end, small, 4) || !wire_take(&p, end, &s->tool_slot, 1)) return 0;
        s->tool_x = small[0];
        s->tool_y = small[1];
    }
    if ((mask & SELF_PROGRESS) && !wire_take(&p, end, &s->progress, 1)) return 0;
    own = *shared;
    if (mask & SELF_FLAGS)
    {
        if (!wire_take(&p, end, &byte, 1)) return 0;
        own.m.on_ground = byte & 1u;
        own.m.facing_left = byte >> 1 & 1u;
        own.m.jumped = byte >> 2 & 1u;
    }
    if (mask & SELF_MOTION)
    {
        uint32 exact[SELF_FLOATS];
        memcpy(exact, &own.m, sizeof exact);
        if (!wire_take(&p, end, &differs, 1)) return 0;
        for (i = 0; i < SELF_FLOATS; i++) if ((differs & 1u << i) && !wire_take(&p, end, &exact[i], 4)) return 0;
        memcpy(&own.m, exact, sizeof exact);
    }
    if (p != end || s->tool_slot >= HOTBAR_COUNT || s->health < 0 || s->health > 1000 || !wire_guest_valid(&own)) return 0;
    memset(g, 0, sizeof *g);
    g->id = s->id;
    g->processed = s->processed;
    g->body.x = own.m.x;
    g->body.y = own.m.y;
    g->body.vx = own.m.vx;
    g->body.vy = own.m.vy;
    g->body.width = PLAYER_WIDTH;
    g->body.height = PLAYER_HEIGHT;
    g->body.health = s->health;
    g->body.invulnerable_timer = s->invulnerable_timer;
    g->body.attack_cooldown = s->attack_cooldown;
    g->body.swing_timer = s->swing_timer;
    g->body.swing_angle = s->swing_angle;
    g->body.coyote_timer = own.m.coyote_timer;
    g->body.jump_buffer_timer = own.m.jump_buffer_timer;
    g->body.squash = own.squash;
    g->body.walk_phase = own.m.walk_phase;
    g->body.on_ground = own.m.on_ground;
    g->body.facing_left = own.m.facing_left;
    g->jumped = own.m.jumped;
    g->dash_time = own.m.dash_time;
    g->dash_cooldown = own.m.dash_cooldown;
    g->slash_time = s->slash_time;
    g->tool.x = s->tool_x;
    g->tool.y = s->tool_y;
    g->tool.slot = s->tool_slot;
    g->tool.progress = (float)s->progress * (1.0f / 255.0f);
    return 1;
}

/* Everything a browser does with a message. Returns its kind, zero if it makes
   no sense. own->id stays zero until the miner has appeared in the mine. After
   an error the state is garbage: only a key can follow. */
static uint32 wire_receive(WireState *w, WireSelf *self, Guest *own, const uint8 *in, uint32 length)
{
    uint32 kind, private;
    if (length < 2u) return 0;
    kind = in[0];
    private = in[1];
    if (private > length - 2u) return 0;
    if (kind == WIRE_KEY)
    {
        if (!wire_key_read(w, in + 2u + private, length - 2u - private)) return 0;
        memset(self, 0, sizeof *self);
    }
    else if (kind == WIRE_SNAPSHOT)
    {
        WireCoder c;
        wire_decode_begin(&c, in + 2u + private, length - 2u - private);
        if (!wire_snapshot(w, &c, NULL)) return 0;
    }
    else return 0;
    if (!private) memset(own, 0, sizeof *own);
    else if (!wire_self_read(self, own, w, in + 2, private)) return 0;
    return kind;
}

/* ---- commands, browser to server ----
   Sent when something changed, and ten times a second to say "still so". */
enum { CMD_BUTTONS = 1, CMD_SPEED = 2, CMD_AIM = 4, CMD_ITEM = 8, CMD_JUMP = 16, CMD_ACTION = 32, CMD_SAY = 64 };

static uint16 wire_aim(float v) { return (uint16)clamp_int32(wire_round(v * 64.0f), 0, 65535); }

static uint8 wire_command_buttons(const Command *c)
{
    return (uint8)((c->left != 0) | (c->right != 0) << 1 | (c->held != 0) << 2 | (c->place != 0) << 3 | (c->use & 7u) << 4);
}

/* What c would change after sent, as CMD_* bits. */
static uint32 wire_command_changes(const Command *sent, const Command *c)
{
    uint32 mask = 0;
    if (wire_command_buttons(c) != wire_command_buttons(sent)) mask |= CMD_BUTTONS;
    if (c->speed != sent->speed) mask |= CMD_SPEED;
    if (wire_aim(c->aim.x) != wire_aim(sent->aim.x) || wire_aim(c->aim.y) != wire_aim(sent->aim.y)) mask |= CMD_AIM;
    if (c->slot != sent->slot || c->weapon != sent->weapon) mask |= CMD_ITEM;
    if (c->jump != sent->jump) mask |= CMD_JUMP;
    if (c->action_tick != sent->action_tick) mask |= CMD_ACTION;
    if (c->say_tick != sent->say_tick) mask |= CMD_SAY;
    return mask;
}

static uint32 wire_command_write(uint8 *out, Command *sent, const Command *c)
{
    uint32 mask = wire_command_changes(sent, c);
    uint8 *p = wire_varint(out + 1, c->sequence - sent->sequence);
    out[0] = (uint8)mask;
    if (mask & CMD_BUTTONS) *p++ = wire_command_buttons(c);
    if (mask & CMD_SPEED) *p++ = c->speed;
    if (mask & CMD_AIM)
    {
        uint16 aim[2] = { wire_aim(c->aim.x), wire_aim(c->aim.y) };
        p = wire_put(p, aim, 4);
    }
    if (mask & CMD_ITEM) *p++ = (uint8)(c->slot | c->weapon << 4);
    if (mask & CMD_JUMP) p = wire_varint(p, c->sequence - c->jump);
    if (mask & CMD_ACTION)
    {
        p = wire_varint(p, c->sequence - c->action_tick);
        *p++ = (uint8)(c->actions | c->recipe << 4);
    }
    if (mask & CMD_SAY)
    {
        uint32 length = 0;
        while (length < SAY_MAX && c->say[length]) length++;
        p = wire_varint(p, c->sequence - c->say_tick);
        *p++ = c->say_kind;
        *p++ = (uint8)length;
        p = wire_put(p, c->say, length);
    }
    *sent = *c;
    return (uint32)(p - out);
}

/* Whether c is worth a message now, quiet ticks after the last one. Presses go
   at once; a drifting aim or stick can wait a moment for company. */
static int wire_command_due(const Command *sent, const Command *c, uint32 quiet)
{
    uint32 changes = wire_command_changes(sent, c);
    if (changes & (CMD_BUTTONS | CMD_ITEM | CMD_JUMP | CMD_ACTION | CMD_SAY)) return 1;
    if ((changes & CMD_SPEED) && quiet >= 2u) return 1;
    if ((changes & CMD_AIM) && (c->use || c->place) && quiet >= 2u) return 1;
    return quiet >= 5u;
}

/* Updates c in place from the previous command. The room still validates it. */
static int wire_command_read(Command *c, const uint8 *in, uint32 length)
{
    const uint8 *p = in + 1, *end = in + length;
    uint32 ahead;
    uint8 byte = 0;
    if (length < 2u || in[0] > 127u || !wire_varint_take(&p, end, &ahead)) return 0;
    c->sequence += ahead;
    if (in[0] & CMD_BUTTONS)
    {
        if (!wire_take(&p, end, &byte, 1)) return 0;
        c->left = byte & 1u;
        c->right = byte >> 1 & 1u;
        c->held = byte >> 2 & 1u;
        c->place = byte >> 3 & 1u;
        c->use = byte >> 4;
    }
    if ((in[0] & CMD_SPEED) && !wire_take(&p, end, &c->speed, 1)) return 0;
    if (in[0] & CMD_AIM)
    {
        uint16 aim[2];
        if (!wire_take(&p, end, aim, 4)) return 0;
        c->aim.x = (float)aim[0] * (1.0f / 64.0f);
        c->aim.y = (float)aim[1] * (1.0f / 64.0f);
    }
    if (in[0] & CMD_ITEM)
    {
        if (!wire_take(&p, end, &byte, 1)) return 0;
        c->slot = byte & 15u;
        c->weapon = byte >> 4;
    }
    if (in[0] & CMD_JUMP)
    {
        if (!wire_varint_take(&p, end, &ahead) || ahead > c->sequence) return 0;
        c->jump = c->sequence - ahead;
    }
    if (in[0] & CMD_ACTION)
    {
        if (!wire_varint_take(&p, end, &ahead) || ahead > c->sequence || !wire_take(&p, end, &byte, 1)) return 0;
        c->action_tick = c->sequence - ahead;
        c->actions = byte & 15u;
        c->recipe = byte >> 4;
    }
    if (in[0] & CMD_SAY)
    {
        if (!wire_varint_take(&p, end, &ahead) || ahead > c->sequence || !wire_take(&p, end, &c->say_kind, 1) ||
            !wire_take(&p, end, &byte, 1) || byte > SAY_MAX) return 0;
        c->say_tick = c->sequence - ahead;
        memset(c->say, 0, sizeof c->say);
        if (!wire_take(&p, end, c->say, byte)) return 0;
    }
    return p == end;
}

/* ---- talk ----
   What changed after serial told, for everybody who has heard that much. told
   zero is a newcomer, who gets the signs but not what was said before. */
#define WIRE_TALK_MAX (8u + TALK_LINES * (9u + SAY_MAX) + TALK_SIGNS * (11u + SAY_MAX))

static uint32 wire_talk_write(uint8 *out, const Talk *t, uint32 told)
{
    uint8 *p = out;
    uint32 i, length;
    *p++ = WIRE_TALK;
    *p++ = 0;                       /* no private part */
    *p++ = !told;
    p = wire_varint(p, t->serial);
    for (i = 0; i < TALK_LINES && told; i++)
    {
        const TalkLine *line = &t->lines[i];
        if (line->serial <= told) continue;
        length = (uint32)strlen(line->text);
        *p++ = (uint8)i;
        p = wire_varint(p, line->serial);
        p = wire_put(p, &line->slot, 2);
        *p++ = (uint8)length;
        p = wire_put(p, line->text, length);
    }
    for (i = 0; i < TALK_SIGNS; i++)
    {
        const TalkSign *s = &t->signs[i];
        if (s->serial <= told) continue;
        length = (uint32)strlen(s->text);
        *p++ = (uint8)(TALK_LINES + i);
        p = wire_varint(p, s->serial);
        p = wire_put(p, &s->x, 2);
        p = wire_put(p, &s->y, 2);
        *p++ = (uint8)length;
        p = wire_put(p, s->text, length);
    }
    return (uint32)(p - out);
}

static int wire_talk_read(Talk *t, const uint8 *in, uint32 length)
{
    const uint8 *p = in + 3, *end = in + length;
    uint32 serial, said = 0, i;
    uint8 index, size;
    if (length < 4u || in[0] != WIRE_TALK || in[1]) return 0;
    if (in[2]) memset(t, 0, sizeof *t);
    if (!wire_varint_take(&p, end, &t->serial)) return 0;
    while (p < end)
    {
        if (!wire_take(&p, end, &index, 1) || index >= TALK_LINES + TALK_SIGNS || !wire_varint_take(&p, end, &serial)) return 0;
        if (index < TALK_LINES)
        {
            TalkLine *line = &t->lines[index];
            memset(line, 0, sizeof *line);
            line->serial = serial;
            if (!wire_take(&p, end, &line->slot, 2) || !wire_take(&p, end, &size, 1) || size > SAY_MAX || !wire_take(&p, end, line->text, size)) return 0;
        }
        else
        {
            TalkSign *s = &t->signs[index - TALK_LINES];
            memset(s, 0, sizeof *s);
            s->serial = serial;
            if (!wire_take(&p, end, &s->x, 2) || !wire_take(&p, end, &s->y, 2) || !wire_take(&p, end, &size, 1) || size > SAY_MAX || !wire_take(&p, end, s->text, size)) return 0;
        }
    }
    /* The ring's end follows from its newest line. Before it wraps, unused places count as older. */
    for (serial = 0, i = 0; i < TALK_LINES; i++) if (t->lines[i].serial > serial) { serial = t->lines[i].serial; said = i + 1u + TALK_LINES; }
    t->said = said;
    return talk_valid(t);
}

/* ---- the shared state as the game's frame ----
   Rock is left to the caller, which knows whether it changed. Returns how many
   miners there are; the client's own one comes from wire_self_read. */
static uint32 wire_frame(NetFrame *f, const WireState *w, uint32 own_slot)
{
    const uint32 *g = w->globals;
    uint32 i, count = 0;
    for (i = 0; i < DELVE_PLAYERS; i++)
    {
        const WireGuest *s = &w->guests[i];
        Guest *out = &f->guests[i];
        if (i >= w->end || !s->id) { out->id = 0; continue; }
        count++;
        if (i == own_slot) continue;
        out->id = s->id;
        out->body.x = s->m.x;
        out->body.y = s->m.y;
        out->body.vx = s->m.vx;
        out->body.vy = s->m.vy;
        out->body.width = PLAYER_WIDTH;
        out->body.height = PLAYER_HEIGHT;
        out->body.health = 10;
        out->body.squash = s->squash;
        out->body.walk_phase = s->m.walk_phase;
        out->body.swing_timer = wire_swing_timer(s);
        out->body.swing_angle = wire_angle_radians(s->angle);
        out->body.on_ground = s->m.on_ground;
        out->body.facing_left = s->m.facing_left;
        out->tool.x = out->tool.y = -1;
    }
    for (i = 0; i < w->body_count[0]; i++)
    {
        const WireBody *b = &w->bodies[i];
        Enemy *e = &f->enemies[i];
        memset(e, 0, sizeof *e);
        e->x = b->x;
        e->y = b->y;
        e->vx = b->vx;
        e->vy = b->vy;
        e->width = ENEMY_INFO[b->kind].width;
        e->height = ENEMY_INFO[b->kind].height;
        e->health = b->health;
        e->hop_timer = b->hop;
        e->phase = b->age;
        e->hurt_timer = b->bits & BODY_HURT ? 0.1f : 0.0f;
        e->kind = b->kind;
        e->on_ground = b->bits & BODY_RESTING;
    }
    for (i = 0; i < w->body_count[1]; i++)
    {
        const WireBody *b = &w->bodies[WIRE_BODY_FIRST[1] + i];
        Pickup *p = &f->pickups[i];
        memset(p, 0, sizeof *p);
        p->x = b->x;
        p->y = b->y;
        p->vx = b->vx;
        p->vy = b->vy;
        p->age = b->age;
        p->item = b->kind;
    }
    for (i = 0; i < w->body_count[2]; i++)
    {
        const WireBody *b = &w->bodies[WIRE_BODY_FIRST[2] + i];
        Bolt *p = &f->bolts[i];
        memset(p, 0, sizeof *p);
        p->at.x = b->x;
        p->at.y = b->y;
        p->velocity.x = b->vx;
        p->velocity.y = b->vy;
        p->life = 1.0f;
        p->kind = b->kind;
    }
    f->enemy_count = w->body_count[0];
    f->pickup_count = w->body_count[1];
    f->bolt_count = w->body_count[2];
    f->epoch = w->epoch;
    f->run_time = w->run_time;
    f->seed = g[WG_SEED];
    f->floor = g[WG_FLOOR];
    f->gold = g[WG_GOLD];
    f->kills = g[WG_KILLS];
    f->level = g[WG_LEVEL];
    f->xp = g[WG_XP];
    f->seals = g[WG_SEALS];
    f->gear = g[WG_GEAR];
    f->tonics = g[WG_TONICS];
    f->wardens = g[WG_WARDENS];
    f->portal_x = (int32)g[WG_PORTAL_X];
    f->portal_y = (int32)g[WG_PORTAL_Y];
    f->max_health = (int32)g[WG_MAX_HEALTH];
    f->move_speed = wire_bits_float(g[WG_MOVE_SPEED]);
    f->jump_speed = wire_bits_float(g[WG_JUMP_SPEED]);
    f->gravity = wire_bits_float(g[WG_GRAVITY]);
    f->reach = wire_bits_float(g[WG_REACH]);
    f->mine_speed = wire_bits_float(g[WG_MINE_SPEED]);
    f->chain = g[WG_CHAIN];
    f->form = g[WG_FORM];
    for (i = 0; i < ITEM_COUNT; i++) f->inventory[i] = g[WG_ITEMS + i];
    return count;
}

#endif /* DELVE_WIRE_H */
