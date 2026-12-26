/* What makes one floor, and one run, unlike the last: relics, twists, guardians,
   hidden rooms and carved stones. Included by game.c before world generation.

   Nearly all of it is computed from the seed and the floor number, so there is
   nothing to save or send, and every browser in a mine agrees by itself. What a
   run owns fits in the upper bits of RunState.gear, which the save and the wire
   carry already. RunState.reserved[RESERVED_FORM] tells floors made by this code
   from floors in older saves, whose halls stand elsewhere. */

#define RESERVED_FORM 0
#define FLOOR_FORM    1u

static int floor_is_new(const RunState *run) { return run->reserved[RESERVED_FORM] == FLOOR_FORM; }

static uint32 floor_hash(const RunState *run, uint32 salt)
{
    return hash_uint32(run->run_seed * 31u + run->floor * 977u + salt * 7919u);
}

/* ---- relics: one of three after each guardian, one more in each hidden room ---- */
enum { RELIC_ARENA, RELIC_NIL, RELIC_CLUB, RELIC_RELOAD, RELIC_BATCH, RELIC_RING, RELIC_FREE, RELIC_CACHE,
       RELIC_STRUCT, RELIC_UNDEFINED, RELIC_UNROLL, RELIC_IMMEDIATE, RELIC_COUNT };
#define RELIC(i) (1u << (8u + (i)))      /* in RunState.gear, above what the forge makes */
#define RELICS_ALL (((1u << RELIC_COUNT) - 1u) << 8u)

typedef struct {
    const char *name, *effect;
    Color color;
} Relic;

static const Relic RELICS[RELIC_COUNT] = {
    { "Arena stone",         "The fallen take their neighbours along",  { 255, 142,  66, 255 } },
    { "Nil cloak",           "One blow in four lands on nothing",       { 150, 160, 190, 255 } },
    { "Grug club",           "+3 blade damage, and a mighty shove",     { 176, 122,  72, 255 } },
    { "Hot reload",          "A kill readies your dash at once",        { 255,  92,  92, 255 } },
    { "Batch pick",          "Break one ore and its vein follows",      {  92, 206, 255, 255 } },
    { "Ring buffer",         "Arrows pass through foes",                { 120, 255, 214, 255 } },
    { "Free list",           "The fallen drop hearts twice as often",   { 255, 120, 164, 255 } },
    { "Cache line",          "Loot flies to you from twice as far",     { 255, 214,  92, 255 } },
    { "Fat struct",          "Four more hearts",                        { 236,  72,  92, 255 } },
    { "Undefined behaviour", "Double damage. You take double too",      { 206,  92, 255, 255 } },
    { "Unrolled loop",       "One more arrow or spark in every shot",   { 164, 226,  92, 255 } },
    { "Immediate mode",      "Strike and shoot a third faster",         { 240, 240, 255, 255 } },
};

static int has_relic(const RunState *run, uint32 relic) { return (run->gear & RELIC(relic)) != 0u; }

/* ---- twists: one rule a floor may bend. The first floor never does ---- */
enum { TWIST_NONE, TWIST_FLOAT, TWIST_RICH, TWIST_DARK, TWIST_LOOP, TWIST_BUGS, TWIST_COUNT };
static const struct { const char *name, *effect; } TWISTS[TWIST_COUNT] = {
    { "",               "" },
    { "FLOATING POINT", "Everything weighs half as much" },
    { "CACHE FRIENDLY", "The ore lies close together" },
    { "BLACK BOX",      "You see less. Foes pay double" },
    { "HOT LOOP",       "Twice the foes, twice the XP" },
    { "BUG SEASON",     "Heisenbugs freeze while you face them" },
};

static uint32 floor_twist(const RunState *run)
{
    if (!floor_is_new(run) || run->floor < 2u) return TWIST_NONE;
    /* Counting up from a random start: a run meets all of them before any twice. */
    return 1u + (hash_uint32(run->run_seed) + run->floor) % (TWIST_COUNT - 1u);
}

/* What the simulation runs with. Guests get the result in the frame instead. */
static void twist_rules(const RunState *run, GameConfig *config)
{
    if (floor_twist(run) == TWIST_FLOAT) config->gravity *= 0.55f;
}

/* ---- guardians ---- */
enum { GUARDIAN_WARDEN, GUARDIAN_ALLOCATOR, GUARDIAN_DEMON, GUARDIAN_COUNT };
static const struct { const char *name, *advice; Color color; } GUARDIANS[GUARDIAN_COUNT] = {
    { "HOLLOW WARDEN",    "Dodge the volley!",               { 175, 103, 255, 255 } },
    { "THE ALLOCATOR",    "It makes slimes, and never frees", {  92, 214, 146, 255 } },
    { "COMPLEXITY DEMON", "Slip through the gaps!",          { 255,  96,  70, 255 } },
};

static uint32 floor_guardian(const RunState *run)
{
    return floor_is_new(run) ? (run->floor - 1u) % GUARDIAN_COUNT : GUARDIAN_WARDEN;
}

/* ---- where things are ----
   The same seed locates the three shrines for generation, compass and boss AI.
   The first floor keeps them under the entrance; deeper they spread to both sides. */
static Vector2 shrine(const GameState *game, uint32 index)
{
    int32 side = (game->run->run_seed ^ game->run->floor) & 1u ? 1 : -1;
    int32 x = WORLD_WIDTH/2;
    if (index == 0) return vector2_make(x + 3, game->surface_y[x + 3] - 1);
    if (floor_is_new(game->run) && game->run->floor > 1u)
    {
        uint32 h = floor_hash(game->run, 1u);
        if (index == 1)
        {
            x += side * (int32)(16u + h % 14u);
            return vector2_make(x, game->surface_y[x] + 14 + (int32)((h >> 8) % 10u));
        }
        x -= side * (int32)(18u + (h >> 12) % 20u);
        return vector2_make(x, game->surface_y[x] + 38 + (int32)((h >> 20) % 16u));
    }
    if (index == 1) return vector2_make(x + side * 4, game->surface_y[x] + 15);
    return vector2_make(x - side * 6, game->surface_y[x] + 44);
}

/* A room nobody can see into: closed on all sides, on the side of the second shrine. */
enum { ROOM_ARENA, ROOM_GRUG, ROOM_WORKSHOP, ROOM_NIL, ROOM_COUNT };
static const struct { const char *name, *carving; uint32 relic; } HIDDEN_ROOMS[ROOM_COUNT] = {
    { "The Arena",         "All of it was laid down at once. All of it goes at once.",      RELIC_ARENA },
    { "Grug's cave",       "complexity demon bad. grug leave club here. you take club",     RELIC_CLUB },
    { "The workshop",      "Someone sat here and made every part of this mine by hand.",    RELIC_RELOAD },
    { "The nil room",      "Nothing is here, and it is quite safe to look at.",             RELIC_NIL },
};
#define ROOM_HALF_WIDTH 5
#define ROOM_HIGH       4

static uint32 hidden_room_kind(const RunState *run) { return (run->run_seed + run->floor) % ROOM_COUNT; }

/* The middle of its floor row: where the altar stands. 0 on floors from older saves. */
static int hidden_room(const GameState *game, int32 *x, int32 *y)
{
    uint32 h = floor_hash(game->run, 2u);
    Vector2 hall;
    int32 side = (game->run->run_seed ^ game->run->floor) & 1u ? 1 : -1;
    if (!floor_is_new(game->run)) return 0;
    hall = shrine(game, 1u);
    *x = WORLD_WIDTH/2 + side * (int32)(27u + h % 20u);
    *y = game->surface_y[*x] + 34 + (int32)((h >> 8) % 24u);
    if (abs(*x - (int32)hall.x) < 14 && abs(*y - (int32)hall.y) < 12) *y = (int32)hall.y + 12;
    return 1;
}

static int hidden_room_sealed(const GameState *game, int32 *x, int32 *y)
{
    return hidden_room(game, x, y) && world_tile_get(game, *x, *y) == TK_ALTAR;
}

static int hidden_room_holds(const GameState *game, Vector2 at)
{
    int32 x, y;
    if (!hidden_room(game, &x, &y)) return 0;
    return fabsf(at.x - (float)x - 0.5f) < ROOM_HALF_WIDTH - 0.5f && at.y > (float)(y - ROOM_HIGH + 1) && at.y < (float)(y + 1);
}

/* Which relic an altar offers, or RELIC_COUNT for gold when none are left. Three
   altars two tiles apart always offer three different ones. */
static uint32 altar_relic(const GameState *game, int32 x, int32 y)
{
    static const uint8 STRIDES[4] = { 1, 5, 7, 11 };        /* no common factor with 12: every relic once */
    const RunState *run = game->run;
    uint32 h = floor_hash(run, 3u), skip = (uint32)(x / 2) % 3u, i, relic;
    int32 room_x, room_y;
    if (hidden_room(game, &room_x, &room_y) && x == room_x && y == room_y)
    {
        relic = HIDDEN_ROOMS[hidden_room_kind(run)].relic;
        if (!has_relic(run, relic)) return relic;
    }
    for (i = 0; i < RELIC_COUNT; i++)
    {
        relic = (h % RELIC_COUNT + i * STRIDES[(h >> 8) & 3u]) % RELIC_COUNT;
        if (!has_relic(run, relic) && !skip--) return relic;
    }
    return RELIC_COUNT;
}

/* ---- carved stones ---- */
static const char *const CARVINGS[] = {
    "Know your rock before you swing.",
    "Dig one true tunnel first. Name the pattern when you see it twice.",
    "Where there is one bat, there are many. Plan for many.",
    "A ladder of ladders is still a long way down.",
    "Count the swings. Then argue about the pick.",
    "The mine does not care how clever your map is.",
    "Carry little. Know all of it.",
    "Things that end together should be kept together.",
    "Every door you add is a door you must guard.",
    "If you cannot see it, you are only guessing.",
    "The fast way down is mostly not doing the slow things.",
    "Ask why the fence is there before you dig under it.",
    "Build the tool that shows you.",
    "A tool you made is a tool you can mend.",
    "A room that is empty is still a room. Read it without fear.",
    "Say no to the second lever.",
};
#define CARVING_COUNT ((uint32)(sizeof CARVINGS / sizeof CARVINGS[0]))

static uint32 carving_index(const RunState *run, int32 x, int32 y)
{
    return hash_tile(x, y, run->run_seed + run->floor) % CARVING_COUNT;
}

/* The stone in the second shrine tells the way to the hidden room, while it is closed. */
static int carving_is_map(const GameState *game, int32 x, int32 y)
{
    Vector2 hall = shrine(game, 1u);
    int32 room_x, room_y;
    return x == (int32)hall.x - 3 && y == (int32)hall.y && hidden_room_sealed(game, &room_x, &room_y);
}

static const char *carving_text(const GameState *game, int32 x, int32 y)
{
    int32 room_x, room_y;
    if (hidden_room_holds(game, vector2_make((float)x + 0.5f, (float)y + 0.5f))) return HIDDEN_ROOMS[hidden_room_kind(game->run)].carving;
    if (carving_is_map(game, x, y))
    {
        hidden_room(game, &room_x, &room_y);
        return TextFormat("A room no tunnel reaches: %d paces %s, %d %s.", abs(room_x - x), room_x < x ? "west" : "east",
                          abs(room_y - y), room_y < y ? "up" : "down");
    }
    return CARVINGS[carving_index(game->run, x, y)];
}

static void hidden_room_build(GameState *game)
{
    uint32 kind = hidden_room_kind(game->run);
    uint8 shell = kind == ROOM_GRUG || kind == ROOM_NIL ? TK_STONE : TK_PLANK;
    int32 cx, cy, x, y;
    hidden_room(game, &cx, &cy);
    for (y = cy - ROOM_HIGH; y <= cy + 1; y++)
        for (x = cx - ROOM_HALF_WIDTH; x <= cx + ROOM_HALF_WIDTH; x++)
        {
            int edge = y == cy - ROOM_HIGH || y == cy + 1 || abs(x - cx) == ROOM_HALF_WIDTH;
            world_tile_set(game, x, y, edge ? shell : TK_AIR);
        }
    world_tile_set(game, cx, cy, TK_ALTAR);
    world_tile_set(game, cx - 3, cy, TK_TABLET);
    switch (kind)
    {
        case ROOM_ARENA:
            for (x = cx - 4; x <= cx + 4; x++) world_tile_set(game, x, cy + 1, abs(x - cx) > 2 ? TK_CRYSTAL : TK_GOLD);
            break;
        case ROOM_GRUG:         /* a bed of leaves, a fire, a woodpile */
            world_tile_set(game, cx + 4, cy, TK_LEAVES);
            world_tile_set(game, cx + 3, cy, TK_LEAVES);
            world_tile_set(game, cx + 2, cy, TK_TORCH);
            world_tile_set(game, cx - 4, cy, TK_TRUNK);
            world_tile_set(game, cx - 4, cy - 1, TK_TRUNK);
            break;
        case ROOM_WORKSHOP:     /* a desk with a lamp, late at night */
            world_tile_set(game, cx + 3, cy, TK_PLANK);
            world_tile_set(game, cx + 4, cy, TK_PLANK);
            world_tile_set(game, cx + 4, cy - 1, TK_TORCH);
            world_tile_set(game, cx - 4, cy - 2, TK_GOLD);
            break;
        default: break;         /* nothing, on purpose */
    }
}

/* After the shrines: they and the entrance never move for these. */
static void depths_build(GameState *game)
{
    uint32 rng = floor_hash(game->run, 4u) | 1u, i, attempt;
    Vector2 hall = shrine(game, 1u);
    hidden_room_build(game);
    world_tile_set(game, (int32)hall.x - 3, (int32)hall.y, TK_TABLET);
    hall = shrine(game, 2u);
    world_tile_set(game, (int32)hall.x + 4, (int32)hall.y, TK_TABLET);
    for (i = 0; i < 4u; i++)        /* the rest stand in caves on the way */
        for (attempt = 0; attempt < 400u; attempt++)
        {
            int32 x = WORLD_WIDTH/2 - 70 + (int32)rng_below(&rng, 141u);
            int32 y = game->surface_y[x] + 8 + (int32)rng_below(&rng, 90u);
            if (world_tile_get(game, x, y) != TK_AIR || world_tile_get(game, x, y - 1) != TK_AIR || !world_tile_is_solid(game, x, y + 1)) continue;
            world_tile_set(game, x, y, TK_TABLET);
            break;
        }
}
